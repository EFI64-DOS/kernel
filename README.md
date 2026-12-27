# EFI64-DOS Native kernel

The x86-64 kernel provides the [shell](src/kmain.c), [EDOS loader](src/edos.c), [PE compatibility loader](src/exec.c), storage, keyboard and console. The serial driver and boot handoff definitions live in the [shared repository](https://github.com/EFI64-DOS/shared).

The kernel mounts FAT and [EFS](https://github.com/EFI64-DOS/efs) volumes on DOS drive letters. It probes raw disks, MBR partitions and GPT entries. EFS uses 4096-byte blocks and the existing 512-byte disk callbacks. Rebuild `bootdisk` or `bootiso` after changing `KERNEL.EXE`. See the [shell examples](https://github.com/EFI64-DOS/system#boot-volumes-and-file-commands).

The boot EFS is mounted first as `C:`. The built-in [installer](https://github.com/EFI64-DOS/installer) uses the PDCursesMod port and kernel disk drivers. Select the install menu option or run `install`. See the [partitioning and installation guide](https://github.com/EFI64-DOS/system#install-efi64-dos) before changing a disk.

## Ethernet and time

The [net repository](https://github.com/EFI64-DOS/net) supplies the PCI HAL
and polled Ethernet drivers. Run `net` to open the adapters and `net off` to
release them. See [network time](https://github.com/EFI64-DOS/system#network-time)
for shell configuration.

The sibling [lwIP port](https://github.com/EFI64-DOS/lwip) handles DHCP, DNS
and IPv4. Run `ntp pool.ntp.org` to acquire a lease, resolve the hostname
and synchronize. Kernel callers can use [NtpQueryHost](include/ntp.h) for a
UTC sample or `NtpQuery` for explicit IPv4 settings. Both return zero on
success or a negative errno and leave the clock unchanged. Serialize access
to the stack and poll it from one cooperative context. The shell applies a successful sample with `ClockSetRealtime`.
`ClockHasTimeSample()` records whether a sample has been applied since boot.
It makes no guarantee about the age or authenticity of the sample.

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
