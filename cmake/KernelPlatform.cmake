# Shared compilation environment for the kernel and its linked object libraries.
add_library(kernel_platform INTERFACE)
target_link_libraries(kernel_platform INTERFACE boot_headers)
target_include_directories(kernel_platform INTERFACE
    "${CMAKE_CURRENT_LIST_DIR}/../include"
    "${CMAKE_CURRENT_LIST_DIR}/../../newlib/include"
    "${CMAKE_CURRENT_LIST_DIR}/../../emu2/include"
    "${NEWLIB_DIR}/include")
target_compile_definitions(kernel_platform INTERFACE __wchar_t=__newlib_wchar_t)
target_compile_options(kernel_platform INTERFACE ${COMMON_CFLAGS} -mcmodel=small -U_WIN32 -U_WIN64
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -fno-threadsafe-statics>)
