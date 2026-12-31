set(KERNEL_ARCH "${CMAKE_SYSTEM_PROCESSOR}" CACHE STRING "Kernel target architecture")
if(NOT KERNEL_ARCH MATCHES "^[a-zA-Z0-9_]+$" OR
   NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/arch/${KERNEL_ARCH}/CMakeLists.txt")
    message(FATAL_ERROR "No kernel backend for KERNEL_ARCH='${KERNEL_ARCH}'")
endif()

include(cmake/KernelPlatform.cmake)
add_executable(KERNEL.EXE)
add_subdirectory(arch/${KERNEL_ARCH})
add_subdirectory(common)
if(EFI64DOS_CONFIG)
    target_compile_definitions(KERNEL.EXE PRIVATE EDOS_TMP_MIB=${CONFIG_TMPFS_MIB} EDOS_LOG_KIB=${CONFIG_LOG_KIB})
    if(NOT CONFIG_DHCP_ON_BOOT)
        target_compile_definitions(KERNEL.EXE PRIVATE EDOS_MANUAL_NETWORK)
    endif()
endif()

target_link_libraries(KERNEL.EXE PRIVATE
        kernel_platform efi64dos_printf emu2 zlib
        # Use the curses archive without the userland startup/link flags.
        $<$<NOT:$<BOOL:${EFI64DOS_CONFIG}>>:kernel_ncurses>
        "${NEWLIB_DIR}/lib/libc.a"
        "${NEWLIB_DIR}/lib/libm.a")

# Build the volume driver with the same ABI as the kernel.
target_sources(KERNEL.EXE PRIVATE ../efs/src/efs.c)
target_include_directories(KERNEL.EXE PRIVATE ../efs/include)
set_source_files_properties(../efs/src/efs.c PROPERTIES COMPILE_OPTIONS "-O2")
