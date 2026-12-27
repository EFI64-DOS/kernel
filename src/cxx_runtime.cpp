#include <stddef.h>
#include <stdlib.h>

extern "C" void __assert_func(const char *, int, const char *, const char *);

void *operator new(size_t size) { return malloc(size); }
void *operator new[](size_t size) { return malloc(size); }
void operator delete(void *ptr) noexcept { free(ptr); }
void operator delete[](void *ptr) noexcept { free(ptr); }
void operator delete(void *ptr, size_t) noexcept { free(ptr); }
void operator delete[](void *ptr, size_t) noexcept { free(ptr); }

extern "C" int _purecall(void) {
    __assert_func(__FILE__, __LINE__, "_purecall", "pure virtual function called");
    return 0;
}
