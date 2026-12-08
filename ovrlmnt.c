/*
 * ovrlmnt — per-title app0 overlay.
 *
 *   /mnt/sandbox/PPSA12345_000/app0          real game PFS
 *   /mnt/sandbox/PPSA12345_000/_ovl_orig     nullfs of app0, taken BEFORE covering it
 *   /mnt/sandbox/PPSA12345_000/_ovl_mod      nullfs of /data/app_overlay/PPSA12345
 *   /mnt/sandbox/PPSA12345_000/_ovl_tree     symlink tree, then nullfs'd over app0
 *
 * Symlinks are RELATIVE, one "../" per directory level plus one:
 *
 *   _ovl_tree/eboot.bin          -> ../_ovl_orig/eboot.bin
 *   _ovl_tree/eboot.bin          -> ../_ovl_mod/eboot.bin     (if the mod replaces it)
 *   _ovl_tree/foo/bar.bin        -> ../../_ovl_mod/foo/bar.bin
 *
 * ".." is resolved from the nullfs mount point, i.e. from app0's parent, which
 * is the sandbox directory. Absolute links into /data never become visible to
 * the jailed game, which is why a tree built inside /data/app_overlay does not
 * take effect even when nmount() returns 0.
 *
 * A mod file that replaces a packaged file gets the original's atime/mtime
 * (utimes) and is forced to at least 0444 (dirs 0555). The tree is mounted
 * only when there is at least one mod link and zero errors.
 *
 * Teardown order after the game exits: app0, _ovl_mod, _ovl_orig.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#define MAX_PATH_LEN 1024
#define JOINED_PATH_LEN 2048
#ifndef SANDBOX_ROOT
#define SANDBOX_ROOT "/mnt/sandbox"
#endif
#ifndef LOG_FILE
#define LOG_FILE "/data/ovrlmnt/ovrlmnt.log"
#endif
#ifndef LOG_DIR
#define LOG_DIR "/data/ovrlmnt"
#endif
#ifndef MAX_TARGETS
#define MAX_TARGETS 8
#endif
#define MAX_FAKELIB_FILES 56
#ifndef POLL_INTERVAL_MS
#define POLL_INTERVAL_MS 200
#endif
#ifndef RETRY_DELAY_S
#define RETRY_DELAY_S 10
#endif
#ifndef UNMOUNT_ATTEMPTS
#define UNMOUNT_ATTEMPTS 5
#endif
#ifndef UNMOUNT_RETRY_MS
#define UNMOUNT_RETRY_MS 50
#endif
#define ORIG_NAME "_ovl_orig"
#define MOD_NAME "_ovl_mod"
#define TREE_NAME "_ovl_tree"
#define CONFIG_FILE "/data/ovrlmnt/ovrlmnt.conf"
#define MAX_BLOCKED_TITLES 64

#define IOV_COUNT(a) (sizeof(a) / sizeof((a)[0]))

#ifndef MNT_FORCE
#define MNT_FORCE 0x0000000000080000ULL
#endif
#ifndef NOTE_FORK
#define NOTE_FORK 0x40000000
#endif
#ifndef NOTE_EXEC
#define NOTE_EXEC 0x20000000
#endif
#ifndef NOTE_TRACK
#define NOTE_TRACK 0x00000001
#endif
#ifndef NOTE_CHILD
#define NOTE_CHILD 0x00000004
#endif

static volatile sig_atomic_t g_stop = 0;
static FILE *g_diag_fp = NULL;

static const char *const g_roots[] = {
    "/data/app_overlay",    "/mnt/usb0/app_overlay", "/mnt/usb1/app_overlay",
    "/mnt/usb2/app_overlay", "/mnt/usb3/app_overlay", "/mnt/ext0/app_overlay",
    "/mnt/ext1/app_overlay", NULL,
};

typedef struct {
  int auto_block;
  size_t blocked_count;
  char blocked_titles[MAX_BLOCKED_TITLES][10];
} config_t;

/* A missing config keeps the runtime enabled and leaves the blocklist empty. */
static config_t g_config = {.auto_block = 1};

static void handle_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static void log_line(const char *fmt, ...) {
  char message[0x800];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(message, sizeof(message), fmt, ap);
  va_end(ap);

  fprintf(stderr, "[appoverlay] %s\n", message);

  mkdir("/data/app_overlay", 0777);
  time_t now = time(NULL);
  struct tm tm_local;
  localtime_r(&now, &tm_local);
  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_local);

  FILE *app_log = fopen("/data/app_overlay/appoverlay.log", "a");
  if (app_log) {
    fprintf(app_log, "[%s] %s\n", stamp, message);
    fflush(app_log);
    fsync(fileno(app_log));
    fclose(app_log);
  }

  if (g_diag_fp) {
    fprintf(g_diag_fp, "%s\n", message);
    fflush(g_diag_fp);
  }

  mkdir(LOG_DIR, 0777);
  FILE *fp = fopen(LOG_FILE, "a");
  if (fp) {
    fprintf(fp, "[%s] %s\n", stamp, message);
    fclose(fp);
  }
}

/* Same notification request layout used by the PS5 Payload SDK sample. */
typedef struct {
  char reserved[45];
  char message[3075];
} notify_request_t;

extern int sceKernelSendNotificationRequest(int device,
                                             notify_request_t *request,
                                             size_t size, int blocking);

static void notifyf(const char *fmt, ...) {
  notify_request_t request;
  memset(&request, 0, sizeof(request));
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(request.message, sizeof(request.message), fmt, ap);
  va_end(ap);

  int rc = sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
  if (rc != 0)
    log_line("notification request failed: 0x%x", rc);
}

static char *trim_text(char *text) {
  while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
    ++text;
  char *end = text + strlen(text);
  while (end > text &&
         (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' ||
          end[-1] == '\n'))
    *--end = '\0';
  return text;
}

static int is_supported_title_id(const char *value) {
  if (!value || strlen(value) != 9)
    return 0;
  if (strncasecmp(value, "PPSA", 4) != 0 &&
      strncasecmp(value, "CUSA", 4) != 0)
    return 0;
  for (int i = 4; i < 9; ++i)
    if (value[i] < '0' || value[i] > '9')
      return 0;
  return 1;
}

static void add_blocked_title(const char *value) {
  char title_id[10];
  if (!is_supported_title_id(value)) {
    log_line("config: ignoring invalid blocked title ID '%s'", value);
    return;
  }

  for (size_t i = 0; i < 9; ++i) {
    char c = value[i];
    title_id[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
  }
  title_id[9] = '\0';

  for (size_t i = 0; i < g_config.blocked_count; ++i)
    if (strcmp(g_config.blocked_titles[i], title_id) == 0)
      return;

  if (g_config.blocked_count >= MAX_BLOCKED_TITLES) {
    log_line("config: blocklist limit (%d) reached", MAX_BLOCKED_TITLES);
    return;
  }

  strlcpy(g_config.blocked_titles[g_config.blocked_count++], title_id, 10);
}

static void add_blocked_titles(char *value) {
  char *save = NULL;
  for (char *token = strtok_r(value, ",; \t", &save); token;
       token = strtok_r(NULL, ",; \t", &save))
    add_blocked_title(token);
}

static void load_config(void) {
  memset(&g_config, 0, sizeof(g_config));
  g_config.auto_block = 1;

  FILE *fp = fopen(CONFIG_FILE, "r");
  if (!fp) {
    if (errno != ENOENT)
      log_line("config: cannot open %s: %s; using defaults", CONFIG_FILE,
               strerror(errno));
    else
      log_line("config: %s not found; using defaults", CONFIG_FILE);
    return;
  }

  char line[1024];
  int line_number = 0;
  while (fgets(line, sizeof(line), fp)) {
    ++line_number;
    char *text = trim_text(line);
    if (!text[0] || text[0] == '#' || text[0] == ';')
      continue;

    char *separator = strchr(text, '=');
    if (!separator) {
      log_line("config:%d: expected key=value; ignored", line_number);
      continue;
    }
    *separator++ = '\0';
    char *key = trim_text(text);
    char *value = trim_text(separator);
    char *comment = strchr(value, '#');
    if (comment) {
      *comment = '\0';
      value = trim_text(value);
    }

    if (strcasecmp(key, "auto_block") == 0) {
      if (!strcasecmp(value, "1") || !strcasecmp(value, "true") ||
          !strcasecmp(value, "yes") || !strcasecmp(value, "on")) {
        g_config.auto_block = 1;
      } else if (!strcasecmp(value, "0") || !strcasecmp(value, "false") ||
                 !strcasecmp(value, "no") || !strcasecmp(value, "off")) {
        g_config.auto_block = 0;
      } else {
        log_line("config:%d: invalid auto_block value '%s'; keeping %s",
                 line_number, value, g_config.auto_block ? "true" : "false");
      }
    } else if (strcasecmp(key, "blocked_titles") == 0 ||
               strcasecmp(key, "blocked_title") == 0) {
      add_blocked_titles(value);
    } else {
      log_line("config:%d: unknown key '%s'; ignored", line_number, key);
    }
  }

  if (ferror(fp))
    log_line("config: read error in %s: %s", CONFIG_FILE, strerror(errno));
  fclose(fp);

  log_line("config loaded: auto_block=%s, %zu blocked title(s)",
           g_config.auto_block ? "true" : "false", g_config.blocked_count);
  for (size_t i = 0; i < g_config.blocked_count; ++i)
    log_line("config: blocked title %s", g_config.blocked_titles[i]);
}

static int is_title_blocked(const char *title_id) {
  if (!g_config.auto_block)
    return 0;
  for (size_t i = 0; i < g_config.blocked_count; ++i)
    if (strcasecmp(g_config.blocked_titles[i], title_id) == 0)
      return 1;
  return 0;
}

static int dir_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int find_layer(const char *path, struct statfs *out) {
  struct statfs *mnts = NULL;
  int count = getmntinfo(&mnts, MNT_NOWAIT);
  if (count <= 0)
    return 0;
  for (int i = 0; i < count; ++i) {
    if (strcmp(mnts[i].f_mntonname, path) != 0)
      continue;
    if (out)
      *out = mnts[i];
    return 1;
  }
  return 0;
}

static int is_mounted(const char *path, const char *fstype) {
  struct statfs layer;
  if (!find_layer(path, &layer))
    return 0;
  return !fstype || strcmp(layer.f_fstypename, fstype) == 0;
}

static int layer_is_from(const char *path, const char *fstype,
                          const char *from) {
  struct statfs layer;
  if (!find_layer(path, &layer))
    return 0;
  if (fstype && strcmp(layer.f_fstypename, fstype) != 0)
    return 0;
  return !from || strcmp(layer.f_mntfromname, from) == 0;
}

static int layer_is_ours(const char *path, const char *from) {
  return layer_is_from(path, "nullfs", from);
}

/* nmount receives the filesystem type, source, mountpoint, and an error buffer. */
static int mount_fs(const char *fstype, const char *from, const char *to,
                    char *err, size_t err_len) {
  if (err && err_len)
    err[0] = '\0';
  struct iovec iov[] = {
      {"fstype", sizeof("fstype")}, {(void *)fstype, strlen(fstype) + 1},
      {"from", sizeof("from")},     {(void *)from, strlen(from) + 1},
      {"fspath", sizeof("fspath")}, {(void *)to, strlen(to) + 1},
      {"errmsg", sizeof("errmsg")}, {err, err ? err_len : 0},
  };
  int niov = err && err_len ? 8 : 6;
  return nmount(iov, niov, 0);
}

static int mount_logged(const char *what, const char *title, const char *from,
                        const char *to) {
  char err[256];
  if (mount_fs(what, from, to, err, sizeof(err)) != 0) {
    log_line("%s: %s %s -> %s FAILED: errno %d (%s) %s", title, what, from, to,
             errno, strerror(errno), err);
    return -1;
  }
  log_line("%s: %s %s -> %s", title, what, from, to);
  return 0;
}

typedef struct {
  int dirs;
  int game_links;
  int mod_links;
  int errors;
  char first_mod[MAX_PATH_LEN];
} tree_stats_t;

static int is_dot(const char *name) {
  return !strcmp(name, ".") || !strcmp(name, "..");
}

static int is_library_file(const char *name) {
  size_t len = strlen(name);
  return (len > 5 && !strcasecmp(name + len - 5, ".sprx")) ||
         (len > 4 && !strcasecmp(name + len - 4, ".prx"));
}

static void rm_tree(const char *path) {
  DIR *dir = opendir(path);
  if (!dir)
    return;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (is_dot(entry->d_name))
      continue;
    char child[JOINED_PATH_LEN];
    snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
    struct stat st;
    if (lstat(child, &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      rm_tree(child);
      rmdir(child);
    } else {
      unlink(child);
    }
  }
  closedir(dir);
}

static void ensure_mode(const char *path, const struct stat *st) {
  mode_t want = S_ISDIR(st->st_mode) ? 0555 : 0444;
  if ((st->st_mode & want) == want)
    return;
  if (chmod(path, (st->st_mode & 07777) | want) != 0)
    log_line("chmod %s failed: %s", path, strerror(errno));
}

/* Keep replacement timestamps aligned with the packaged file. */
static void copy_times(const char *mod_path, const struct stat *orig) {
  struct timeval tv[2];
  tv[0].tv_sec = orig->st_atime;
  tv[0].tv_usec = 0;
  tv[1].tv_sec = orig->st_mtime;
  tv[1].tv_usec = 0;
  if (utimes(mod_path, tv) != 0)
    log_line("utimes %s failed: %s", mod_path, strerror(errno));
  else
    log_line("timestamps of %s set to the original's (mtime %lld)", mod_path,
             (long long)orig->st_mtime);
}


typedef struct {
  char name[256];
  char destination[MAX_PATH_LEN];
  char backup[MAX_PATH_LEN];
  int had_original;
  int installed;
} fakelib_item_t;

static int rel_link(const char *tree, const char *rel, const char *name,
                    const char *which, int depth, tree_stats_t *st) {
  char dots[256];
  dots[0] = '\0';
  for (int i = 0; i < depth + 1 && strlen(dots) + 3 < sizeof(dots); ++i)
    strcat(dots, "../");

  char target[MAX_PATH_LEN], dest[MAX_PATH_LEN];
  if (rel && rel[0]) {
    snprintf(target, sizeof(target), "%s%s/%s/%s", dots, which, rel, name);
    snprintf(dest, sizeof(dest), "%s/%s/%s", tree, rel, name);
  } else {
    snprintf(target, sizeof(target), "%s%s/%s", dots, which, name);
    snprintf(dest, sizeof(dest), "%s/%s", tree, name);
  }
  unlink(dest);
  if (symlink(target, dest) != 0) {
    log_line("symlink %s -> %s failed: %s", dest, target, strerror(errno));
    ++st->errors;
    return -1;
  }
  return 0;
}

static void join3(char *out, size_t n, const char *a, const char *rel,
                  const char *name) {
  if (rel && rel[0] && name)
    snprintf(out, n, "%s/%s/%s", a, rel, name);
  else if (rel && rel[0])
    snprintf(out, n, "%s/%s", a, rel);
  else if (name)
    snprintf(out, n, "%s/%s", a, name);
  else
    snprintf(out, n, "%s", a);
}

/* Walk the original game tree and the per-title overlay directory. Each path
   resolves to an overlay file when one exists, otherwise to the original. */
static void link_tree(const char *orig, const char *overlay, const char *tree,
                      const char *rel, int depth, tree_stats_t *st) {
  char orig_dir[MAX_PATH_LEN], mod_dir[MAX_PATH_LEN], tree_dir[MAX_PATH_LEN];
  join3(orig_dir, sizeof(orig_dir), orig, rel, NULL);
  join3(mod_dir, sizeof(mod_dir), overlay, rel, NULL);
  join3(tree_dir, sizeof(tree_dir), tree, rel, NULL);

  if (mkdir(tree_dir, 0755) == 0)
    ++st->dirs;
  else if (errno != EEXIST) {
    log_line("mkdir %s failed: %s", tree_dir, strerror(errno));
    ++st->errors;
    return;
  }

  DIR *dir = opendir(orig_dir);
  if (!dir && errno != ENOENT) {
    log_line("opendir %s failed: %s", orig_dir, strerror(errno));
    ++st->errors;
    return;
  }
  struct dirent *entry;
  if (dir) {
  while ((entry = readdir(dir)) != NULL) {
    if (is_dot(entry->d_name))
      continue;
    char orig_path[MAX_PATH_LEN], mod_path[MAX_PATH_LEN];
    snprintf(orig_path, sizeof(orig_path), "%s/%s", orig_dir, entry->d_name);
    snprintf(mod_path, sizeof(mod_path), "%s/%s", mod_dir, entry->d_name);
    struct stat osb, msb;
    if (lstat(orig_path, &osb) != 0) {
      ++st->errors;
      continue;
    }
    int mod_ok = lstat(mod_path, &msb) == 0;
    if (!mod_ok) {
      if (rel_link(tree, rel, entry->d_name, ORIG_NAME, depth, st) == 0)
        ++st->game_links;
      continue;
    }
    if (S_ISDIR(osb.st_mode) && S_ISDIR(msb.st_mode)) {
      char sub[MAX_PATH_LEN];
      if (rel && rel[0])
        snprintf(sub, sizeof(sub), "%s/%s", rel, entry->d_name);
      else
        snprintf(sub, sizeof(sub), "%s", entry->d_name);
      link_tree(orig, overlay, tree, sub, depth + 1, st);
      continue;
    }
    ensure_mode(mod_path, &msb);
    if (osb.st_atime != msb.st_atime || osb.st_mtime != msb.st_mtime)
      copy_times(mod_path, &osb);
    if (rel_link(tree, rel, entry->d_name, MOD_NAME, depth, st) == 0) {
      ++st->mod_links;
      if (!st->first_mod[0]) {
        if (rel && rel[0])
          snprintf(st->first_mod, sizeof(st->first_mod), "%s/%s", rel,
                   entry->d_name);
        else
          snprintf(st->first_mod, sizeof(st->first_mod), "%s", entry->d_name);
      }
    }
  }
  closedir(dir);
  }

  dir = opendir(mod_dir);
  if (!dir)
    return;
  while ((entry = readdir(dir)) != NULL) {
    if (is_dot(entry->d_name))
      continue;
    if (depth == 0 && !strcmp(entry->d_name, "fakelib"))
      continue;
    if (!strncmp(entry->d_name, "_ovl_", 5))
      continue;
    char orig_path[MAX_PATH_LEN], mod_path[MAX_PATH_LEN];
    snprintf(orig_path, sizeof(orig_path), "%s/%s", orig_dir, entry->d_name);
    snprintf(mod_path, sizeof(mod_path), "%s/%s", mod_dir, entry->d_name);
    struct stat msb;
    if (lstat(mod_path, &msb) != 0)
      continue;
    if (lstat(orig_path, &msb) == 0)
      continue; /* already handled, including directories */
    if (lstat(mod_path, &msb) != 0)
      continue;
    if (S_ISDIR(msb.st_mode)) {
      char sub[MAX_PATH_LEN];
      if (rel && rel[0])
        snprintf(sub, sizeof(sub), "%s/%s", rel, entry->d_name);
      else
        snprintf(sub, sizeof(sub), "%s", entry->d_name);
      link_tree(orig, overlay, tree, sub, depth + 1, st);
      continue;
    }
    ensure_mode(mod_path, &msb);
    if (rel_link(tree, rel, entry->d_name, MOD_NAME, depth, st) == 0) {
      ++st->mod_links;
      if (!st->first_mod[0]) {
        if (rel && rel[0])
          snprintf(st->first_mod, sizeof(st->first_mod), "%s/%s", rel,
                   entry->d_name);
        else
          snprintf(st->first_mod, sizeof(st->first_mod), "%s", entry->d_name);
      }
    }
  }
  closedir(dir);
}

static int tear_down(const char *title_id, const char *path) {
  (void)title_id;
  /* 0x20700: exactly two attempts, a plain unmount and one with MNT_FORCE
     (0x80000), and no sleep in between. SceShellCore's
     SceLncTerminateMountRootThread starts releasing the game mount root the
     moment the title exits, so any retry delay here becomes its abort(). */
  if (!is_mounted(path, NULL))
    return 0;

  if (unmount(path, 0) == 0 || errno == EINVAL || errno == ENOENT) {
    log_line("unmounted %s", path);
    return 0;
  }

  if (unmount(path, MNT_FORCE) == 0 || errno == EINVAL || errno == ENOENT) {
    log_line("force-unmounted %s", path);
    return 0;
  }

  log_line("unmount %s failed: %s", path, strerror(errno));
  return -1;
}

typedef struct {
  char title_id[32];
  char overlay[MAX_PATH_LEN];
  int root_index;
  int mounted;
  int watch_started;
  pid_t pid;
  char sandbox[MAX_PATH_LEN];
  time_t next_try;
  time_t next_pid_scan;
  char common_lib[MAX_PATH_LEN]; /* visible path to the runtime common/lib directory */
  char status_path[MAX_PATH_LEN];
  char diag_path[MAX_PATH_LEN];
  char status_header[512];
  uint64_t started_mono_ms;
  time_t started_wall_time; /* wall-clock start for the status header */
  int fakelib_union_mounted;
  int fakelib_merged;
  int fakelib_count;
  int mod_file_count;
  fakelib_item_t fakelib_items[MAX_FAKELIB_FILES];
} target_t;

/* Library overlay behavior:
   - locate the game's runtime-created <sandbox>/<child>/common/lib directory;
   - if another payload already mounted a layer there, merge .sprx/.prx files
     into that layer and preserve collisions as .mgv-orig;
   - otherwise create one unionfs layer owned by this payload. */

static int copy_file_bytes(const char *src, const char *dst) {
  int in_fd = -1, out_fd = -1;
  char buffer[64 * 1024];
  ssize_t n;
  struct stat src_st;

  in_fd = open(src, O_RDONLY);
  if (in_fd < 0) {
    log_line("fakelib: open %s failed: %s", src, strerror(errno));
    return -1;
  }
  if (fstat(in_fd, &src_st) != 0) {
    log_line("fakelib: stat %s failed: %s", src, strerror(errno));
    close(in_fd);
    return -1;
  }

  out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out_fd < 0) {
    log_line("fakelib: create %s failed: %s", dst, strerror(errno));
    close(in_fd);
    return -1;
  }

  int failed = 0;
  while ((n = read(in_fd, buffer, sizeof(buffer))) > 0) {
    ssize_t written = 0;
    while (written < n) {
      ssize_t w = write(out_fd, buffer + written, (size_t)(n - written));
      if (w <= 0) {
        failed = 1;
        break;
      }
      written += w;
    }
    if (failed)
      break;
  }
  if (n < 0)
    failed = 1;
  if (!failed && fsync(out_fd) != 0)
    failed = 1;
  if (fchmod(out_fd, (src_st.st_mode & 0777) | 0444) != 0)
    log_line("fakelib: chmod %s failed: %s", dst, strerror(errno));
  close(out_fd);
  close(in_fd);

  if (failed) {
    int saved = errno;
    unlink(dst);
    log_line("fakelib: copy %s -> %s failed: %s", src, dst,
             strerror(saved));
    errno = saved;
    return -1;
  }
  return 0;
}

/* Create copied .mgv-orig backups exclusively. Never truncate a pre-existing
   backup: it may be the only surviving copy of the original file. */
static int find_common_lib(const char *sandbox, char *out, size_t out_len) {
  DIR *dir = opendir(sandbox);
  if (!dir)
    return -1;

  struct dirent *entry;
  int found = 0;
  while ((entry = readdir(dir)) != NULL) {
    if (is_dot(entry->d_name) || !strncmp(entry->d_name, "_ovl_", 5))
      continue;

    char candidate[MAX_PATH_LEN];
    snprintf(candidate, sizeof(candidate), "%s/%s/common/lib", sandbox,
             entry->d_name);
    struct stat st;
    if (stat(candidate, &st) == 0 && S_ISDIR(st.st_mode)) {
      strlcpy(out, candidate, out_len);
      found = 1;
      break;
    }
  }
  closedir(dir);
  return found ? 0 : -1;
}


static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* Preserve the title's current common/lib/ampr_emu.index as
   /data/app_overlay/<TITLE>/ampr_emu.index.game. The source is opened read-only and is never modified. */
static void backup_game_ampr_index(const target_t *t, const char *orig) {
  if (!orig || !orig[0])
    return;

  char source[MAX_PATH_LEN];
  char backup[MAX_PATH_LEN];
  snprintf(source, sizeof(source), "%s/ampr_emu.index", orig);
  snprintf(backup, sizeof(backup),
           "/data/app_overlay/%s_ampr_emu.index.game", t->title_id);

  FILE *in = fopen(source, "rb");
  if (!in)
    return;

  FILE *out = fopen(backup, "wb");
  if (!out) {
    fclose(in);
    return;
  }

  char buffer[0x4000];
  size_t total = 0;
  for (;;) {
    size_t n = fread(buffer, 1, sizeof(buffer), in);
    if (n == 0)
      break;
    fwrite(buffer, 1, n, out);
    total += n;
    if (total >= 0x400000)
      break;
  }

  fclose(out);
  fclose(in);
  if (g_diag_fp) {
    fprintf(g_diag_fp, "saved %s -> %s (%ld bytes)\n", source, backup,
            (long)total);
    fflush(g_diag_fp);
  }
}

/* The original removes stale generated AMPR state with title-prefixed names
   from the root of app_overlay. The per-title .game backup is not removed. */
static void cleanup_ampr_state(const char *title_id) {
  static const char *const names[] = {
      "ampr_emu.log",
      "ampr_emu.index",
      "ampr_emu.index.tmp",
      "ampr_emu.index.bak",
      "ampr_assets.index",
      "ampr_assets.index.runtime",
      "ampr_commands.bin",
      NULL,
  };

  char path[MAX_PATH_LEN];
  for (int i = 0; names[i]; ++i) {
    snprintf(path, sizeof(path), "/data/app_overlay/%s_%s", title_id,
             names[i]);
    unlink(path);
  }
}

static void log_ampr_presence(const target_t *t, const char *when) {
  if (!t->common_lib[0]) {
    log_line("%s: %s: common/lib path is not available", t->title_id, when);
    return;
  }

  char path[MAX_PATH_LEN];
  snprintf(path, sizeof(path), "%s/libSceAmpr.sprx", t->common_lib);
  struct stat st;
  if (stat(path, &st) == 0) {
    log_line("%s: %s: libSceAmpr seen by the game: %s (%lld bytes, mtime %lld)",
             t->title_id, when, path, (long long)st.st_size,
             (long long)st.st_mtime);
  } else {
    log_line("%s: %s: libSceAmpr not visible at %s: %s", t->title_id, when,
             path, strerror(errno));
  }
}

static struct statfs *g_fsstat_cache;
static int g_fsstat_count;
static long g_fsstat_capacity;

/* Reusable getfsstat buffer. statfs entries are 0x1d8 bytes on the target.
   Allocate one spare entry and retry if the mount table grows while reading. */
static int getfsstat_cached(struct statfs **out, int flags) {
  if (!out)
    return -1;
  *out = NULL;

  if (g_fsstat_count <= 0) {
    g_fsstat_count = getfsstat(NULL, 0, flags);
    if (g_fsstat_count < 0)
      return -1;
  }

  if (g_fsstat_capacity > 0) {
    int current =
        getfsstat(g_fsstat_cache, g_fsstat_capacity, flags);
    if (current < 0)
      return -1;
    g_fsstat_count = current;
  }

  for (int attempt = 0; attempt < 8; ++attempt) {
    size_t need = (size_t)g_fsstat_count * sizeof(struct statfs);
    if (g_fsstat_cache && g_fsstat_capacity > (long)need) {
      *out = g_fsstat_cache;
      return g_fsstat_count;
    }

    free(g_fsstat_cache);
    g_fsstat_cache = NULL;
    g_fsstat_capacity = (long)(need + sizeof(struct statfs));
    g_fsstat_cache = malloc((size_t)g_fsstat_capacity);
    if (!g_fsstat_cache) {
      g_fsstat_capacity = 0;
      g_fsstat_count = 0;
      return -1;
    }

    int current =
        getfsstat(g_fsstat_cache, g_fsstat_capacity, flags);
    if (current < 0) {
      free(g_fsstat_cache);
      g_fsstat_cache = NULL;
      g_fsstat_capacity = 0;
      g_fsstat_count = 0;
      return -1;
    }
    g_fsstat_count = current;
  }

  return -1;
}

static uint32_t g_last_mount_hash;
static int g_have_mount_hash;

/* The overlay manager builds the whole snapshot in a 64 KiB heap block and flushes
   it with a single fprintf straight to appoverlay.log (0x204f6-0x20623),
   followed by free + fflush + fsync. It never passes through the log message
   buffer, so nothing is truncated, and a repeated table collapses into one
   "same N as above" line keyed by a djb2 hash of the block. */
static void snapshot_write(const char *text) {
  mkdir("/data/app_overlay", 0777);
  FILE *app_log = fopen("/data/app_overlay/appoverlay.log", "a");
  if (app_log) {
    fputs(text, app_log);
    fflush(app_log);
    fsync(fileno(app_log));
    fclose(app_log);
  }
  if (g_diag_fp) {
    fputs(text, g_diag_fp);
    fflush(g_diag_fp);
  }
}

static void log_mount_snapshot(const char *when, const char *prefix_path,
                               const char *title_id) {
  if (!g_diag_fp)
    return;

  struct statfs *mounts = NULL;
  int count = getfsstat_cached(&mounts, MNT_NOWAIT);
  if (count < 0 || !mounts) {
    log_line("mount snapshot (%s): getfsstat failed: %s", when,
             strerror(errno));
    return;
  }

  size_t prefix_len = prefix_path ? strlen(prefix_path) : 0;
  char *entries = malloc(0x10000);
  char *text = malloc(0x11000);
  if (!entries || !text) {
    free(entries);
    free(text);
    return;
  }
  size_t used = 0;
  int shown = 0;
  entries[0] = 0;

  for (int i = 0; i < count; ++i) {
    const char *from = mounts[i].f_mntfromname;
    const char *on = mounts[i].f_mntonname;

    int selected = prefix_len && strncmp(on, prefix_path, prefix_len) == 0;
    if (!selected && title_id && title_id[0])
      selected = strstr(on, title_id) != NULL ||
                 strstr(from, title_id) != NULL;
    if (!selected)
      selected = strstr(from, "shadow") != NULL ||
                 strstr(on, "shadow") != NULL ||
                 strstr(from, "app_overlay") != NULL ||
                 strstr(from, "fakelib") != NULL ||
                 strstr(from, "backport") != NULL;
    if (!selected)
      continue;

    /* Keep appending entries while at least 1 KiB remains in the buffer. */
    if (used + 0x400 >= 0x10000)
      break;

    int n = snprintf(entries + used, 0x10000 - used, "%s on %s (%s)\n",
                     from, on, mounts[i].f_fstypename);
    if (n < 0 || (size_t)n >= 0x10000 - used)
      break;
    used += (size_t)n;
    ++shown;
  }

  uint32_t hash = 0x1505;
  for (const unsigned char *h = (const unsigned char *)entries; *h; ++h)
    hash = (hash * 33U) + *h;

  if (g_have_mount_hash && hash == g_last_mount_hash)
    snprintf(text, 0x11000, "== mounts (%s): same %d as above (%d total)\n",
             when, shown, count);
  else
    snprintf(text, 0x11000, "== mounts (%s), %d total:\n%s(%d shown)\n",
             when, count, entries, shown);

  snapshot_write(text);

  g_last_mount_hash = hash;
  g_have_mount_hash = 1;
  free(entries);
  free(text);
}
static void status_stage(target_t *t, const char *stage) {
  if (!t->status_path[0] || !stage || !stage[0])
    return;
  FILE *fp = fopen(t->status_path, "w");
  if (!fp)
    return;
  uint64_t now = monotonic_ms();
  uint64_t elapsed = now >= t->started_mono_ms
                         ? now - t->started_mono_ms
                         : 0;
  fprintf(fp, "%s\nstage: %s (%llu ms after start)\n", t->status_header,
          stage, (unsigned long long)elapsed);
  fclose(fp);
}

static void init_status_file(target_t *t, pid_t syscore_pid) {
  if (t->status_path[0])
    return;

  snprintf(t->status_path, sizeof(t->status_path),
           "/data/app_overlay/running_%s.txt", t->title_id);
  snprintf(t->diag_path, sizeof(t->diag_path),
           "/data/app_overlay/diag_%s.txt", t->title_id);
  if (!t->started_mono_ms)
    t->started_mono_ms = monotonic_ms();
  if (!t->started_wall_time)
    t->started_wall_time = time(NULL);

  mkdir("/data/app_overlay", 0777);
  if (g_diag_fp) {
    fclose(g_diag_fp);
    g_diag_fp = NULL;
  }
  g_diag_fp = fopen(t->diag_path, "w");
  if (!g_diag_fp)
    log_line("%s: cannot open diagnostic file %s: %s", t->title_id,
             t->diag_path, strerror(errno));

  struct tm local_tm;
  char started[64] = "unknown";
  if (localtime_r(&t->started_wall_time, &local_tm))
    strftime(started, sizeof(started), "%Y-%m-%d %H:%M:%S", &local_tm);

  snprintf(t->status_header, sizeof(t->status_header),
           "%s pid %d sandbox %s, started %s", t->title_id,
           (int)syscore_pid, t->sandbox, started);
}

static void list_directory(const char *label, const char *path,
                           int max_entries, const char *filter) {
  DIR *dir = opendir(path);
  if (!dir) {
    log_line("%s: opendir %s failed: %s", label, path, strerror(errno));
    return;
  }

  int shown = 0;
  int matched = 0;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (is_dot(entry->d_name))
      continue;
    if (filter && filter[0] && !strstr(entry->d_name, filter))
      continue;

    ++matched;
    if (max_entries > 0 && shown >= max_entries)
      continue;

    char full[MAX_PATH_LEN];
    struct stat st;
    snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
    if (lstat(full, &st) != 0) {
      log_line("%s: %s (lstat failed: %s)", label, entry->d_name,
               strerror(errno));
    } else if (S_ISDIR(st.st_mode)) {
      log_line("%s: dir  %s", label, entry->d_name);
    } else if (S_ISLNK(st.st_mode)) {
      char target[MAX_PATH_LEN];
      ssize_t n = readlink(full, target, sizeof(target) - 1);
      if (n >= 0) {
        target[n] = '\0';
        log_line("%s: link %s -> %s", label, entry->d_name, target);
      } else {
        log_line("%s: link %s (readlink failed: %s)", label, entry->d_name,
                 strerror(errno));
      }
    } else if (S_ISREG(st.st_mode)) {
      log_line("%s: file %s (%lld bytes)", label, entry->d_name,
               (long long)st.st_size);
    } else {
      log_line("%s: other %s (mode 0%o)", label, entry->d_name,
               (unsigned)(st.st_mode & S_IFMT));
    }
    ++shown;
  }
  closedir(dir);
  log_line("%s: %d matching entr(y/ies), %d displayed", label, matched, shown);
}

/* Resolve a pre-existing unionfs layer on common/lib. Ignore sources outside
   the supported writable data roots and never stack a second unionfs over a
   layer that can be reused. */
static int resolve_foreign_layer_path(const char *path, char *out,
                                      size_t out_len) {
  struct statfs fs;
  if (statfs(path, &fs) != 0)
    return 0;
  if (strcmp(fs.f_fstypename, "unionfs") != 0)
    return 0;
  if (strcmp(fs.f_mntonname, path) != 0)
    return 0;

  const char *from = fs.f_mntfromname;
  if (strncmp(from, "<above>:", 8) == 0)
    from += 8;
  if (strncmp(from, "/data/", 6) != 0 && strncmp(from, "/user/data/", 11) != 0)
    return 0;
  if (strstr(from, "/app_overlay/") != NULL)
    return 0;

  size_t mount_len = strlen(fs.f_mntonname);
  const char *suffix = path + mount_len;
  if (snprintf(out, out_len, "%s%s", from, suffix) >= (int)out_len)
    return 0;
  return dir_exists(out);
}
static void restore_merged_fakelib(target_t *t) {
  /* 0x1ee74-0x1ef83: the registry is walked forward. For every entry the
     destination is unlinked first (0x1eee0), and only then, when the entry
     carries a backup flag, the .mgv-orig is renamed back (0x1ef38-0x1ef65).
     A failed rename is reported and the loop moves on; there is no copy
     fallback in the overlay manager. */
  for (int i = 0; i < t->fakelib_count; ++i) {
    fakelib_item_t *item = &t->fakelib_items[i];
    if (!item->installed)
      continue;

    if (unlink(item->destination) != 0)
      log_line("fakelib: remove %s failed: %s", item->destination,
               strerror(errno));
    else
      log_line("fakelib: removed %s", item->destination);

    if (item->had_original) {
      if (rename(item->backup, item->destination) != 0)
        log_line("fakelib: put back %s failed: %s", item->destination,
                 strerror(errno));
      else
        log_line("fakelib: %s put back", item->destination);
    }
    item->installed = 0;
  }
  t->fakelib_count = 0;
  t->fakelib_merged = 0;
  t->common_lib[0] = '\0';
}
static void fakelib_register(target_t *t, const char *destination,
                             int had_backup) {
  if (t->fakelib_count >= MAX_FAKELIB_FILES)
    return;
  fakelib_item_t *item = &t->fakelib_items[t->fakelib_count++];
  memset(item, 0, sizeof(*item));
  snprintf(item->backup, sizeof(item->backup), "%s.mgv-orig", destination);
  strlcpy(item->destination, destination, sizeof(item->destination));
  const char *slash = strrchr(destination, '/');
  strlcpy(item->name, slash ? slash + 1 : destination, sizeof(item->name));
  item->had_original = had_backup;
  item->installed = 1;
  t->fakelib_merged = 1;
}

static int place_fakelib_file(target_t *t, const char *source,
                              const char *target_dir, const char *name) {
  char destination[MAX_PATH_LEN], backup[MAX_PATH_LEN];
  snprintf(destination, sizeof(destination), "%s/%s", target_dir, name);
  snprintf(backup, sizeof(backup), "%s.mgv-orig", destination);

  struct stat source_st, dest_st;
  if (stat(source, &source_st) != 0 || !S_ISREG(source_st.st_mode)) {
    log_line("fakelib: %s is not a readable regular file", source);
    return -1;
  }

  /* 0x20911-0x20951: a .mgv-orig left behind by an interrupted launch goes
     back before anything else is decided. */
  int has_dest = lstat(destination, &dest_st) == 0;
  if (!has_dest && lstat(backup, NULL) == 0) {
    if (rename(backup, destination) == 0) {
      log_line("%s: the other tool's file left aside by an earlier launch "
               "put back", destination);
      has_dest = lstat(destination, &dest_st) == 0;
    }
  }

  /* 0x20973-0x20991 compares exactly two 32-bit words - st_dev then st_ino -
     because both __dev_t and __ino_t are 4 bytes wide here. Equal means the
     file already in place is our own copy from an earlier launch, so it is
     reused and registered (0x209a7-0x209ea) instead of being replaced. */
  if (has_dest && dest_st.st_dev == source_st.st_dev &&
      dest_st.st_ino == source_st.st_ino) {
    fakelib_register(t, destination, lstat(backup, NULL) == 0);
    log_line("%s is ours from an earlier launch, reused", destination);
    return 0;
  }

  int had_original = 0;
  if (has_dest) {
    /* 0x20b21-0x20b54: the other tool's original is moved aside. A backup
       that already exists is a hard failure (0x20ba3 returns -1). */
    if (lstat(backup, NULL) == 0) {
      log_line("%s (%lld bytes) and %s both exist: left as they are",
               destination, (long long)dest_st.st_size, backup);
      return -1;
    }
    if (rename(destination, backup) != 0) {
      log_line("%s (%lld bytes) cannot be set aside: %s", destination,
               (long long)dest_st.st_size, strerror(errno));
      return -1;
    }
    log_line("%s of the other tool (%lld bytes) set aside as .mgv-orig for "
             "this launch", destination, (long long)dest_st.st_size);
    had_original = 1;
  }

  /* 0x20a31-0x20a39: a hard link places our file without copying and keeps
     st_dev/st_ino identical, which is what lets the next launch recognise it.
     A 64 KiB copy with fchmod 0777 and fsync is only the fallback
     (0x20a4a-0x20afd). */
  if (link(source, destination) != 0) {
    int link_error = errno;
    if (copy_file_bytes(source, destination) != 0) {
      log_line("link %s refused (%s), copy failed too; source %s (%lld bytes), "
               "target dir %s", destination, strerror(link_error), source,
               (long long)source_st.st_size, target_dir);
      if (had_original && rename(backup, destination) == 0) {
        log_line("%s: the other tool's file put back", destination);
        return 0;
      }
      if (!had_original)
        unlink(destination);
      return -1;
    }
    log_line("link %s refused (%s), copied instead; source %s (%lld bytes)",
             destination, strerror(link_error), source,
             (long long)source_st.st_size);
  }

  fakelib_register(t, destination, had_original);
  log_line("%s placed (%lld bytes)", destination,
           (long long)source_st.st_size);
  return 1;
}

static int merge_fakelib_into_existing_layer(target_t *t,
                                              const char *fakelib_dir,
                                              const char *backing_lib,
                                              const char *visible_lib) {
  DIR *dir = opendir(fakelib_dir);
  if (!dir) {
    log_line("fakelib: opendir %s failed: %s", fakelib_dir, strerror(errno));
    return -1;
  }

  struct dirent *entry;
  int placed = 0;
  int failed = 0;
  int seen = 0;

  /* Limit the library scan to the first eight directory entries. */
  while ((entry = readdir(dir)) != NULL && seen < 8) {
    if (is_dot(entry->d_name))
      continue;
    ++seen;
    if (!is_library_file(entry->d_name)) {
      log_line("%s/%s is not a library (.sprx/.prx), skipped", fakelib_dir,
               entry->d_name);
      continue;
    }

    char source[MAX_PATH_LEN];
    snprintf(source, sizeof(source), "%s/%s", fakelib_dir, entry->d_name);

    int result =
        place_fakelib_file(t, source, backing_lib, entry->d_name);
    if (result < 0 && strcmp(backing_lib, visible_lib) != 0) {
      log_line("%s: not placed by the layer's directory, trying through the mount point %s",
               entry->d_name, visible_lib);
      result = place_fakelib_file(t, source, visible_lib, entry->d_name);
    }

    if (result < 0) {
      ++failed;
      log_line("%s: not placed at all, the game runs without it (no second unionfs on purpose)",
               entry->d_name);
    } else if (result > 0) {
      ++placed;
    }
  }

  closedir(dir);
  /* 0x1e28e-0x1e2db: the layer is listed again after the merge so a session
     that raced with another payload stays visible in the log. */
  log_line("fakelib: existing layer %s: %d file(s) linked into it, no unionfs "
           "of ours", backing_lib, placed);
  if (failed)
    log_line("fakelib: %d file(s) could not be placed", failed);
  return failed ? -1 : placed;
}

static int prepare_fakelib(target_t *t) {
  char fakelib_dir[MAX_PATH_LEN];
  snprintf(fakelib_dir, sizeof(fakelib_dir), "%s/fakelib", t->overlay);
  int have_fakelib = dir_exists(fakelib_dir);

  char common_lib[MAX_PATH_LEN] = {0};
  int waited_ms = 0;
  /* Wait for the runtime-created child/common/lib path; do not assume that its
     inner sandbox directory name is fixed. */
  while (!g_stop && waited_ms <= 15000) {
    if (find_common_lib(t->sandbox, common_lib, sizeof(common_lib)) == 0)
      break;
    usleep(5000);
    waited_ms += 5;
  }
  if (!common_lib[0]) {
    log_line("fakelib: no <sandbox>/*/common/lib after %d ms", waited_ms);
    return 0;
  }

  strlcpy(t->common_lib, common_lib, sizeof(t->common_lib));
  status_stage(t, "system libs before our fakelib");
  list_directory("system libs before our fakelib", common_lib, 20, "ampr");
  list_directory("our fakelib directory", fakelib_dir, 40, NULL);
  if (!have_fakelib) {
    list_directory("system libs (no fakelib of ours)", common_lib, 200, NULL);
    return 0;
  }

  char backing_lib[MAX_PATH_LEN] = {0};
  if (resolve_foreign_layer_path(common_lib, backing_lib,
                                 sizeof(backing_lib))) {
    log_line("other tool's library layer before ours: %s -> %s",
             common_lib, backing_lib);
    log_line("adding our fakelib files to the existing library layer (no second unionfs)");
    merge_fakelib_into_existing_layer(t, fakelib_dir, backing_lib, common_lib);
    return 0;
  }

  log_line("mounting fakelib (unionfs over the system libs)");
  if (mount_logged("unionfs", t->title_id, fakelib_dir, common_lib) == 0) {
    t->fakelib_union_mounted = 1;
    return 0;
  }

  log_line("%s: fakelib not placed at all; game continues without it",
           t->title_id);
  return 0;
}

static int release_fakelib(target_t *t) {
  int failed = 0;
  /* 0x1ee4c: the unionfs over common/lib is released whenever we put it
     there - the flag means that ([rbp-0x58] set at 0x1e4de, cleared at
     0x1e522 when the files were merged into an existing layer instead).
     There is no ownership test: a guard that guesses wrong leaves this
     child mount inside the sandbox and SceShellCore's
     SceLncTerminateMountRootThread aborts on its own unmount
     (process_mount.cpp:8279). */
  if (t->fakelib_union_mounted) {
    if (tear_down(t->title_id, t->common_lib) != 0)
      failed = 1;
    else {
      t->fakelib_union_mounted = 0;
      t->common_lib[0] = '\0';
    }
  }
  if (!t->fakelib_union_mounted && t->fakelib_merged)
    restore_merged_fakelib(t);
  if (!t->fakelib_union_mounted && !t->fakelib_merged)
    t->common_lib[0] = '\0';
  return failed ? -1 : 0;
}

static target_t g_targets[MAX_TARGETS];
static int g_target_count = 0;
static time_t g_next_discovery = 0;

static int looks_like_title(const char *name) {
  if (!name || strlen(name) != 9)
    return 0;
  if (strncmp(name, "PPSA", 4) != 0 && strncmp(name, "CUSA", 4) != 0)
    return 0;
  for (int i = 4; i < 9; ++i)
    if (name[i] < '0' || name[i] > '9')
      return 0;
  return 1;
}

static int target_index(const char *title) {
  for (int i = 0; i < g_target_count; ++i)
    if (!strcmp(g_targets[i].title_id, title))
      return i;
  return -1;
}

/* Rescan roots continuously so USB storage mounted after payload startup is
   picked up without restarting the watcher. Existing active targets are never
   redirected to a different root during a game session. */
static void discover_targets(void) {
  for (int r = 0; g_roots[r]; ++r) {
    DIR *dir = opendir(g_roots[r]);
    if (!dir)
      continue;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      if (!looks_like_title(entry->d_name))
        continue;

      char overlay[MAX_PATH_LEN];
      snprintf(overlay, sizeof(overlay), "%s/%s", g_roots[r], entry->d_name);
      if (!dir_exists(overlay))
        continue;

      int index = target_index(entry->d_name);
      if (index >= 0) {
        target_t *t = &g_targets[index];
        if (!t->mounted &&
            (r < t->root_index || !dir_exists(t->overlay))) {
          strlcpy(t->overlay, overlay, sizeof(t->overlay));
          t->root_index = r;
          log_line("target %s directory selected: %s", t->title_id,
                   t->overlay);
        }
        continue;
      }

      if (g_target_count == MAX_TARGETS) {
        log_line("target limit (%d) reached; ignoring %s", MAX_TARGETS,
                 entry->d_name);
        continue;
      }

      target_t *t = &g_targets[g_target_count++];
      memset(t, 0, sizeof(*t));
      strlcpy(t->title_id, entry->d_name, sizeof(t->title_id));
      strlcpy(t->overlay, overlay, sizeof(t->overlay));
      t->root_index = r;
      log_line("target discovered: %s -> %s", t->title_id, t->overlay);
    }

    closedir(dir);
  }
}

/* Wait for the matching sandbox to expose a complete app0/sce_sys tree. */
static int find_sandbox_for(const char *title_id, char *out, size_t out_len) {
  DIR *dir = opendir(SANDBOX_ROOT);
  if (!dir)
    return -1;
  size_t title_len = strlen(title_id);
  long best_index = -1;
  char best[MAX_PATH_LEN] = {0};
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (strncmp(entry->d_name, title_id, title_len) != 0)
      continue;
    if (entry->d_name[title_len] != '_')
      continue;
    char *end = NULL;
    errno = 0;
    long index = strtol(entry->d_name + title_len + 1, &end, 10);
    if (errno != 0 || !end || *end != '\0')
      continue;
    char app0[MAX_PATH_LEN], sce[MAX_PATH_LEN];
    snprintf(app0, sizeof(app0), "%s/%s/app0", SANDBOX_ROOT, entry->d_name);
    snprintf(sce, sizeof(sce), "%s/sce_sys", app0);
    if (!dir_exists(app0))
      continue;
    if (!dir_exists(sce))
      continue; /* Wait until the game sandbox has finished creating app0. */
    if (best_index < 0 || index < best_index) {
      best_index = index;
      snprintf(best, sizeof(best), "%s", entry->d_name);
    }
  }
  closedir(dir);
  if (best_index < 0)
    return -1;
  snprintf(out, out_len, "%s/%s", SANDBOX_ROOT, best);
  return 0;
}

/*
 * The PS5 Payload SDK's sysctl sample walks KERN_PROC_PROC records by
 * ki_structsize. Do not treat the result as a flat sizeof(kinfo_proc) array:
 * the kernel controls the record stride.
 */
extern int sceKernelGetAppInfo(pid_t pid, void *info);

static int get_process_title_id(pid_t pid, char title_id[10]) {
  unsigned char info[0x60];
  memset(info, 0, sizeof(info));
  if (sceKernelGetAppInfo(pid, info) != 0)
    return -1;

  memcpy(title_id, info + 0x10, 9);
  title_id[9] = '\0';

  if (strncmp(title_id, "PPSA", 4) != 0 &&
      strncmp(title_id, "CUSA", 4) != 0)
    return -1;
  return 0;
}

static pid_t find_pid_by_comm(const char *comm, int verbose) {
  int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t len = 0;
  if (verbose)
    log_line("process scan started: %s", comm);
  if (sysctl(mib, (unsigned int)IOV_COUNT(mib), NULL, &len, NULL, 0) != 0) {
    if (verbose)
      log_line("sysctl(KERN_PROC_PROC) size query for %s failed: %s", comm,
               strerror(errno));
    return -1;
  }
  if (len < sizeof(struct kinfo_proc)) {
    if (verbose)
      log_line("sysctl(KERN_PROC_PROC) returned an invalid size for %s: %zu",
               comm, len);
    return -1;
  }

  char *buf = malloc(len);
  if (!buf) {
    if (verbose)
      log_line("process list allocation (%zu bytes) failed: %s", len,
               strerror(errno));
    return -1;
  }

  size_t actual_len = len;
  if (sysctl(mib, (unsigned int)IOV_COUNT(mib), buf, &actual_len, NULL, 0) !=
      0) {
    if (verbose)
      log_line("sysctl(KERN_PROC_PROC) read for %s failed: %s", comm,
               strerror(errno));
    free(buf);
    return -1;
  }

  if (verbose)
    log_line("process scan %s: received %zu bytes", comm, actual_len);
  pid_t found = -1;
  size_t offset = 0;
  while (offset < actual_len) {
    size_t remaining = actual_len - offset;
    if (remaining < sizeof(int)) {
      if (verbose)
        log_line("process list for %s ends with a truncated record size", comm);
      break;
    }

    int record_size = 0;
    memcpy(&record_size, buf + offset, sizeof(record_size));
    if (record_size < (int)sizeof(struct kinfo_proc) ||
        (size_t)record_size > remaining) {
      if (verbose)
        log_line("process list for %s has invalid record size %d (remaining %zu)",
                 comm, record_size, remaining);
      break;
    }

    const struct kinfo_proc *kp =
        (const struct kinfo_proc *)(const void *)(buf + offset);
    if (strncmp(kp->ki_comm, comm, sizeof(kp->ki_comm)) == 0) {
      pid_t candidate = kp->ki_pid;
      found = candidate;
      break;
    }
    offset += (size_t)record_size;
  }

  free(buf);
  if (verbose) {
    if (found < 0)
      log_line("process %s not found in KERN_PROC_PROC (%zu bytes scanned)",
               comm, offset);
    else
      log_line("process %s found: pid %d", comm, (int)found);
  }
  return found;
}

static pid_t find_syscore_pid(void) {
  return find_pid_by_comm("SceSysCore.elf", 1);
}

/* Register one NOTE_EXIT event. Capture post-launch diagnostics after 1.5 s,
   then wait indefinitely for the process-exit event. */
static int watch_game_process(target_t *t, pid_t pid, int *exit_status,
                              uint64_t *elapsed_ms) {
  int kq = kqueue();
  if (kq < 0) {
    log_line("kqueue for %s pid %d failed: %s", t->title_id, (int)pid,
             strerror(errno));
    return -1;
  }

  struct kevent change;
  EV_SET(&change, (uintptr_t)pid, EVFILT_PROC,
         EV_ADD | EV_ENABLE | EV_CLEAR, NOTE_EXIT, 0, NULL);
  if (kevent(kq, &change, 1, NULL, 0, NULL) < 0) {
    int saved = errno;
    close(kq);
    errno = saved;
    log_line("kevent registration for %s pid %d failed: %s", t->title_id,
             (int)pid, strerror(errno));
    return -1;
  }

  uint64_t started_ms =
      t->started_mono_ms ? t->started_mono_ms : monotonic_ms();

  int first_wait = 1;
  int result = -1;
  int status = -1;

  for (;;) {
    struct kevent event;
    struct timespec first_timeout;
    struct timespec *timeout_ptr = NULL;

    if (first_wait) {
      first_timeout.tv_sec = 1;
      first_timeout.tv_nsec = 500000000L;
      timeout_ptr = &first_timeout;
    }

    int r = kevent(kq, NULL, 0, &event, 1, timeout_ptr);
    if (r == 0 && first_wait) {
      status_stage(t, "game running, taking the 1.5 s snapshot");
      log_mount_snapshot("1.5 s after start", t->sandbox, t->title_id);
      log_ampr_presence(t, "1.5 s after start");
      list_directory("other tool's library layer, 1.5 s after start",
                     t->common_lib, 40, NULL);
      status_stage(t, "game running with the overlay (after the 1.5 s snapshot)");
      first_wait = 0;
      continue;
    }

    if (r > 0) {
      status = (int)event.data;
      result = 0;
      break;
    }

    if (r < 0 && errno == EINTR) {
      if (g_stop) {
        status = -1;
        break;
      }
      continue;
    }

    if (r < 0) {
      log_line("kevent wait for %s pid %d failed: %s", t->title_id, (int)pid,
               strerror(errno));
      status = -1;
      break;
    }

    /* A zero result after the first timeout should only be possible if
       another finite timeout was introduced; treat it as a retry. */
    first_wait = 0;
  }

  close(kq);

  uint64_t finished_ms = monotonic_ms();
  uint64_t elapsed = finished_ms >= started_ms ? finished_ms - started_ms : 0;
  if (elapsed_ms)
    *elapsed_ms = elapsed;
  if (exit_status)
    *exit_status = status;
  return result;
}

static void paths_for(const target_t *t, char *app0, char *orig, char *mod,
                      char *tree) {
  snprintf(app0, MAX_PATH_LEN, "%s/app0", t->sandbox);
  snprintf(orig, MAX_PATH_LEN, "%s/%s", t->sandbox, ORIG_NAME);
  snprintf(mod, MAX_PATH_LEN, "%s/%s", t->sandbox, MOD_NAME);
  snprintf(tree, MAX_PATH_LEN, "%s/%s", t->sandbox, TREE_NAME);
}

static int unmount_target(target_t *t, const char *reason) {
  if (!t->mounted && !t->sandbox[0])
    return 0;

  char app0[MAX_PATH_LEN], orig[MAX_PATH_LEN], mod[MAX_PATH_LEN],
      tree[MAX_PATH_LEN];
  paths_for(t, app0, orig, mod, tree);

  /* 0x1ed0e-0x1ed15: the layer over app0 is released FIRST and with no
     ownership test. SceShellCore unmounts the game mount root as soon as the
     title exits, and a child mount left on <sandbox>/app0 makes that unmount
     fail: process_mount.cpp:8279 then calls abort() from
     SceLncTerminateMountRootThread. A guard that guesses wrong keeps the
     mount exactly when it has to disappear, so no guard is used here. */
  int failed = 0;
  if (tear_down(t->title_id, app0) != 0)
    failed = 1;

  /* 0x1ee2b: the mod files, then the original, and the library layer last
     (0x1ee4c), which is also where the fakelib registry is restored
     (0x1ee74). */
  if (tear_down(t->title_id, mod) != 0)
    failed = 1;
  if (tear_down(t->title_id, orig) != 0)
    failed = 1;
  if (release_fakelib(t) != 0)
    failed = 1;

  if (failed) {
    log_line("%s: layers still mounted after %s; retaining overlay paths",
             t->title_id, reason);
    return -1;
  }

  rm_tree(tree);
  rmdir(tree);
  rmdir(mod);
  rmdir(orig);
  t->mounted = 0;
  t->pid = 0;
  t->common_lib[0] = '\0';
  log_line("%s: released (%s)", t->title_id, reason);
  if (g_diag_fp) {
    fflush(g_diag_fp);
    fsync(fileno(g_diag_fp));
    fclose(g_diag_fp);
    g_diag_fp = NULL;
  }
  t->status_path[0] = '\0';
  t->diag_path[0] = '\0';
  t->status_header[0] = '\0';
  t->started_mono_ms = 0;
  t->started_wall_time = 0;
  t->sandbox[0] = '\0';
  t->mod_file_count = 0;
  return 0;

}

static int mount_target(target_t *t, const char *sandbox) {
  char app0[MAX_PATH_LEN], orig[MAX_PATH_LEN], mod[MAX_PATH_LEN],
      tree[MAX_PATH_LEN];
  strlcpy(t->sandbox, sandbox, sizeof(t->sandbox));
  paths_for(t, app0, orig, mod, tree);

  if (layer_is_ours(app0, tree)) {
    log_line("%s: overlay already mounted on app0", t->title_id);
    t->mounted = 1;
    return 0;
  }

  if (!t->status_path[0]) {
    pid_t syscore_pid = find_syscore_pid();
    init_status_file(t, syscore_pid);
    status_stage(t, "sandbox found");
  }

  cleanup_ampr_state(t->title_id);
  if (prepare_fakelib(t) != 0)
    log_line("%s: fakelib preparation had errors; continuing with app0 overlay",
             t->title_id);

  if (mkdir(orig, 0755) != 0 && errno != EEXIST) {
    log_line("%s: mkdir %s failed: %s", t->title_id, orig, strerror(errno));
    unmount_target(t, "work directory creation failed");
    return -1;
  }
  if (mkdir(mod, 0755) != 0 && errno != EEXIST) {
    log_line("%s: mkdir %s failed: %s", t->title_id, mod, strerror(errno));
    unmount_target(t, "work directory creation failed");
    return -1;
  }
  if (mkdir(tree, 0755) != 0 && errno != EEXIST) {
    log_line("%s: mkdir %s failed: %s", t->title_id, tree, strerror(errno));
    unmount_target(t, "work directory creation failed");
    return -1;
  }
  if (is_mounted(orig, NULL) || is_mounted(mod, NULL) ||
      is_mounted(tree, NULL)) {
    log_line("%s: an overlay work directory is already mounted; refusing to "
             "reuse it",
             t->title_id);
    return -1;
  }

  /* The overlay manager does not abort on a failed mount: every failure jumps to the
     shared report at 0x1e7d0 (app0 -> _ovl_orig at 0x1e59d, the mod mount at
     0x1e610, the tree gates at 0x1e699/0x1e6a6, the tree mount at 0x1f01a).
     The remaining mounts are skipped, but the eboot.bin probe, the app0
     listing, the mount snapshot and the libSceAmpr check still run, and the
     index backup is gated only on the app0 -> _ovl_orig result. */
  log_line("%s: mounting app0 -> _ovl_orig (nullfs)", t->title_id);
  int app0_orig_mount = mount_logged("nullfs", t->title_id, app0, orig);
  int app0_orig_ok = (app0_orig_mount == 0);
  int mod_ok = 0;
  int tree_ok = 0;
  tree_stats_t st;
  memset(&st, 0, sizeof(st));

  if (!app0_orig_ok) {
    log_line("%s: skipping the remaining mounts after the app0 -> _ovl_orig "
             "failure",
             t->title_id);
  } else {
    log_line("%s: mounting the mod files -> _ovl_mod (nullfs)", t->title_id);
    mod_ok = (mount_logged("nullfs", t->title_id, t->overlay, mod) == 0);
    if (!mod_ok) {
      log_line("%s: skipping the tree build after the mod mount failure",
               t->title_id);
    } else {
      rm_tree(tree);
      log_line("%s: building app0 overlay tree", t->title_id);
      link_tree(orig, t->overlay, tree, "", 0, &st);
      log_line("%s: tree %s: %d dirs, %d game links, %d mod links, %d errors",
               t->title_id, tree, st.dirs, st.game_links, st.mod_links,
               st.errors);
      t->mod_file_count = st.mod_links;

      if (st.errors != 0) {
        log_line("%s: not covering app0 (mod links %d, errors %d)",
                 t->title_id, st.mod_links, st.errors);
      } else if (st.mod_links <= 0) {
        log_line("%s: no mod links, app0 left untouched", t->title_id);
      } else {
        log_line("%s: mounting the tree over app0 (nullfs)", t->title_id);
        tree_ok = (mount_logged("nullfs", t->title_id, tree, app0) == 0);
        if (!tree_ok) {
          log_line("%s: the tree mount over app0 failed", t->title_id);
        } else if (st.first_mod[0]) {
          char link_path[MAX_PATH_LEN], link_target[MAX_PATH_LEN];
          char via_game[MAX_PATH_LEN], via_mod[MAX_PATH_LEN];
          struct stat gs, ms;
          snprintf(link_path, sizeof(link_path), "%s/%s", tree, st.first_mod);
          snprintf(via_game, sizeof(via_game), "%s/%s", app0, st.first_mod);
          snprintf(via_mod, sizeof(via_mod), "%s/%s", t->overlay,
                   st.first_mod);

          ssize_t link_len =
              readlink(link_path, link_target, sizeof(link_target) - 1);
          if (link_len >= 0) {
            link_target[link_len] = '\0';
            if (strstr(link_target, MOD_NAME "/"))
              log_line("%s: verify %s: MOD LINK OK -> %s", t->title_id,
                       st.first_mod, link_target);
            else
              log_line("%s: verify %s: unexpected symlink target -> %s",
                       t->title_id, st.first_mod, link_target);
          } else {
            log_line("%s: verify %s: readlink failed: %s", t->title_id,
                     st.first_mod, strerror(errno));
          }

          if (stat(via_game, &gs) == 0 && stat(via_mod, &ms) == 0) {
            log_line("%s: visible file sizes: app0=%lld mod=%lld",
                     t->title_id, (long long)gs.st_size,
                     (long long)ms.st_size);
          } else {
            log_line("%s: cannot stat first replacement through app0/mod: %s",
                     t->title_id, strerror(errno));
          }
        }
      }
    }
  }

  if (tree_ok) {
    t->mounted = 1;
    log_line("%s: overlay active on %s", t->title_id, sandbox);
    log_line("%s: applied %s -> %s", t->title_id, t->overlay, sandbox);
    status_stage(t, "right after the overlay");
  }

  /* Diagnostics run whatever the mount results were. The eboot.bin root is
     selected with cmove at 0x1e84e: _ovl_orig when the app0 -> _ovl_orig nullfs
     mount returned 0, app0 otherwise. The same root feeds the "game app0 root
     (original)" listing at 0x1e8da, and the index backup at 0x1e8f4 runs only
     when the app0 -> _ovl_orig mount succeeded (gate at 0x1e8f0). */
  /* The overlay manager prints this summary straight to the diagnostic stream and
     only when that stream is open (gate at 0x1e7de, fprintf at 0x1e812);
     it is not routed through the stage logger. */
  if (g_diag_fp) {
    fprintf(g_diag_fp,
            "overlay: lib %d orig %d mod %d tree %d, %d mod links, %d game "
            "links, %d errors\n",
            t->fakelib_union_mounted ? 1 : 0, app0_orig_ok ? 1 : 0,
            mod_ok ? 1 : 0, tree_ok ? 1 : 0, st.mod_links, st.game_links,
            st.errors);
    fflush(g_diag_fp);
  }

  const char *app0_root = app0_orig_ok ? orig : app0;

  char eboot_path[MAX_PATH_LEN];
  struct stat eboot_st;
  snprintf(eboot_path, sizeof(eboot_path), "%s/eboot.bin", app0_root);
  if (stat(eboot_path, &eboot_st) == 0) {
    log_line("eboot.bin: %lld bytes, mtime %lld", (long long)eboot_st.st_size,
             (long long)eboot_st.st_mtime);
  } else {
    log_line("eboot.bin: stat failed (%s)", strerror(errno));
  }

  list_directory("game app0 root (original)", app0_root, 200, NULL);
  if (app0_orig_ok)
    backup_game_ampr_index(t, orig);
  log_mount_snapshot("right after the overlay", t->sandbox, t->title_id);
  log_ampr_presence(t, "right after the overlay");
  list_directory("system libs right after the overlay", t->common_lib, 200,
                 NULL);

  /* The overlay manager leaves a partially mounted stack in place and relies on the
     later teardown. The port still rolls back here so a failed attempt does not
     block the next one through the stale-mount guard above. */
  if (!tree_ok) {
    unmount_target(t, "mount rollback");
    return -1;
  }
  return 0;
}

static int wait_for_sandbox(const char *title_id, char *out,
                            size_t out_len, uint64_t *waited_ms) {
  uint64_t started = monotonic_ms();
  for (;;) {
    if (find_sandbox_for(title_id, out, out_len) == 0) {
      if (waited_ms)
        *waited_ms = monotonic_ms() - started;
      return 0;
    }
    uint64_t elapsed = monotonic_ms() - started;
    if (elapsed >= 15000) {
      if (waited_ms)
        *waited_ms = elapsed;
      return -1;
    }
    usleep(20000);
  }
}

static int register_syscore_watcher(pid_t syscore_pid) {
  int kq = kqueue();
  if (kq < 0) {
    log_line("kqueue for SceSysCore pid %d failed: %s", (int)syscore_pid,
             strerror(errno));
    return -1;
  }

  struct kevent change;
  EV_SET(&change, (uintptr_t)syscore_pid, EVFILT_PROC,
         EV_ADD | EV_ENABLE | EV_CLEAR,
         NOTE_FORK | NOTE_EXEC | NOTE_TRACK, 0, NULL);
  if (kevent(kq, &change, 1, NULL, 0, NULL) < 0) {
    int saved = errno;
    close(kq);
    errno = saved;
    log_line("kevent registration for SceSysCore pid %d failed: %s",
             (int)syscore_pid, strerror(errno));
    return -1;
  }
  return kq;
}

static void handle_game_exec(pid_t game_pid, const char *title_id) {
  if (is_title_blocked(title_id)) {
    log_line("%s (pid %d): auto-blocked by config; no overlay will be applied",
             title_id, (int)game_pid);
    notifyf("App Overlay: %s - skipped by blocklist", title_id);
    return;
  }

  discover_targets();
  int index = target_index(title_id);
  if (index < 0) {
    log_line("%s (pid %d): no per-title overlay directory found", title_id,
             (int)game_pid);
    return;
  }

  target_t *t = &g_targets[index];
  if (t->mounted) {
    log_line("%s (pid %d): overlay is already active", title_id,
             (int)game_pid);
    return;
  }

  t->started_mono_ms = monotonic_ms();
  t->started_wall_time = time(NULL);

  char sandbox[MAX_PATH_LEN] = {0};
  uint64_t waited_ms = 0;
  if (wait_for_sandbox(title_id, sandbox, sizeof(sandbox), &waited_ms) != 0) {
    log_line("%s (pid %d): overlay %s found, but no sandbox with app0 after %llu ms",
             title_id, (int)game_pid, t->overlay,
             (unsigned long long)waited_ms);
    notifyf("App Overlay: %s - game sandbox not found", title_id);
    return;
  }

  log_line("%s (pid %d): overlay %s, sandbox %s (ready after %llu ms)",
           title_id, (int)game_pid, t->overlay, sandbox,
           (unsigned long long)waited_ms);

  t->pid = game_pid;
  if (mount_target(t, sandbox) != 0) {
    notifyf("App Overlay: %s - nothing mounted, see %s", title_id, LOG_FILE);
    t->pid = 0;
    t->sandbox[0] = '\0';
    return;
  }

  const char *fakelib_suffix = "";
  if (t->fakelib_merged)
    fakelib_suffix = " + fakelib (in the existing layer)";
  else if (t->fakelib_union_mounted)
    fakelib_suffix = " + fakelib";

  notifyf("App Overlay: %s - %d mod file(s)%s", title_id,
          t->mod_file_count, fakelib_suffix);

  int exit_status = -1;
  uint64_t elapsed_ms = 0;
  int watched =
      watch_game_process(t, game_pid, &exit_status, &elapsed_ms);
  if (watched != 0)
    log_line("watch pid %d failed (%s); assuming it exited", (int)game_pid,
             strerror(errno));

  log_line("%s (pid %d) exited after %llu s, status 0x%x", title_id,
           (int)game_pid,
           (unsigned long long)(elapsed_ms / 1000ULL), exit_status);
  log_line("exited after %llu ms, status 0x%x",
           (unsigned long long)elapsed_ms, exit_status);
  status_stage(t, "game exited, unmounting");

  if (unmount_target(t, "game exited") == 0) {
    t->pid = 0;
    t->sandbox[0] = '\0';
    t->next_pid_scan = 0;
  }
}

/* SceSysCore reports child creation and exec separately. NOTE_TRACK adds a
   process filter for each child, letting us pair NOTE_CHILD with NOTE_EXEC
   before inspecting the child's title ID. */
static void watch_syscore_events(pid_t syscore_pid, int kq) {
  pid_t pending_child = -1;

  while (!g_stop) {
    struct kevent event;
    int r = kevent(kq, NULL, 0, &event, 1, NULL);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      log_line("kevent wait for SceSysCore pid %d failed: %s",
               (int)syscore_pid, strerror(errno));
      break;
    }
    if (r == 0)
      continue;

    if (event.fflags & NOTE_CHILD)
      pending_child = (pid_t)event.ident;

    if ((event.fflags & NOTE_EXEC) && pending_child > 0 &&
        (pid_t)event.ident == pending_child) {
      pid_t game_pid = pending_child;
      pending_child = -1;

      char title_id[10];
      if (get_process_title_id(game_pid, title_id) != 0)
        continue;

      log_line("game process exec: %s pid %d", title_id, (int)game_pid);
      handle_game_exec(game_pid, title_id);
    }

    if (kill(syscore_pid, 0) != 0 && errno == ESRCH) {
      log_line("SceSysCore pid %d exited", (int)syscore_pid);
      break;
    }
  }
}


static void shutdown_all(const char *reason) {
  for (int i = 0; i < g_target_count; ++i) {
    target_t *t = &g_targets[i];
    if (t->mounted && t->sandbox[0] && dir_exists(t->sandbox)) {
      if (t->pid <= 0 || kill(t->pid, 0) == 0 || errno == EPERM) {
        log_line("%s: keeping overlay mounted while its sandbox is active",
                 t->title_id);
        continue;
      }
    }
    unmount_target(t, reason);
  }
}

int main(void) {
  signal(SIGINT, handle_signal);
  signal(SIGTERM, handle_signal);
  signal(SIGHUP, handle_signal);

  mkdir(LOG_DIR, 0777);
  load_config();
  discover_targets();
  pid_t syscore = find_syscore_pid();
  if (syscore <= 0) {
    log_line("SceSysCore.elf not found");
    notifyf("App Overlay: SceSysCore.elf not found");
    return 1;
  }

  log_line("started (v6 + fakelib), watching SceSysCore pid %d",
           (int)syscore);
  notifyf("App Overlay loaded (%d root(s)). Start the game now.",
          g_target_count);

  int kq = register_syscore_watcher(syscore);
  if (kq < 0) {
    shutdown_all("SceSysCore watcher setup failed");
    return 1;
  }

  watch_syscore_events(syscore, kq);
  close(kq);
  shutdown_all("daemon stop");
  log_line("ovrlmnt stopped");
  return 0;
}
