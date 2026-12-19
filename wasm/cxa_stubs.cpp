// Minimal exception runtime for the WebAssembly build.
//
// The only throw on any path the browser engine can reach is
// std::bad_alloc in huge_alloc.hpp, i.e. the tab ran out of memory. The
// WASI libc++ ships without an exception runtime, so instead of modifying the
// engine headers, a throw here aborts, exactly what an uncaught bad_alloc does.
#include <cstdlib>

extern "C" {
void* __cxa_allocate_exception(unsigned long size) noexcept { return std::malloc(size); }
void  __cxa_free_exception(void* p) noexcept { std::free(p); }
[[noreturn]] void __cxa_throw(void*, void*, void (*)(void*)) { __builtin_trap(); }
}
