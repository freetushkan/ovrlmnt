/*
 * ovrlmnt — app overlay.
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
 * fakelib/ is not part of the app0 tree. If <overlay>/fakelib exists it is
 * unionfs'd onto <sandbox>/<child>/common/lib (libSceAmpr.sprx and friends).
 * A second unionfs is never stacked: if one is already there, the libraries
 * are linked into that upper layer instead. AMPR reads the package by block
 * map and ignores a pure app0 overlay; without this step asset mods do nothing.
 *
 * A mod file that replaces a packaged file gets the original's atime/mtime
 * (utimes) and is forced to at least 0444 (dirs 0555). The tree is mounted
 * only when there is at least one mod link and zero errors.
 *
 * Teardown order, the moment the game pid exits: app0, our fakelib union,
 * _ovl_mod, _ovl_orig. Anything left on app0 pins the game PFS and
 * SceShellCore abort()s.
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
#define MAX_FAKELIB_FILES 64
#define MAX_LIB_NAME 128

typedef struct {
  char name[MAX_LIB_NAME];
  int had_original;
  dev_t installed_dev;
  ino_t installed_ino;
  dev_t original_dev;
  ino_t original_ino;
} fakelib_record_t;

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
#define MAX_TARGETS 32
#endif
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
#ifndef COMMON_LIB_WAIT_MS
#define COMMON_LIB_WAIT_MS 2000
#endif

#define ORIG_NAME "_ovl_orig"
#define MOD_NAME "_ovl_mod"
#define TREE_NAME "_ovl_tree"

#define IOV_COUNT(a) (sizeof(a) / sizeof((a)[0]))

#ifndef MNT_FORCE
#define MNT_FORCE 0x0000000000080000ULL
#endif

static volatile sig_atomic_t g_stop = 0;

static const char *const g_roots[] = {
    "/data/app_overlay",    "/mnt/usb0/app_overlay", "/mnt/usb1/app_overlay",
    "/mnt/usb2/app_overlay", "/mnt/usb3/app_overlay", "/mnt/ext0/app_overlay",
    "/mnt/ext1/app_overlay", NULL,
};

static void handle_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static void log_line(const char *fmt, ...) {
  char message[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(message, sizeof(message), fmt, ap);
  va_end(ap);

  fprintf(stderr, "%s\n", message);

  mkdir(LOG_DIR, 0777);
  FILE *fp = fopen(LOG_FILE, "a");
  if (!fp)
    return;
  time_t now = time(NULL);
  struct tm tm_local;
  localtime_r(&now, &tm_local);
  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_local);
  fprintf(fp, "[%s] %s\n", stamp, message);
  fclose(fp);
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
  return (len > 5 && !strcmp(name + len - 5, ".sprx")) ||
         (len > 4 && !strcmp(name + len - 4, ".prx"));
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

/* Walk _ovl_orig (game) and the overlay dir (mods). A name present only in
   the game links at _ovl_orig; anything the mod has links at _ovl_mod.
   fakelib is never part of app0 — it is unionfs'd onto common/lib. */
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
  if (!is_mounted(path, NULL))
    return 0;
  for (int attempt = 0; attempt < UNMOUNT_ATTEMPTS; ++attempt) {
    if (unmount(path, 0) == 0) {
      log_line("%s: unmounted %s", title_id, path);
      return 0;
    }
    if (errno == EINVAL || errno == ENOENT)
      return 0;
    if (unmount(path, MNT_FORCE) == 0) {
      log_line("%s: force-unmounted %s", title_id, path);
      return 0;
    }
    log_line("%s: unmount %s failed: %s (attempt %d)", title_id, path,
             strerror(errno), attempt + 1);
    usleep(UNMOUNT_RETRY_MS * 1000);
  }
  return -1;
}

/* Locate the game's system-library directory under its sandbox. */
static int find_common_lib(const char *sandbox, char *out, size_t out_len) {
  DIR *dir = opendir(sandbox);
  if (!dir)
    return -1;
  struct dirent *entry;
  int found = -1;
  while ((entry = readdir(dir)) != NULL) {
    if (entry->d_name[0] == '.')
      continue;
    if (!strncmp(entry->d_name, "_ovl_", 5))
      continue;
    char candidate[MAX_PATH_LEN];
    snprintf(candidate, sizeof(candidate), "%s/%s/common/lib", sandbox,
             entry->d_name);
    if (!dir_exists(candidate))
      continue;
    snprintf(out, out_len, "%s", candidate);
    found = 0;
    break;
  }
  closedir(dir);
  return found;
}

static int find_common_lib_wait(const char *sandbox, char *out, size_t out_len) {
  int waited = 0;
  while (waited <= COMMON_LIB_WAIT_MS) {
    if (find_common_lib(sandbox, out, out_len) == 0)
      return 0;
    usleep(50 * 1000);
    waited += 50;
  }
  log_line("fakelib: no <sandbox>/*/common/lib after %d ms", waited);
  return -1;
}

/* Upper directory of a unionfs sitting on `on`. f_mntfromname is often
   "<above>:/actual/upper". Returns 0 and fills `upper`. */
static int existing_union_upper(const char *on, char *upper, size_t upper_len) {
  struct statfs layer;
  if (!find_layer(on, &layer))
    return 0;
  if (strcmp(layer.f_fstypename, "unionfs") != 0)
    return 0;
  const char *from = layer.f_mntfromname;
  if (from[0] == '<') {
    const char *colon = strchr(from, ':');
    if (colon && colon[1])
      from = colon + 1;
  }
  snprintf(upper, upper_len, "%s", from);
  return 1;
}

static int copy_file(const char *src, const char *dst) {
  int in = open(src, O_RDONLY);
  if (in < 0)
    return -1;
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0) {
    close(in);
    return -1;
  }
  char buf[65536];
  ssize_t n;
  int rc = 0;
  while ((n = read(in, buf, sizeof(buf))) > 0) {
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(out, buf + off, (size_t)(n - off));
      if (w < 0) {
        rc = -1;
        break;
      }
      off += w;
    }
    if (rc != 0)
      break;
  }
  if (n < 0)
    rc = -1;
  close(in);
  close(out);
  return rc;
}

/* Place a library into the active upper layer. Existing files are backed up
   and restored when the game exits. */
/*
 * Return 0 when a new replacement was installed, 1 when the exact same
 * source is already present, or -1 on failure. The record identifies the
 * installed inode and any original file moved aside for restoration.
 */
/*
 * Return 0 when a replacement is installed by this payload, 1 when the
 * requested file is already present without a pending backup, or -1 on
 * failure. Preserve and recover backups left by an interrupted prior run.
 */
static int place_lib(const char *layer, const char *src, const char *name,
                     fakelib_record_t *record) {
  char dst[MAX_PATH_LEN], bak[JOINED_PATH_LEN];
  struct stat source_st, dest_st, backup_st;
  snprintf(dst, sizeof(dst), "%s/%s", layer, name);
  snprintf(bak, sizeof(bak), "%s.ovrlmnt-orig", dst);

  if (lstat(src, &source_st) != 0) {
    log_line("fakelib: source %s is unavailable: %s", src, strerror(errno));
    return -1;
  }

  int dst_exists = lstat(dst, &dest_st) == 0;
  int dst_errno = dst_exists ? 0 : errno;
  int backup_exists = lstat(bak, &backup_st) == 0;
  int backup_errno = backup_exists ? 0 : errno;

  if (!backup_exists && backup_errno != ENOENT) {
    log_line("fakelib: inspect %s failed: %s", bak, strerror(backup_errno));
    return -1;
  }

  if (backup_exists) {
    if (dst_exists && source_st.st_dev == dest_st.st_dev &&
        source_st.st_ino == dest_st.st_ino) {
      memset(record, 0, sizeof(*record));
      strlcpy(record->name, name, sizeof(record->name));
      record->had_original = 1;
      record->original_dev = backup_st.st_dev;
      record->original_ino = backup_st.st_ino;
      record->installed_dev = dest_st.st_dev;
      record->installed_ino = dest_st.st_ino;
      log_line("fakelib: recovered pending backup for %s", dst);
      return 0;
    }
    if (dst_exists) {
      log_line("fakelib: stale backup %s conflicts with current %s; refusing "
               "to replace it",
               bak, dst);
      return -1;
    }
    if (dst_errno != ENOENT) {
      log_line("fakelib: inspect %s failed: %s", dst, strerror(dst_errno));
      return -1;
    }
    if (rename(bak, dst) != 0) {
      log_line("fakelib: recover %s failed: %s", dst, strerror(errno));
      return -1;
    }
    if (lstat(dst, &dest_st) != 0) {
      log_line("fakelib: inspect recovered %s failed: %s", dst,
               strerror(errno));
      return -1;
    }
    dst_exists = 1;
    log_line("fakelib: recovered original file %s from a previous run", dst);
  }

  if (dst_exists && source_st.st_dev == dest_st.st_dev &&
      source_st.st_ino == dest_st.st_ino) {
    log_line("%s is already linked to this overlay", dst);
    return 1;
  }

  memset(record, 0, sizeof(*record));
  strlcpy(record->name, name, sizeof(record->name));
  int backed_up = 0;
  if (dst_exists) {
    record->had_original = 1;
    record->original_dev = dest_st.st_dev;
    record->original_ino = dest_st.st_ino;
    if (rename(dst, bak) != 0) {
      log_line("fakelib: set aside %s failed: %s", dst, strerror(errno));
      return -1;
    }
    backed_up = 1;
  }

  if (link(src, dst) != 0 && copy_file(src, dst) != 0) {
    int saved_errno = errno;
    unlink(dst);
    if (backed_up && rename(bak, dst) != 0)
      log_line("fakelib: rollback of %s failed: %s", dst, strerror(errno));
    errno = saved_errno;
    log_line("fakelib: %s not placed: %s", name, strerror(errno));
    return -1;
  }

  if (lstat(dst, &dest_st) != 0) {
    log_line("fakelib: cannot identify installed %s: %s", dst, strerror(errno));
    unlink(dst);
    if (backed_up)
      rename(bak, dst);
    return -1;
  }
  record->installed_dev = dest_st.st_dev;
  record->installed_ino = dest_st.st_ino;
  return 0;
}

static int merge_fakelib(const char *title, const char *fakelib,
                         const char *layer,
                         fakelib_record_t installed[MAX_FAKELIB_FILES],
                         int *installed_count) {
  DIR *dir = opendir(fakelib);
  if (!dir)
    return -1;
  int n = 0;
  struct dirent *entry;
  log_line("%s: adding our fakelib files to the existing library layer (no "
           "second unionfs)",
           title);
  while ((entry = readdir(dir)) != NULL) {
    if (is_dot(entry->d_name))
      continue;
    if (!is_library_file(entry->d_name)) {
      log_line("%s/%s is not a library (.sprx/.prx), skipped", fakelib,
               entry->d_name);
      continue;
    }
    if (*installed_count >= MAX_FAKELIB_FILES ||
        strlen(entry->d_name) >= MAX_LIB_NAME) {
      log_line("fakelib: installation list full or name too long; skipped %s",
               entry->d_name);
      continue;
    }
    char src[MAX_PATH_LEN];
    snprintf(src, sizeof(src), "%s/%s", fakelib, entry->d_name);
    int rc = place_lib(layer, src, entry->d_name,
                       &installed[*installed_count]);
    if (rc >= 0) {
      if (rc == 0)
        ++*installed_count;
      ++n;
    }
  }
  closedir(dir);
  log_line("%s: fakelib merged into the existing layer %s: %d file(s)", title,
           layer, n);
  return n > 0 ? 0 : -1;
}

static int mount_fakelib(
    const char *title, const char *overlay, const char *sandbox,
    char *common_out, size_t common_len, int *merged,
    fakelib_record_t installed[MAX_FAKELIB_FILES], int *installed_count) {
  char fakelib[MAX_PATH_LEN];
  snprintf(fakelib, sizeof(fakelib), "%s/fakelib", overlay);
  *merged = 0;
  if (!dir_exists(fakelib)) {
    log_line("%s: no fakelib, game libs stay as they are", title);
    return 0;
  }
  if (find_common_lib_wait(sandbox, common_out, common_len) != 0)
    return -1;

  char upper[MAX_PATH_LEN];
  if (existing_union_upper(common_out, upper, sizeof(upper))) {
    log_line("%s: fakelib: existing layer %s on the system libs, no unionfs "
             "of ours",
             title, upper);
    *merged = 1;
    return merge_fakelib(title, fakelib, upper, installed, installed_count);
  }

  log_line("%s: mounting fakelib (unionfs over the system libs)", title);
  /* chmod the libraries the same way the original does before the mount */
  DIR *dir = opendir(fakelib);
  if (dir) {
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
      if (is_dot(entry->d_name) || !is_library_file(entry->d_name))
        continue;
      char src[MAX_PATH_LEN];
      snprintf(src, sizeof(src), "%s/%s", fakelib, entry->d_name);
      struct stat st;
      if (lstat(src, &st) == 0)
        ensure_mode(src, &st);
    }
    closedir(dir);
  }
  return mount_logged("unionfs", title, fakelib, common_out);
}

typedef struct {
  char title_id[32];
  char overlay[MAX_PATH_LEN];
  int root_index;
  int mounted;
  int fakelib_union;
  int fakelib_merged;
  int fakelib_file_count;
  fakelib_record_t fakelib_files[MAX_FAKELIB_FILES];
  int watch_started;
  char fakelib_layer[MAX_PATH_LEN];
  pid_t pid;
  char sandbox[MAX_PATH_LEN];
  char common_lib[MAX_PATH_LEN];
  time_t next_try;
  time_t next_pid_scan;
} target_t;

static target_t g_targets[MAX_TARGETS];
static int g_target_count = 0;
static time_t g_next_discovery = 0;

static int looks_like_title(const char *name) {
  if (!name || strlen(name) != 9)
    return 0;
  if (strncmp(name, "PPSA", 4) != 0 && strncmp(name, "CUSA", 4) != 0 &&
      strncmp(name, "PCAS", 4) != 0 && strncmp(name, "PESA", 4) != 0)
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
      found = kp->ki_pid;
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

static pid_t find_game_pid(void) { return find_pid_by_comm("eboot.bin", 0); }

static pid_t find_syscore_pid(void) {
  return find_pid_by_comm("SceSysCore.elf", 1);
}

/* 0 = exited, 1 = still running (timeout), -1 = kqueue unavailable */
static int watch_pid(pid_t pid, int timeout_ms) {
  int kq = kqueue();
  if (kq < 0)
    return -1;
  struct kevent ev;
  EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
  if (kevent(kq, &ev, 1, NULL, 0, NULL) < 0) {
    close(kq);
    return -1;
  }
  struct kevent out;
  struct timespec ts;
  ts.tv_sec = timeout_ms / 1000;
  ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
  int r = kevent(kq, NULL, 0, &out, 1, &ts);
  close(kq);
  if (r < 0)
    return -1;
  return r == 0 ? 1 : 0;
}

static void paths_for(const target_t *t, char *app0, char *orig, char *mod,
                      char *tree) {
  snprintf(app0, MAX_PATH_LEN, "%s/app0", t->sandbox);
  snprintf(orig, MAX_PATH_LEN, "%s/%s", t->sandbox, ORIG_NAME);
  snprintf(mod, MAX_PATH_LEN, "%s/%s", t->sandbox, MOD_NAME);
  snprintf(tree, MAX_PATH_LEN, "%s/%s", t->sandbox, TREE_NAME);
}

static int restore_merged_libs(target_t *t);

static int unmount_target(target_t *t, const char *reason) {
  if (!t->mounted && !t->sandbox[0])
    return 0;

  char app0[MAX_PATH_LEN], orig[MAX_PATH_LEN], mod[MAX_PATH_LEN],
      tree[MAX_PATH_LEN];
  paths_for(t, app0, orig, mod, tree);

  int failed = 0;
  if (restore_merged_libs(t) != 0)
    failed = 1;

  /* Never unmount the console's original app0 PFS. Only remove layers whose
     source is one of the mountpoints created by this payload. */
  if (layer_is_ours(app0, tree) && tear_down(t->title_id, app0) != 0)
    failed = 1;
  if (t->fakelib_union && is_mounted(t->common_lib, "unionfs") &&
      tear_down(t->title_id, t->common_lib) != 0)
    failed = 1;
  if (layer_is_ours(mod, t->overlay) && tear_down(t->title_id, mod) != 0)
    failed = 1;
  if (layer_is_ours(orig, app0) && tear_down(t->title_id, orig) != 0)
    failed = 1;

  if (layer_is_ours(app0, tree) ||
      (t->fakelib_union && is_mounted(t->common_lib, "unionfs")) ||
      layer_is_ours(mod, t->overlay) || layer_is_ours(orig, app0))
    failed = 1;

  if (!failed) {
    rm_tree(tree);
    rmdir(tree);
    rmdir(mod);
    rmdir(orig);
    t->mounted = 0;
    t->fakelib_union = 0;
    t->fakelib_merged = 0;
    t->fakelib_file_count = 0;
    t->watch_started = 0;
    log_line("%s: released (%s)", t->title_id, reason);
  } else {
    log_line("%s: layers still mounted after %s; retaining overlay paths",
             t->title_id, reason);
  }
  return failed ? -1 : 0;
}

static int restore_merged_libs(target_t *t) {
  if (!t->fakelib_merged || !t->fakelib_layer[0])
    return 0;

  int failed = 0;
  for (int i = 0; i < t->fakelib_file_count; ++i) {
    fakelib_record_t *record = &t->fakelib_files[i];
    char dst[MAX_PATH_LEN], bak[JOINED_PATH_LEN];
    struct stat current, backup;
    snprintf(dst, sizeof(dst), "%s/%s", t->fakelib_layer, record->name);
    snprintf(bak, sizeof(bak), "%s.ovrlmnt-orig", dst);

    int dst_exists = lstat(dst, &current) == 0;
    int dst_errno = dst_exists ? 0 : errno;
    int bak_exists = lstat(bak, &backup) == 0;
    int bak_errno = bak_exists ? 0 : errno;

    if (!bak_exists && bak_errno != ENOENT) {
      log_line("fakelib: inspect %s failed: %s", bak, strerror(bak_errno));
      failed = 1;
      continue;
    }

    if (record->had_original) {
      if (!bak_exists) {
        /* A previous cleanup attempt may already have restored this file. */
        if (dst_exists && current.st_dev == record->original_dev &&
            current.st_ino == record->original_ino)
          continue;
        log_line("fakelib: original backup for %s is missing; preserving "
                 "current file",
                 dst);
        failed = 1;
        continue;
      }

      if (dst_exists) {
        if (current.st_dev != record->installed_dev ||
            current.st_ino != record->installed_ino) {
          log_line("fakelib: %s changed after overlay install; refusing to "
                   "overwrite it",
                   dst);
          failed = 1;
          continue;
        }
        if (unlink(dst) != 0) {
          log_line("fakelib: remove %s failed: %s", dst, strerror(errno));
          failed = 1;
          continue;
        }
      } else if (dst_errno != ENOENT) {
        log_line("fakelib: inspect %s failed: %s", dst, strerror(dst_errno));
        failed = 1;
        continue;
      }

      if (rename(bak, dst) != 0) {
        log_line("fakelib: restore %s failed: %s", dst, strerror(errno));
        failed = 1;
      } else {
        log_line("fakelib: restored %s", dst);
      }
    } else {
      if (bak_exists) {
        log_line("fakelib: unexpected backup for %s; preserving both files",
                 dst);
        failed = 1;
        continue;
      }
      if (!dst_exists) {
        if (dst_errno != ENOENT) {
          log_line("fakelib: inspect %s failed: %s", dst, strerror(dst_errno));
          failed = 1;
        } else if (bak_errno != ENOENT) {
          log_line("fakelib: inspect %s failed: %s", bak, strerror(bak_errno));
          failed = 1;
        }
        continue;
      }
      if (current.st_dev != record->installed_dev ||
          current.st_ino != record->installed_ino) {
        log_line("fakelib: %s changed after overlay install; refusing to "
                 "remove it",
                 dst);
        failed = 1;
        continue;
      }
      if (unlink(dst) != 0) {
        log_line("fakelib: remove %s failed: %s", dst, strerror(errno));
        failed = 1;
      } else {
        log_line("fakelib: removed %s", dst);
      }
    }
  }

  if (!failed) {
    t->fakelib_file_count = 0;
    t->fakelib_merged = 0;
  }
  return failed ? -1 : 0;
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

  if (mkdir(orig, 0755) != 0 && errno != EEXIST) {
    log_line("%s: mkdir %s failed: %s", t->title_id, orig, strerror(errno));
    return -1;
  }
  if (mkdir(mod, 0755) != 0 && errno != EEXIST) {
    log_line("%s: mkdir %s failed: %s", t->title_id, mod, strerror(errno));
    return -1;
  }
  if (mkdir(tree, 0755) != 0 && errno != EEXIST) {
    log_line("%s: mkdir %s failed: %s", t->title_id, tree, strerror(errno));
    return -1;
  }
  if (is_mounted(orig, NULL) || is_mounted(mod, NULL) ||
      is_mounted(tree, NULL)) {
    log_line("%s: an overlay work directory is already mounted; refusing to "
             "reuse it",
             t->title_id);
    return -1;
  }

  /* fakelib first: the game resolves libSceAmpr while eboot is still mapping. */
  t->fakelib_merged = 0;
  t->fakelib_file_count = 0;
  t->fakelib_union = 0;
  t->fakelib_layer[0] = '\0';
  t->common_lib[0] = '\0';
  int fakelib_rc = mount_fakelib(
      t->title_id, t->overlay, sandbox, t->common_lib, sizeof(t->common_lib),
      &t->fakelib_merged, t->fakelib_files, &t->fakelib_file_count);
  if (fakelib_rc != 0)
    log_line("%s: fakelib setup failed; continuing with app0 files only",
             t->title_id);
  if (fakelib_rc == 0 && t->common_lib[0] && !t->fakelib_merged &&
      is_mounted(t->common_lib, "unionfs"))
    t->fakelib_union = 1;
  if (t->fakelib_merged)
    existing_union_upper(t->common_lib, t->fakelib_layer,
                         sizeof(t->fakelib_layer));

  log_line("%s: mounting app0 -> _ovl_orig (nullfs)", t->title_id);
  if (mount_logged("nullfs", t->title_id, app0, orig) != 0) {
    unmount_target(t, "mount rollback");
    return -1;
  }

  log_line("%s: mounting the mod files -> _ovl_mod (nullfs)", t->title_id);
  if (mount_logged("nullfs", t->title_id, t->overlay, mod) != 0) {
    unmount_target(t, "mount rollback");
    return -1;
  }

  rm_tree(tree);
  log_line("%s: building the symlink tree", t->title_id);
  tree_stats_t st;
  memset(&st, 0, sizeof(st));
  link_tree(orig, t->overlay, tree, "", 0, &st);
  log_line("%s: tree %s: %d dirs, %d game links, %d mod links, %d errors",
           t->title_id, tree, st.dirs, st.game_links, st.mod_links, st.errors);

  /* Do not cover app0 when there are no localized files. A library-only target
     can still keep its fakelib layer. Roll back an incomplete tree. */
  if (st.errors != 0) {
    log_line("%s: not covering app0 (mod links %d, errors %d)", t->title_id,
             st.mod_links, st.errors);
    unmount_target(t, "invalid overlay tree");
    return -1;
  }
  if (st.mod_links <= 0) {
    log_line("%s: no mod links, app0 left untouched", t->title_id);
    if (layer_is_ours(mod, t->overlay))
      tear_down(t->title_id, mod);
    if (layer_is_ours(orig, app0))
      tear_down(t->title_id, orig);
    rm_tree(tree);
    rmdir(tree);
    rmdir(mod);
    rmdir(orig);
    t->mounted = t->fakelib_union || t->fakelib_merged;
    return t->mounted ? 0 : -1;
  }

  log_line("%s: mounting the tree over app0 (nullfs)", t->title_id);
  if (mount_logged("nullfs", t->title_id, tree, app0) != 0) {
    unmount_target(t, "mount rollback");
    return -1;
  }

  if (st.first_mod[0]) {
    char via_game[MAX_PATH_LEN], via_mod[MAX_PATH_LEN];
    struct stat gs, ms;
    snprintf(via_game, sizeof(via_game), "%s/%s", app0, st.first_mod);
    snprintf(via_mod, sizeof(via_mod), "%s/%s", t->overlay, st.first_mod);
    if (stat(via_game, &gs) == 0 && stat(via_mod, &ms) == 0) {
      int same_file = gs.st_dev == ms.st_dev && gs.st_ino == ms.st_ino;
      log_line("%s: verify %s: %s (game size %lld, mod size %lld)",
               t->title_id, st.first_mod,
               same_file ? "OVERLAY OK" : "MISMATCH",
               (long long)gs.st_size, (long long)ms.st_size);
    }
  }

  t->mounted = 1;
  log_line("%s: overlay active on %s", t->title_id, sandbox);
  log_line("%s: applied %s -> %s", t->title_id, t->overlay, sandbox);
  return 0;
}

static void tick(void) {
  time_t now = time(NULL);
  if (now >= g_next_discovery) {
    discover_targets();
    g_next_discovery = now + 1;
  }

  for (int i = 0; i < g_target_count; ++i) {
    target_t *t = &g_targets[i];

    if (!t->mounted) {
      char sandbox[MAX_PATH_LEN] = {0};
      if (!dir_exists(t->overlay))
        continue;
      if (find_sandbox_for(t->title_id, sandbox, sizeof(sandbox)) != 0)
        continue;
      if (t->next_try && time(NULL) < t->next_try)
        continue;
      log_line("%s: sandbox found, mounting", t->title_id);
      if (mount_target(t, sandbox) != 0) {
        t->next_try = time(NULL) + RETRY_DELAY_S;
        continue;
      }
      t->next_try = 0;
      t->watch_started = 0;
      t->pid = find_game_pid();
      t->next_pid_scan = time(NULL) + 1;
      if (t->pid > 0) {
        log_line("%s: watching eboot.bin pid %d", t->title_id, t->pid);
      } else {
        log_line("%s: eboot.bin not found yet; watching sandbox lifetime",
                 t->title_id);
      }
      continue;
    }

    int gone = 0;
    if (t->pid <= 0 && time(NULL) >= t->next_pid_scan) {
      t->pid = find_game_pid();
      t->next_pid_scan = time(NULL) + 1;
      if (t->pid > 0)
        log_line("%s: eboot.bin appeared, watching pid %d", t->title_id,
                 t->pid);
    }
    if (t->pid > 0) {
      if (!t->watch_started) {
        log_line("%s: entering kqueue exit watcher for pid %d", t->title_id,
                 t->pid);
        t->watch_started = 1;
      }
      int r = watch_pid(t->pid, POLL_INTERVAL_MS);
      if (r == 0)
        gone = 1;
      else if (r < 0) {
        if (kill(t->pid, 0) != 0 && errno == ESRCH)
          gone = 1;
      }
    } else if (!dir_exists(t->sandbox)) {
      gone = 1;
    }
    if (!gone && !dir_exists(t->sandbox))
      gone = 1;

    if (gone) {
      log_line("%s: game exited, unmounting", t->title_id);
      if (unmount_target(t, "game exited") == 0) {
        t->pid = 0;
        t->sandbox[0] = '\0';
        t->next_pid_scan = 0;
      }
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

  discover_targets();
  pid_t syscore = find_syscore_pid();
  if (syscore > 0)
    log_line("ovrlmnt started, watching SceSysCore pid %d; %d target(s)",
             (int)syscore, g_target_count);
  else
    log_line("ovrlmnt started; SceSysCore not found yet; %d target(s)",
             g_target_count);

  while (!g_stop) {
    tick();
    if (syscore > 0 && kill(syscore, 0) != 0 && errno == ESRCH) {
      log_line("SceSysCore pid %d exited", (int)syscore);
      break;
    }
    usleep(POLL_INTERVAL_MS * 1000);
  }

  shutdown_all("daemon stop");
  log_line("ovrlmnt stopped");
  return 0;
}
