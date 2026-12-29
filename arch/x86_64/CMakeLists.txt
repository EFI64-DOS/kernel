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
