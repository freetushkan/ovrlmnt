# Reverse-engineering notes: mgvd.elf

## Input identity

This report is based on the uploaded mgvd.elf file.

- SHA-256: 93bbc76af1c9d720ca636f488d7c83b70a24177bd8690deada083afbd4d86a07
- File size: 821,672 bytes
- ELF: 64-bit, little-endian, position-independent executable (ET_DYN)
- Machine: AMD x86-64; entry point 0x3ee4c
- Stripped: no ordinary .symtab; dynamic symbols and .eh_frame remain
- Dynamic dependencies: libkernel_sys.sprx, libSceSystemService.sprx,
  libSceSysCore.sprx, libSceLibcInternal.sprx, libSceNet.sprx

The PS5 SPRX dependencies, PS5-specific imports, sandbox paths, and mount
interfaces jointly support identifying this as the PS5 sample. The ELF
architecture field alone would not prove the target.

## Core app0 overlay

The reference uses three working layers plus the visible app0 mount:

    <game sandbox>/app0       original game PFS
    <game sandbox>/_ovl_orig  nullfs view of original app0
    <game sandbox>/_ovl_mod   nullfs view of localization root
    <game sandbox>/_ovl_tree  generated relative-symlink tree
    <game sandbox>/app0       nullfs mount of _ovl_tree

The recursive tree builder walks the original tree and localization tree.
For each original file, it links to _ovl_mod when a same-path localized
replacement exists, otherwise to _ovl_orig. Shared directories recurse;
localization-only files/directories are also added. A top-level fakelib/
directory is treated as separate library input, not as app0 content.

Links are relative: one ../ per directory depth plus one, then _ovl_mod or
_ovl_orig. This lets the target resolve from inside the sandbox; an absolute
path back to /data is not equivalent.

The sample adjusts replacement permissions for readability and copies
atime/mtime from the packaged file. It counts directories, original links,
mod links and errors. It covers app0 only when there is at least one mod link
and the tree has no errors. Mount order is original app0 -> _ovl_orig,
localization root -> _ovl_mod, build tree, then tree -> app0. Cleanup checks
mount source/type and removes only layers owned by this payload.

## The fakelib decision (key finding)

The sample discovers the runtime-created path
<title sandbox>/<runtime child>/common/lib; it does not assume a fixed
inner directory name. It retries discovery for a bounded period (the binary
contains a 15-second wait path).

It then checks the filesystem at that path with statfs(). When it sees a
nullfs view, it follows the mapping using f_mntfromname plus the suffix
below f_mntonname. It can therefore reach the backing directory of another
payload's layer rather than writing to the wrong visible path.

The two branches are:

1. Existing nullfs layer: do not stack another unionfs. Resolve the backing
   directory, scan the top-level fakelib/ folder for .sprx and .prx, and place
   those libraries in the existing layer. Existing conflicting files are
   preserved as <name>.mgv-orig; on game exit they are restored. Files
   introduced only by this payload are removed. The binary also has
   recovery/safety paths for backups left by an earlier launch and for the
   case where both the target and backup already exist.
2. No existing nullfs layer: mount a single unionfs from the title's fakelib/
   directory onto the discovered common/lib. Track its source and mountpoint
   so only this payload's layer is unmounted.

The reference contains explicit diagnostics for “adding our fakelib files to
the existing library layer (no second unionfs)” and for successful merge.
This is why simply adding an unconditional unionfs call back to the earlier
simplified code would not reproduce the reference behavior.

## Lifecycle

The large worker function continuously discovers per-title overlay folders,
finds the matching sandbox, waits for app0 readiness, applies fakelib before
the app0 overlay, then watches the game process and sandbox lifetime. Target
roots found in the binary include /data/app_overlay,
/mnt/usb0..3/app_overlay, and /mnt/ext0..1/app_overlay. Title-ID prefixes
include PPSA and CUSA; the worker uses a small fixed target table with an
eight-entry limit. It watches SceSysCore.elf and eboot.bin, writes timestamped
diagnostics, and tears down its own mounts and fakelib changes when the game
exits.

## Function map

The sample is stripped; names below are analyst-assigned roles inferred from
control flow, strings, imports and .eh_frame function boundaries. Addresses
are ELF virtual addresses.

| Address range | Recovered role |
|---|---|
| 0x1d030–0x1f076 | Main worker: discovery, sandbox/process lifecycle, fakelib branch, overlay application and cleanup |
| 0x1f080–0x1f1fc | Timestamped file/console logger |
| 0x1f200–0x1f2d8 | PS5 notification helper |
| 0x1f2e0–0x1f3b2 | Status/notification wrapper |
| 0x1f3c0–0x1f4b8 | Find inner sandbox common/lib directory |
| 0x1f4c0–0x1f577 | statfs nullfs check and backing-path resolution |
| 0x1f580–0x1f785 | Directory inspection/diagnostics around library-layer handling |
| 0x1f790–0x1f938 | nmount() helper |
| 0x1f940–0x1fa6a | Recursive tree removal |
| 0x1fa70–0x2022e | Original/mod tree walker and relative symlink builder |
| 0x20230–0x2035d | Chunked file copy |
| 0x20360–0x20638 | Digest helper; surrounding strings identify SHA-256 fakelib diagnostics |
| 0x20700–0x2076f | Unmount retries and forced-unmount fallback |
| 0x20770–0x20881 | Variadic logging helper |
| 0x20890–0x20dfb | Fakelib file placement, backup/link/copy and restore bookkeeping |
| 0x20e00–0x20f17 | Relative symlink construction and error accounting |

## Deliberately excluded parts

The binary also contains a product/web layer: HTTP/TLS server and request
parsing, localhost API routes, browser launch, HTML/CSS/fonts, device/account
linking, catalog/server URLs, downloading, staging, installation and update
flows. Those are not needed for localized file replacement and are excluded
from ovrlmnt.

The reference also has MGV-specific AMPR diagnostics/integration and UI
notifications. The current port targets the filesystem overlay, fakelib
mount/merge lifecycle, game/sandbox watcher and local diagnostics; it does not
claim to reproduce every unrelated MGV product feature.

## Limits

This is a source-level reconstruction of the relevant stripped functions, not
a byte-for-byte clone of the original program. The current GitHub Actions
workflow validates compilation/package output only. The new ELF still needs
runtime testing on the target PS5.
