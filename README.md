# ovrlmnt

A PS5 payload that applies per-title filesystem overlays and optional library overlays while a game is starting. It watches game-process events, prepares the mount layers for the matching title, and removes those layers when the game exits.

## How it works

The payload watches `SceSysCore.elf` for child-process and exec events. It reads the title ID from the game process and looks for a matching title directory in one of these roots:

- `/data/app_overlay`
- `/mnt/usb0/app_overlay` through `/mnt/usb3/app_overlay`
- `/mnt/ext0/app_overlay` and `/mnt/ext1/app_overlay`

Only `PPSA` and `CUSA` title IDs are currently accepted.

When a matching game starts, the payload waits for its sandbox and builds an `app0` overlay:

1. The original game `app0` is exposed through a private `nullfs` mount.
2. The per-title overlay directory is exposed through a second `nullfs` mount.
3. A tree of relative symbolic links is created. Files present in the per-title directory resolve to the overlay; all other files resolve to the original game image.
4. The generated tree is mounted over the game's `app0`.

Relative links are used because they resolve from inside the game sandbox. Replacement files inherit the original file timestamps and receive readable permissions. A failed or incomplete tree is not mounted over `app0`.

### Optional library overlay

Place optional `.sprx` and `.prx` files in the title's `fakelib/` directory.

The payload locates the runtime-created `*/common/lib` directory. When it is already covered by a reusable `unionfs` layer, the payload places the selected libraries into that layer and saves any replaced file as a `.mgv-orig` backup. Those files are restored when the game exits. When there is no reusable layer, the payload mounts one `unionfs` layer of its own.

A read-only backing directory is not treated as writable: the payload tries the visible mount path when appropriate and otherwise leaves the library unchanged rather than stacking an unrelated layer.

### Exit handling

The payload registers a process-exit event and waits for the game to terminate. It then removes the `app0` overlay, removes its other mount layers, restores replaced library files, and clears its per-title state. The exit path uses a short plain/forced unmount sequence to avoid delaying the system's sandbox teardown.

## Directory layout

For a title such as `PPSA12345`, create:

```text
/data/app_overlay/
└── PPSA12345/
    ├── eboot.bin              # optional replacement
    ├── sce_sys/               # optional replacement files
    ├── other game paths...    # mirror the app0 directory structure
    └── fakelib/
        ├── example.sprx       # optional
        └── another.prx        # optional
```

The title directory may live under any supported root listed above. The overlay tree mirrors paths inside the game's `app0`. Keep `fakelib/` at the title root; it is handled separately and is not exposed as an `app0` directory.

## Configuration

The optional configuration file is:

```text
/data/ovrlmnt/ovrlmnt.conf
```

A sample is provided in [`ovrlmnt.conf.example`](ovrlmnt.conf.example). Copy it to the path above and edit it before starting the payload.

```ini
# Enable or disable title exclusions.
auto_block = true

# Comma-, semicolon-, or space-separated title IDs to skip.
blocked_titles = PPSA12345, CUSA67890
```

Supported settings:

| Setting | Default | Description |
|---|---:|---|
| `auto_block` | `true` | Enables the title blocklist. |
| `blocked_titles` | empty | Title IDs for which the payload must skip overlay application. Both `PPSAxxxxx` and `CUSAxxxxx` are accepted. |

You can also repeat the singular key:

```ini
blocked_title = PPSA12345
blocked_title = CUSA67890
```

**Automatic blocking only skips this payload's overlay for the listed title IDs. It does not prevent the game from launching or change the console's process state.** Set `auto_block = false` to ignore the list. The configuration is read once at payload startup; restart the payload after editing it.

If the configuration file is absent, the payload uses defaults: automatic blocking enabled, with an empty list.

## Logs and status

- Main log: `/data/ovrlmnt/ovrlmnt.log`
- Shared app-overlay log: `/data/app_overlay/appoverlay.log`
- Per-title status and diagnostic files: `/data/app_overlay/running_<TITLE_ID>.txt` and `/data/app_overlay/diag_<TITLE_ID>.txt`

The logs include process detection, selected title directories, mount results, overlay-tree counts, library-layer decisions, and teardown errors.

## Build

The project uses the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk).

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk

"$PS5_PAYLOAD_SDK/bin/prospero-cmake" \
  -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release

cmake --build build --parallel
```

The build produces `build/ovrlmnt.elf`. The `kernel_sys` library provides the PS5 mount and process-inspection interfaces used by the payload.

## GitHub Actions

The workflow in `.github/workflows/build.yml` builds the ELF on pushes, pull requests, and manual runs. It uploads `ovrlmnt.elf` as the `ovrlmnt-ps5` artifact.

A successful CI run verifies compilation and ELF packaging. It does not replace runtime validation on a PS5.
