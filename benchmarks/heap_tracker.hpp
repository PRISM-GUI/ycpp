// One heap measure for every engine of every benchmark: the live bytes of each block the malloc
// family hands out, as malloc_usable_size reports them (ycpp: the C++ allocator inside libstdc++
// calls malloc, so it is counted here too; Yrs: Rust allocates through malloc directly).
#pragma once

#include <cstddef>

namespace heap {

extern std::size_t live;
extern std::size_t peak;

void note(void* pointer);
void release(void* pointer);
void reset_peak();

void* allocate(std::size_t size, std::size_t alignment);
void release_and_free(void* pointer);

}
