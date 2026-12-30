if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64" OR
   NOT CMAKE_C_COMPILER_TARGET MATCHES "^x86_64-")
    message(FATAL_ERROR "The x86_64 kernel requires an x86_64 target toolchain")
endif()

target_include_directories(kernel_platform INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(kernel_platform INTERFACE -mcmodel=small)
target_sources(KERNEL.EXE PRIVATE
    kernel/crt0.S kernel/exception.c kernel/x64_exception.S
    kernel/entry.c kernel/user_cpu.c kernel/user_entry.S kernel/context.c
    kernel/timer.c kernel/random.c lib/string.c mm/vmm.c)
target_link_options(KERNEL.EXE PRIVATE
        -subsystem:native
        -entry:KernelMain
        -base:0x200000
        -fixed:no
)

find_program(AP_NASM nasm REQUIRED)
set(ap_object "${CMAKE_CURRENT_BINARY_DIR}/start_ap.obj")
add_custom_command(OUTPUT "${ap_object}"
    COMMAND "${AP_NASM}" -f win64 "${CMAKE_CURRENT_SOURCE_DIR}/kernel/start_ap.asm" -o "${ap_object}"
    DEPENDS kernel/start_ap.asm VERBATIM)
target_sources(KERNEL.EXE PRIVATE kernel/smp.c kernel/features.c "${ap_object}")
add_custom_target(ap-trampoline DEPENDS "${ap_object}")
add_dependencies(KERNEL.EXE ap-trampoline)
