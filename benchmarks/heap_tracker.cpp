// The heap tracker itself: a --wrap on the C allocator plus the global operator new/delete, so one
// executable can see both ycpp's and libyrs.a's allocations on the same basis.
#include "heap_tracker.hpp"

// `--wrap` is a GNU linker feature and `malloc_usable_size` is a glibc one, so the counters only exist
// where meson sets BENCH_HEAP=1 (an ELF toolchain). The benchmarks build everywhere with the same API;
// off Linux the heap column is simply empty.
#if !defined(BENCH_HEAP)
#define BENCH_HEAP 0
#endif

#if BENCH_HEAP

#include <malloc.h>

#include <cstddef>
#include <new>

namespace heap {

std::size_t live = 0;
std::size_t peak = 0;

void note(void* pointer) {
  if (pointer == nullptr) {
    return;
  }
  live += malloc_usable_size(pointer);
  if (live > peak) {
    peak = live;
  }
}

void release(void* pointer) {
  if (pointer == nullptr) {
    return;
  }
  live -= malloc_usable_size(pointer);
}

void reset_peak() { peak = live; }

}  // namespace heap

// libstdc++ is a shared library, so its operator new cannot be wrapped at link time; C++
// allocations are therefore counted here, at the operator, which calls malloc itself (counted
// once, not twice) so that the --wrap'd malloc stays for libyrs.a and the C library.
extern "C" {
void* __real_malloc(std::size_t);
void* __real_calloc(std::size_t, std::size_t);
void* __real_realloc(void*, std::size_t);
void __real_free(void*);
void* __real_aligned_alloc(std::size_t, std::size_t);
int __real_posix_memalign(void**, std::size_t, std::size_t);
}

namespace heap {

void* allocate(std::size_t size, std::size_t alignment) {
  const std::size_t bytes = size == 0 ? 1 : size;
  void* pointer =
      alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__
          ? __real_malloc(bytes)
          : __real_aligned_alloc(alignment, (bytes + alignment - 1) / alignment * alignment);
  if (pointer == nullptr) {
    throw std::bad_alloc{};
  }
  note(pointer);
  return pointer;
}

void release_and_free(void* pointer) {
  release(pointer);
  __real_free(pointer);
}

}

extern "C" void* __wrap_malloc(std::size_t size) {
  void* pointer = __real_malloc(size);
  heap::note(pointer);
  return pointer;
}
extern "C" void* __wrap_calloc(std::size_t count, std::size_t size) {
  void* pointer = __real_calloc(count, size);
  heap::note(pointer);
  return pointer;
}
extern "C" void* __wrap_realloc(void* pointer, std::size_t size) {
  heap::release(pointer);
  void* moved = __real_realloc(pointer, size);
  heap::note(moved);
  return moved;
}
extern "C" void __wrap_free(void* pointer) {
  heap::release(pointer);
  __real_free(pointer);
}
extern "C" void* __wrap_aligned_alloc(std::size_t alignment, std::size_t size) {
  void* pointer = __real_aligned_alloc(alignment, size);
  heap::note(pointer);
  return pointer;
}
extern "C" int __wrap_posix_memalign(void** out, std::size_t alignment, std::size_t size) {
  const int code = __real_posix_memalign(out, alignment, size);
  if (code == 0) {
    heap::note(*out);
  }
  return code;
}

void* operator new(std::size_t size) {
  return heap::allocate(size, __STDCPP_DEFAULT_NEW_ALIGNMENT__);
}
void* operator new[](std::size_t size) {
  return heap::allocate(size, __STDCPP_DEFAULT_NEW_ALIGNMENT__);
}
void* operator new(std::size_t size, std::align_val_t alignment) {
  return heap::allocate(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return heap::allocate(size, static_cast<std::size_t>(alignment));
}
void operator delete(void* pointer) noexcept { heap::release_and_free(pointer); }
void operator delete[](void* pointer) noexcept { heap::release_and_free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { heap::release_and_free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { heap::release_and_free(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { heap::release_and_free(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { heap::release_and_free(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept {
  heap::release_and_free(pointer);
}
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept {
  heap::release_and_free(pointer);
}
#else

#include <cstdlib>
#include <new>

namespace heap {

std::size_t live = 0;
std::size_t peak = 0;

void note(void*) {}
void release(void*) {}
void reset_peak() {}

void* allocate(std::size_t size, std::size_t alignment) {
  const std::size_t bytes = size == 0 ? 1 : size;
  void* pointer = alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__
                      ? std::malloc(bytes)
                      : std::aligned_alloc(alignment, (bytes + alignment - 1) / alignment * alignment);
  if (pointer == nullptr) {
    throw std::bad_alloc{};
  }
  return pointer;
}

void release_and_free(void* pointer) { std::free(pointer); }

}

#endif
