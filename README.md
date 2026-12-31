# EFI64-DOS Native kernel

The x86-64 kernel provides [startup and shell services](common/init/kmain.c), [EDOS loader](common/fs/edos.c), [PE compatibility loader](common/fs/exec.c), storage, keyboard and console. The sibling `drivers` repository supplies storage, serial, input and framebuffer drivers. Boot handoff definitions live in the [shared repository](https://github.com/EFI64-DOS/shared).

The kernel mounts FAT and [EFS](https://github.com/EFI64-DOS/efs) volumes on DOS drive letters. It probes raw disks, MBR partitions and GPT entries. EFS uses 4096-byte blocks and the existing 512-byte disk callbacks. Rebuild `bootdisk` or `bootiso` after changing `KERNEL.EXE`. See the [shell examples](https://github.com/EFI64-DOS/system#boot-volumes-and-file-commands).

New disk formats reserve 132 KiB for the EFS ordered metadata journal.
The kernel checks committed metadata before replay and reports the result
on the serial console and in `dmesg`. Existing unjournaled volumes stay
mountable. See the EFS README for recovery guarantees and limits.

The boot EFS is mounted first as `C:`. On GPT disks the kernel checks the GPT header and entry CRCs, falls back to the backup copy and matches the boot volume ID to an EFS partition with type GUID `31534645-64ed-4f53-9a18-693850ed82b6`. The preceding ESP supplies installer boot files. The built-in [installer](https://github.com/EFI64-DOS/installer) uses the ncurses port and kernel disk drivers. Select the install option on the source medium. On an installed EFS disk, `setup` launches `/usr/bin/SETUP.EXE` through PATH to add optional programs without partitioning. See the [partitioning and installation guide](https://github.com/EFI64-DOS/system#install-efi64-dos) before changing a disk.

## Default shell

Boot requires `/bin/sh.exe` and `/bin/RUNIT.EXE`. After boot menu commands the kernel starts runit in Ring 3 as PID 1. It adopts orphan processes. The tty1 service requests a foreground console session before launching login or Bash. Other terminals start on demand.

## Ethernet and time

The `drivers` repository supplies the PCI HAL
and polled Intel, Realtek and NVIDIA nForce Ethernet drivers. The kernel requests a DHCP lease on net0 before PID 1. Run `net` to inspect the adapters and `net off` to
release them. See [network time](https://github.com/EFI64-DOS/system#network-time)
for shell configuration.

The sibling [lwIP port](https://github.com/EFI64-DOS/lwip) handles DHCP, DNS
and IPv4. The kernel initializes UTC from the RTC and the saved manual
correction. The I/O worker starts an asynchronous SNTP query after link
and address acquisition, including reconnection and address changes.
It reads `ntp_server` from `/etc/preferences.conf` at boot and defaults to
`pool.ntp.org`. DNS and UDP timeouts leave the current clock intact.
The local UTC offset affects user-space conversions only.

Run `ntp pool.ntp.org` to use DHCP, resolve the hostname
and synchronize. Kernel callers can use [NtpQueryHost](common/include/ntp.h) for a
UTC sample or `NtpQuery` for explicit IPv4 settings. Both return zero on
success or a negative errno and leave the clock unchanged. Serialize access
to the stack and poll it from one cooperative context. The shell applies a successful sample with `ClockSetRealtime`.
`ClockHasTimeSample()` records whether a sample has been applied since boot.
It makes no guarantee about the age or authenticity of the sample.

## Source layout

| Directory | Responsibility |
| --- | --- |
| [arch/x86_64/kernel](arch/x86_64/kernel) | Boot entry, interrupts, context switching, user entry, signal frames, timer and hardware entropy |
| [arch/x86_64/mm](arch/x86_64/mm) | Page tables, address-space switching and copy-on-write |
| [arch/x86_64/lib](arch/x86_64/lib) | Machine-specific memory routines |
| [arch/x86_64/include/asm](arch/x86_64/include/asm) | CPU operations, context and page layout, timer and user ABI |
| [common/include](common/include) | Shared kernel headers and freestanding system headers |
| [common/init](common/init) | Kernel startup and shell services |
| [common/kernel](common/kernel) | Processes, system calls, terminals, scheduling and timekeeping |
| [common/mm](common/mm) | Physical frame allocation and reference counting |
| [common/fs](common/fs) | Filesystems, file descriptors and executable loaders |
| [common/net](common/net) | Network time and local sockets |
| [common/security](common/security) | Credentials, authentication and password hashing |
| [common/lib](common/lib) | Optional C++ runtime source |

CMake selects `arch/${KERNEL_ARCH}` using the toolchain's
`CMAKE_SYSTEM_PROCESSOR` by default. Set `-DKERNEL_ARCH=x86_64` to select
the current backend explicitly. Unsupported targets fail at configuration.
Use separate build directories for different toolchains.

Shared code includes backend headers as `<asm/...>`. To add a backend,
create `arch/<target>/CMakeLists.txt`, register its sources on `KERNEL.EXE`
and expose its include tree and CPU flags through `kernel_platform`.
Implement the operations declared by the architecture headers, the VMM
interface and the startup, exception and user transition entry points.
Keep the shared source list in [common/CMakeLists.txt](common/CMakeLists.txt).

Only x86-64 boots today. Another architecture also needs a matching boot
handoff, system toolchain, runtime ABI and compatible drivers. The shared
code currently assumes 64-bit addresses and 4 KiB pages.

## Workspace build

This repository is part of the [EFI64-DOS organization](https://github.com/EFI64-DOS). Follow the [workspace clone instructions](https://github.com/EFI64-DOS/system#clone-the-workspace) and [build prerequisites](https://github.com/EFI64-DOS/system#build). Keep `kernel/` alongside `system/` and run the following commands from their parent directory.

```sh
cmake -S system -B cmake-build-debug -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/system/x86_64-efi-toolchain.cmake"
cmake --build cmake-build-debug --target KERNEL.EXE -j4
```

## License

Original EFI64-DOS contributions use [GPL-2.0-only OR GPL-3.0-or-later](LICENSE).

[SIL Open Font License 1.1](licenses/OFL-Terminus.txt)

The separately licensed data in `common/include/console_glyphs.h` is an ASCII bitmap subset derived from Terminus Font. The data credits Dimitar Toshkov Zhekov (2020). The bundled OFL notice includes earlier copyright and reserved name notices. The original font name identifies its source.

## Native process isolation

1. **Address spaces.** The BIOS handoff identity-maps the first 4 GiB with
   2 MiB pages. UEFI retains firmware mappings. [vmm.c](arch/x86_64/mm/vmm.c) uses the
   identity-mapped BootInfo heap for zeroed, aligned pages. Each process
   copies the boot PML4 with U/S cleared and shares its supervisor subtrees.
   PML4 slot 128 must be unused. The image starts at `0x0000400000400000`,
   4 MiB into that slot, keeping the low kernel, PCI mappings and heap intact.
   There is no higher-half physical alias. A low supervisor access and a
   missing high address produce different page-fault codes.
2. **Privilege transitions.** [user_cpu.c](arch/x86_64/kernel/user_cpu.c) installs the GDT
   before the IDT, loads the TSS and programs the SYSCALL MSRs. IRETQ enters
   CS 0x23 and SS 0x1b. The MS x64 entry receives argc, argv and a private
   OsApi table. Its PE compatibility functions point at user RX stubs.
   [user_entry.S](arch/x86_64/kernel/user_entry.S) switches to the supervisor stack before
   enabling interrupts. RAX carries the operation and result. R10, RDX and R8
   carry up to three arguments. RCX and R11 are clobbered. The dispatcher
   checks the complete user range, direction, bounded strings and descriptor
   ownership. SYSRETQ uses sanitized flags and checks both return addresses.
3. **Lifetime.** Shell launches and synchronous Spawn borrow the caller's
   thread. Fork creates a private kernel stack and page tables. Managed user
   frames share references in [pmm.c](common/mm/pmm.c). Private writable leaves become
   read-only CoW entries in both trees. A write fault or a kernel copy to a
   user buffer resolves sharing one page at a time. Read-only executable
   pages stay read-only and the terminal framebuffer stays shared.
   Exec prepares the replacement while the calling address space is active
   and releases the old image after returning to the supervisor stack.
   [thread.c](common/kernel/sched/thread.c) binds the address space and a private RSP0 for each invocation,
   including a nested spawn. Kernel workers use the boot root. A switch
   reloads CR3 only if the physical root changes. A user exception returns
   through the saved supervisor continuation with status 128 plus vector.
   A user page fault requires CPL 3 and PFEC.U. Kernel faults retain the
   kernel diagnostic path. Normal exit and faults restore the parent before
   closing owned descriptors and freeing private pages and page tables.
4. **Verification.** Run the [opt-in probes](https://github.com/EFI64-DOS/test#ring-3-checks)
   with NX enabled. Serial logs show RIP and CR2 as 64-bit hexadecimal values.

This implementation requires four-level paging, an
identity-mapped boot heap and SYSCALL support. Stack guards are unmapped.
Data and stacks use NX when available. PE images need page-aligned sections,
no writable code and DIR64 relocations if rebased. Native apps still share
the filesystem. Each Ring 3 thread gets two 250 Hz PIT ticks (8 ms) per slice. Kernel code
still yields cooperatively. There are no CPU quotas.

The x86-64 scheduler can run user threads across address spaces on up to
32 homogeneous logical CPUs. It discovers enabled xAPIC IDs from the ACPI
MADT, with a QEMU TCG fallback. Each secondary CPU gets a private TSS,
stack, GDT and syscall entry. The boot CPU recalls all workers on kernel
entry and waits for them to leave their user address spaces before changing
mappings. Syscalls and faults are serviced on the boot CPU. Machines with
x2APIC enabled, unsupported topology or no usable low startup page use
time slicing. CPU 0 is required in all affinity masks.

Read `/proc/cpuinfo` for online CPU IDs and feature flags. PIT sampling
accounts for active and idle secondary CPUs in `/proc/stat`. Where supported,
the kernel enables AVX and saves the upper halves of YMM0–15 across traps,
syscalls, fork and signals. RDTSCP returns the logical CPU ID in ECX.
Build `SMP.EXE` from the opt-in SDK project in `tests/` to exercise affinity,
worker execution, TLS and vector state on QEMU with `-cpu max -smp 4`.
The optional THREADS.EXE probe prints the worker APIC ID mask and exercises
heap growth, TLS, synchronization, fork handlers and fault containment.

User heaps grow in page increments in a 64 GiB virtual range between mmap
and the stack reservation. Physical memory limits still apply. A smaller
per-application cap can be selected with EFI64DOS_HEAP_SIZE.

[Virtual terminals](common/kernel/tty.c) start on demand with Ctrl-Alt-F1 through
Ctrl-Alt-F12. Each owns a framebuffer, keyboard state and foreground
process group. Threads inherit a terminal and a copy of the working
directory unless CLONE_FS shares it. A terminal switch changes the display and keyboard focus while
the scheduler continues to run jobs on other terminals.
The emulator and installer remain kernel components. Java runs in userland as `/bin/JAVA.EXE`.

## Devices and drive aliases

[dev.c](common/fs/dev/dev.c) resolves virtual character devices for native programs.
The descriptor layer handles I/O, duplicates and per-terminal routing.
The path resolver translates `/mnt/D` through `/mnt/Z` for mounted drives
after normalizing relative components. Native volume queries use the
original cluster counts before DOS applies its 16-bit geometry conversion.
See [device files](https://github.com/EFI64-DOS/system/blob/main/NATIVE_C.md#device-files).

## Process monitoring

[proc.c](common/fs/proc/proc.c) serves snapshots of native processes across all
virtual terminals. Process records are copied without switching CR3.
The PIT samples Ring 3 execution and runnable counts at 250 Hz. The
load averages use one-second exponential updates. See the
[process file formats](https://github.com/EFI64-DOS/system/blob/main/NATIVE_C.md#process-files).

Ordinary signals stay within the caller's terminal. `SYS_KILL_NAMED`
allows a named signal across terminals. Only root may signal other users. The
kernel checks the current executable name and rejects terminal leaders,
the calling process and names that would be truncated.

## Logging and storage

`FsSerialPrintf` and `kprintf` append to a 64 KiB circular buffer. Each
`/proc/kmsg` open takes a snapshot. `dmesg -c` prints it and requests a
root-only clear. Timestamps use monotonic milliseconds from clock startup.

The boot console mirrors new ring entries until the first successful
tty1 claim by runit. The mirror pauses during Setup. A standalone `quiet`
string in the selected `blcfg.plist` entry's `Commands` array disables
mirroring for that boot without clearing the ring or disabling serial output.

The controller caches 256 4 KiB blocks by disk and LBA. Sector validity masks
permit short reads at the end of the disk. A write invalidates all overlapping
lines before issuing I/O. The existing FAT write queue takes precedence over
the cache. Read `CacheHits` and `CacheMisses` from `/proc/meminfo`.
The background disk worker also services lwIP at roughly 10 ms intervals.
`net_polls` in `/proc/stat` counts its calls, independently of shell input.

## Out-of-memory handling

Native process, file and pipe allocations leave up to 2 MiB of heap growth
space for kernel work. If a shared allocation fails and the operation cannot
recover, the kernel lets the syscall unwind and sends the requester SIGKILL.
A failed fork also targets its live, eligible descendants. The console and
serial log identify the victim. The parent can collect its status with waitpid.

Terminal leaders, Setup and restricted compiler clients are protected. When
a terminal leader cannot fork and at most one eighth of the heap is free,
the kernel targets the largest eligible job by image, stack and arena size
across all terminals. The failed fork returns ENOMEM and can be retried.

Exhausting a program's private musl arena still returns ENOMEM. Kernel-only
allocation failures retain their fatal diagnostic. See the test repository
for the disposable QEMU pressure image.

## Process regression program

Build `tests/process.c` as `PROC.EXE` with the updated SDK using
`tests/CMakeLists.txt`, or run the following commands from the workspace
root after building `bootdisk`.

```sh
d=cmake-build-debug
"$d/tinycc/edos-tcc" kernel/tests/process.c -o "$d/PROC.EXE"
python3 qemu/make_boot_disk.py "$d/legacy/fatboot.bin" "$d/BOOTX64.EFI" "$d/KERNEL.EXE" \
  boot/blcfg.plist "$d/process.img" --shell "$d/sh.exe" --setup "$d/SETUP.EXE" --efsctl "$d/legacy/efsctl" --app "$d/PROC.EXE"
qemu-system-x86_64 -m 512 -nic none -drive file="$d/process.img",format=raw,if=ide,snapshot=on
```

Choose the DOS prompt and run `proc $$` from PATH to verify that the parent PID matches Bash. Expect `PROCESS TEST PASS` and exit code
zero. The program re-executes itself and needs the exact filename above.

The same probe project builds `PERM.EXE` and `SPIN.EXE`. Run `perm` as
root on a disposable writable disk to exercise ownership, mode bits,
credential inheritance and privileged calls. Start `spin &` as the first
job, compare two reads of `/proc/stat`, switch to tty2 and run `ps`,
then return to tty1 and use `kill %1`. The probe never yields voluntarily.

## Linux x86-64 ELF execution

The shared exec path selects the ABI from the file header. EDOS and
PE32+ keep their MS x64 entry and native syscall conventions. Linux ELF
images enter with a 16-byte-aligned SysV stack containing argc, argv,
envp and auxv. The kernel supplies AT_RANDOM from the OS random device,
so provide RDRAND or virtio-rng. Fork preserves the personality. A
successful exec selects the new image's personality.

The loader accepts static PIE with relative RELA relocations, or PIE with
an absolute PT_INTERP path. It maps the designated interpreter separately,
sets AT_BASE and AT_ENTRY, and starts the interpreter to perform dynamic
relocations and load dependencies. The tested interpreter is Linux musl.
Fixed ET_EXEC images must be linked within
`[0x400000400000, 0x400080000000)`. The usual Linux base of 0x400000
overlaps supervisor mappings. Program headers must be in a loadable
segment. Load segments must occupy separate pages. The loader rejects
writable executable segments, executable stacks and recursive interpreters.

The x86-64 translation table reads RAX and RDI, RSI, RDX, R10, R8, R9.
It supports file and directory I/O, memory mapping, process creation,
TLS, clone, futex, signal handlers, masks, alternate signal stacks and
IPv4 and IPv6 TCP/UDP. Unix stream, datagram and sequenced-packet
endpoints support socketpair and named bindings. Names are local to the
running kernel and disappear on close. Filesystem socket inodes and
ancillary file descriptor passing are unavailable.

Linux signals 32–64 have private thread queues and shared process queues.
Each queue allows 256 pending records. Lower signal numbers take priority
and equal numbers retain send order. The kernel supports rt_sigqueueinfo,
rt_tgsigqueueinfo, rt_sigpending, rt_sigsuspend and rt_sigtimedwait.
Signal return restores the kernel-owned register snapshot. Nested handlers
are limited to four levels. Programs depending on modified user contexts,
arbitrary ioctls or complete Linux session semantics may behave differently.

For glibc testing, install a matching x86-64 interpreter and shared libraries
on a disposable image at their distribution paths. Build the IPC probe with
`x86_64-linux-gnu-gcc -fPIE -pie -pthread kernel/tests/linux_ipc.c -o ipc`.
Run it with executable permissions in the guest. The probe covers PTY
canonical and raw I/O, Unix socket types, IPv6 UDP loopback and queued
real-time signals including thread-directed delivery.

Build the optional `linux-bootdisk` target for a developer image containing
the Linux musl runtime, CPython and native st. See ../cpython/README.md.
To build the dynamic probe from the workspace after building that target

```sh
cd cmake-build-debug/linux-ports/python
./cc ../../../kernel/tests/linux_dynamic.c -o ../dynamic
```

Copy the probe to /usr/bin/dynamic on a disposable developer disk and
set mode 0755. Running it should report PT_INTERP, signal, pthread, UDP
and TCP passes. The network checks use loopback.

### QEMU probes

Run the following from the kernel repository with Clang and ld.lld on
PATH. Supply a stock x86-64 Linux musl installation built with -fPIC
for the C probe. Omit the argument to build just the assembly fixtures.

```sh
src="$PWD"
out=$(mktemp -d)
cd "$out"
"$src/tests/build-elf64.sh" /path/to/linux-musl/lib
```

Copy elfpie, elffixed, badelf, wxelf, interpelf and linuxc to /bin on
a disposable guest disk. Set their modes to 0755. Run the following
from the guest shell.

```sh
/bin/elfpie hello
/bin/elffixed hello
/bin/linuxc
```

The first two should print `ELF64 PASS` after testing relocation, BSS,
syscall errors, mmap, fork, wait and rejection of truncated input.
The C probe checks TLS, clocks, allocation, file I/O and rejection of
W+X images and a missing interpreter. It prints `Linux musl PASS`
and replaces itself with native /bin/ls.exe to list /etc.
