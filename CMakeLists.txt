include(cmake/KernelPlatform.cmake)

set_source_files_properties(src/fs.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(src/clock.c src/ntp.c src/account.c src/user.c src/user_wait.c src/proc.c PROPERTIES COMPILE_DEFINITIONS "${NEWLIB_CLOCK_FEATURES}")

add_executable(KERNEL.EXE
    src/clock.c src/ntp.c src/crt0.S src/kmain.c src/exception.c src/x64_exception.S
    src/account.c src/offline_hash.c src/pam.c src/dev.c src/proc.c src/tty.c src/syscalls.c src/fs.c src/iso9660.c
    src/exec.c src/edos.c src/linker.c src/vmm.c src/pmm.c src/user_cpu.c src/user_entry.S src/user.c src/user_wait.c src/user_fd.c src/unix_stream.c src/thread.c src/pthread.c
    src/dirent_bridge.c)
target_link_libraries(KERNEL.EXE PRIVATE
        kernel_platform efi64dos_printf emu2 zlib
        # Use the curses archive without the userland startup/link flags.
        kernel_curses
        "${NEWLIB_DIR}/lib/libc.a"
        "${NEWLIB_DIR}/lib/libm.a")

target_link_options(KERNEL.EXE PRIVATE
        -subsystem:native
        -entry:KernelMain
        -base:0x200000
        -fixed:no
)

# Build the volume driver with the same ABI as the kernel.
target_sources(KERNEL.EXE PRIVATE ../efs/src/efs.c)
target_include_directories(KERNEL.EXE PRIVATE ../efs/include ../curses/upstream)
set_source_files_properties(../efs/src/efs.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(src/account.c src/offline_hash.c PROPERTIES COMPILE_OPTIONS "-O2")
