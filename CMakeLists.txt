# Shared compilation environment for the kernel and its linked object libraries.
add_library(kernel_platform INTERFACE)
target_link_libraries(kernel_platform INTERFACE boot_headers)
target_include_directories(kernel_platform INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../newlib/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../emu2/include"
    "${NEWLIB_DIR}/include")
target_compile_definitions(kernel_platform INTERFACE __wchar_t=__newlib_wchar_t)
target_compile_options(kernel_platform INTERFACE ${COMMON_CFLAGS} -mcmodel=small -U_WIN32 -U_WIN64
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -fno-threadsafe-statics>)

set_source_files_properties(src/fs.c src/basic_io.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(src/clock.c src/ntp.c src/account.c src/user.c src/user_wait.c src/proc.c PROPERTIES COMPILE_DEFINITIONS "${NEWLIB_CLOCK_FEATURES}")

add_executable(KERNEL.EXE
    src/clock.c src/ntp.c src/crt0.S src/kmain.c src/exception.c src/x64_exception.S
    src/account.c src/pam.c src/dev.c src/proc.c src/tty.c src/basic_io.c src/syscalls.c src/fs.c src/iso9660.c src/keyboard.c
    src/disk_controller.c src/exec.c src/edos.c src/linker.c src/vmm.c src/pmm.c src/user_cpu.c src/user_entry.S src/user.c src/user_wait.c src/user_fd.c src/thread.c src/pthread.c
    src/dirent_bridge.c)
target_link_libraries(KERNEL.EXE PRIVATE
        kernel_platform serial efi64dos_printf emu2 zlib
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
set_source_files_properties(src/account.c PROPERTIES COMPILE_OPTIONS "-O2")
