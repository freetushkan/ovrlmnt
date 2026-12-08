# ovrlmnt

A PS5 localization-overlay payload based on the filesystem and mount mechanics
reverse-engineered from the supplied `mgvd.elf`. It keeps the file-overlay
and fakelib behaviors while omitting the HTTP server, browser UI, updater,
installer, account/linking flows, and unrelated MGV features.

## Runtime behavior

The watcher scans:

- `/data/app_overlay`
- `/mnt/usb0/app_overlay` through `/mnt/usb3/app_overlay`
- `/mnt/ext0/app_overlay` and `/mnt/ext1/app_overlay`

Each per-title folder is named with the title ID (for example `PPSA12345`).
Files inside it mirror the game's `app0` tree. Optional PS5 libraries go in
its `fakelib/` subdirectory and must have `.sprx` or `.prx` extensions.

When the matching game sandbox is ready, the payload:

1. Finds the title sandbox and its inner `*/common/lib` directory.
2. Handles `fakelib/` first:
   - It checks the visible path with `statfs()`. When it is a `nullfs` view
     (including a view inherited from a parent mount), it resolves the backing
     directory using `f_mntfromname` and the suffix below `f_mntonname`. It
     does **not** create a second `unionfs`; it copies selected `.sprx` and
     `.prx` files into the existing layer and preserves colliding files as
     `.mgv-orig` backups for restoration when the game exits.
   - If no `nullfs` view is found, it mounts one `unionfs` from the title's
     `fakelib/` directory onto the discovered `common/lib`.
   - If the inner library path does not appear, fakelib is skipped rather than
     mounting to a guessed path.
3. Mounts the original `app0` at `_ovl_orig` and the localization folder at
   `_ovl_mod`, both using `nullfs`.
4. Builds `_ovl_tree`: localized paths point to `_ovl_mod`; all other paths
   point to `_ovl_orig`. Relative symlinks keep the targets resolvable inside
   the game sandbox.
5. Mounts `_ovl_tree` over `app0`, then watches the game process/sandbox.
6. On game exit, removes its own `app0` layers, restores any files backed up
   in an existing library layer, or unmounts its own `unionfs`.

Replacement files inherit the packaged file's timestamps and are made
readable. A top-level `fakelib/` directory is treated as library input, not as
an `app0` directory.

## Diagnostics

Logs are written to `/data/ovrlmnt/ovrlmnt.log` and stderr. The payload logs
which fakelib path was selected, whether it reused an existing layer or
mounted its own, the symlink-tree counts, and mount/teardown failures.

## Reverse-engineering notes

The reverse-engineering report for the supplied `mgvd.elf` records the ELF
metadata, the relevant function ranges, and the recovered mount/fakelib
decision flow. It is included at
[`docs/mgvd-elf-reverse-report.md`](docs/mgvd-elf-reverse-report.md).

## Build

The project is built with the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk).
Set `PS5_PAYLOAD_SDK` to the SDK installation directory and use its CMake wrapper:

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk

"$PS5_PAYLOAD_SDK/bin/prospero-cmake" \
  -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release

cmake --build build --parallel
```

The build produces `build/ovrlmnt.elf`. The `kernel_sys` library is linked for
PS5 mount and process-inspection interfaces.

## GitHub Actions

The workflow in `.github/workflows/build.yml` builds the ELF on pushes, pull
requests and manual runs. It uploads the resulting `ovrlmnt.elf` as the
`ovrlmnt-ps5` workflow artifact.

**CI success confirms compilation only.** Runtime behavior still needs to be
tested on the PS5.
