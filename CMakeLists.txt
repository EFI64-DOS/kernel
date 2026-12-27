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
    $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/../avian/include/avian_compat.h -fno-exceptions -fno-rtti -fno-threadsafe-statics>)

set_source_files_properties(src/fs.c src/basic_io.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(src/clock.c PROPERTIES COMPILE_DEFINITIONS "${NEWLIB_CLOCK_FEATURES}")

add_executable(KERNEL.EXE
    src/clock.c src/crt0.S src/kmain.c src/exception.c src/x64_exception.S
    src/basic_io.c src/syscalls.c src/fs.c src/iso9660.c src/keyboard.c
    src/disk_controller.c src/exec.c src/thread.c src/pthread.c
    src/cxx_runtime.cpp src/dirent_bridge.c)
target_link_libraries(KERNEL.EXE PRIVATE
        kernel_platform serial efi64dos_printf emu2 zlib avian
        "${NEWLIB_DIR}/lib/libc.a"
        "${NEWLIB_DIR}/lib/libm.a")

target_link_options(KERNEL.EXE PRIVATE
        -subsystem:native
        -entry:KernelMain
        -base:0x200000
        -fixed:no
)

add_custom_command(TARGET KERNEL.EXE POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EFI64DOS_WORKSPACE}/qemu/esp/EFI/BOOT"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:KERNEL.EXE>
        ${EFI64DOS_WORKSPACE}/qemu/esp/EFI/BOOT/KERNEL.EXE
)
