# EFI64-DOS Native kernel

The x86-64 kernel provides the [shell](src/kmain.c), [PE loader](src/exec.c), storage, keyboard and console. The serial driver and boot handoff definitions live in the [shared repository](https://github.com/EFI64-DOS/shared).

## Workspace build

This repository is part of the [EFI64-DOS organization](https://github.com/EFI64-DOS). Follow the [workspace clone instructions](https://github.com/EFI64-DOS/system#clone-the-workspace) and [build prerequisites](https://github.com/EFI64-DOS/system#build). Keep `kernel/` alongside `system/` and run the following commands from their parent directory.

```sh
cmake -S system -B cmake-build-debug -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/system/x86_64-efi-toolchain.cmake"
cmake --build cmake-build-debug --target KERNEL.EXE -j4
```

## License

Original EFI64-DOS contributions use [GPL-2.0-only](LICENSE).

[SIL Open Font License 1.1](licenses/OFL-Terminus.txt)

The separately licensed data in `include/console_glyphs.h` is an ASCII bitmap subset derived from Terminus Font. The data credits Dimitar Toshkov Zhekov (2020). The bundled OFL notice includes earlier copyright and reserved name notices. The original font name identifies its source.
