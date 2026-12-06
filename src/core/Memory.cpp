#include "core/Memory.h"

#if defined(VOTERPOOL_WITH_JEMALLOC)
#include <jemalloc/jemalloc.h>
#include <new>
#endif

#include <fstream>

#if defined(__linux__)
#include <unistd.h>
#endif

namespace voterpool::Memory {

bool configure() {
#if defined(VOTERPOOL_WITH_JEMALLOC)
    size_t sz = sizeof(size_t);
    return mallctl("version", nullptr, nullptr, nullptr, 0) == 0;
#else
    return false;
#endif
}

std::uint64_t residentMemoryBytes() {
#if defined(__linux__)
    std::ifstream statm("/proc/self/statm");
    unsigned long long totalPages = 0;
    unsigned long long residentPages = 0;
    if (!(statm >> totalPages >> residentPages) || residentPages == 0) return 0;
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) return 0;
    return static_cast<std::uint64_t>(residentPages) * static_cast<std::uint64_t>(pageSize);
#else
    return 0;
#endif
}

}  // namespace voterpool::Memory

#if defined(VOTERPOOL_WITH_JEMALLOC)
void* operator new(std::size_t size) {
    void* p = malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return malloc(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return malloc(size); }
void* operator new(std::size_t size, std::align_val_t al) {
    void* p = aligned_alloc(static_cast<std::size_t>(al), size);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t size, std::align_val_t al) { return ::operator new(size, al); }
void* operator new(std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept { return aligned_alloc(static_cast<std::size_t>(al), size); }
void* operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept { return aligned_alloc(static_cast<std::size_t>(al), size); }

void operator delete(void* p) noexcept { free(p); }
void operator delete[](void* p) noexcept { free(p); }
void operator delete(void* p, std::size_t) noexcept { free(p); }
void operator delete[](void* p, std::size_t) noexcept { free(p); }
void operator delete(void* p, std::align_val_t) noexcept { free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { free(p); }
void operator delete(void* p, std::align_val_t, std::size_t) noexcept { free(p); }
void operator delete[](void* p, std::align_val_t, std::size_t) noexcept { free(p); }
#endif
