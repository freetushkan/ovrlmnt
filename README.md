# ovrlmnt

A PS5 payload for mounting per-title application overlays.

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

The build produces `build/ovrlmnt.elf`. The `kernel_sys` library is linked for the
mount and process-inspection interfaces used by the payload.

## GitHub Actions

The workflow in `.github/workflows/build.yml` builds the ELF on pushes, pull
requests and manual runs. It downloads the pinned PS5 Payload SDK release and
uploads the resulting `ovrlmnt.elf` as the `ovrlmnt-ps5` workflow artifact.
