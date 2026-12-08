# ovrlmnt

A minimal PS5 payload that watches per-title localization folders and mounts
file overlays when the matching application sandbox appears.

## Runtime behavior

The watcher scans these roots continuously:

- `/data/app_overlay`
- `/mnt/usb0/app_overlay` through `/mnt/usb3/app_overlay`
- `/mnt/ext0/app_overlay` and `/mnt/ext1/app_overlay`

Each target folder must be named with a supported title ID, for example
`PPSA12345`. Its files mirror the game's `app0` directory structure.

When a matching sandbox is ready, ovrlmnt keeps the original `app0` mounted,
mounts the localization directory separately, builds a merged path tree, and
mounts that tree over `app0`. Files present in the localization folder replace
the corresponding game files; all other paths continue to resolve to the
original game content.

This diagnostic build deliberately does not mount `unionfs` or modify
`common/lib`. It isolates the `app0` localization overlay so the game-launch
freeze can be investigated independently of library injection.

The payload watches the game process and sandbox lifetime, then removes only
the mount layers it created. Diagnostic output is written to
`/data/ovrlmnt/ovrlmnt.log` and sent to stderr.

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
the PS5 mount and process-inspection interfaces used by the payload.

## GitHub Actions

The workflow in `.github/workflows/build.yml` builds the ELF on pushes, pull
requests and manual runs. It uploads the resulting `ovrlmnt.elf` as the
`ovrlmnt-ps5` workflow artifact.
