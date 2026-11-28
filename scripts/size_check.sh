#!/bin/sh
# Cross-compiles a map-only program for a Cortex-M7 and reports its text size, so a target without
# an allocator-happy libc can see what ycpp costs. Fails above 100 KB of text.
#
#   scripts/size_check.sh [max_text_kb]
#
# Needs arm-none-eabi-g++ and arm-none-eabi-size (dnf install arm-none-eabi-gcc-cs arm-none-eabi-binutils-cs).
set -eu

limit_kb=${1:-100}
root=$(cd "$(dirname "$0")/.." && pwd)
build=$(mktemp -d)
trap '[ -n "${KEEP:-}" ] && echo "kept $build" || rm -rf "$build"' EXIT

cxx=${CXX:-arm-none-eabi-g++}
size=${SIZE:-arm-none-eabi-size}

for tool in "$cxx" "$size"; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "size_check: $tool is not installed; skipping the cross build." >&2
    echo "size_check: install arm-none-eabi-gcc-cs and arm-none-eabi-binutils-cs." >&2
    exit 2
  fi
done

# The map-only configuration: what a board that only needs maps has to carry. Text and array are
# compiled out, so their objects are neither built nor linked here.
mkdir -p "$build/include/ycpp"
cat > "$build/include/ycpp/config.hpp" <<'EOF'
#pragma once

#define YCPP_FEATURE_TEXT 0
#define YCPP_FEATURE_ARRAY 0
#define YCPP_FEATURE_XML 0
#define YCPP_FEATURE_SUBDOC 0
#define YCPP_FEATURE_DEEP_OBSERVE 0
#define YCPP_FEATURE_UNDO 0
EOF

# A board build has no exception runtime and no host headers, so the program only uses what ycpp
# itself needs.
cat > "$build/main.cpp" <<'EOF'
#include <cstdint>
#include <cstdlib>
#include <new>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/map.hpp"

// OOM aborts, as the library expects. Replacing the allocation hooks keeps libstdc++'s operator new
// and the exception scaffolding it drags in out of the image.
void* operator new(std::size_t size) {
  void* const memory = std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) {
    std::abort();
  }
  return memory;
}

// The aligned form keeps the malloc'd pointer in front of the returned block so delete can free it.
void* operator new(std::size_t size, std::align_val_t alignment) {
  const std::size_t aligned = static_cast<std::size_t>(alignment);
  const std::size_t room = (size == 0 ? 1 : size) + aligned + sizeof(void*);
  void* const raw = std::malloc(room);
  if (raw == nullptr) {
    std::abort();
  }
  std::uintptr_t address = reinterpret_cast<std::uintptr_t>(raw) + sizeof(void*);
  address = (address + aligned - 1) / aligned * aligned;
  reinterpret_cast<void**>(address)[-1] = raw;
  return reinterpret_cast<void*>(address);
}

void* operator new[](std::size_t size) { return ::operator new(size); }

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
  if (memory != nullptr) {
    std::free(reinterpret_cast<void**>(memory)[-1]);
  }
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  ::operator delete(memory, std::align_val_t{0});
}
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

// libstdc++'s verbose terminate handler demangles the type name it prints; the demangler alone is
// 32 KB of text. A board build is fine with the mangled name, so keep it out of the image.
extern "C" char* __cxa_demangle(const char*, char*, std::size_t*, int*) { return nullptr; }

// A sink the optimizer cannot see through, so the encoded bytes and the JSON are really produced.
extern "C" [[gnu::noinline]] void board_sink(const unsigned char* data, unsigned long size) {
  asm volatile("" : : "r"(data), "r"(size) : "memory");
}

extern "C" int run() {
  ycpp::Doc doc(1, true);
  ycpp::MapRef map = doc.map("root");
  map.set("a", ycpp::Any{std::int64_t{1}});
  map.set("b", ycpp::Any{std::string_view("two")});
  map.set("c", ycpp::Any{true});
  const std::vector<ycpp::byte> state = doc.encode_state_as_update();
  board_sink(state.data(), state.size());
  const std::string json = map.to_json();
  board_sink(reinterpret_cast<const unsigned char*>(json.data()), json.size());
  return 0;
}
EOF

flags="-std=c++23 -Os -DNDEBUG -mcpu=cortex-m7 -mthumb -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -ffunction-sections -fdata-sections -Wno-psabi -I$build/include -I$root/include -DYCPP_MAX_ANY_DEPTH=8"

# The two wrapped dependencies, looked up so a wrap update does not need a version bump here.
first_dir() {
  for candidate in "$@"; do
    if [ -d "$candidate" ] || [ -f "$candidate" ]; then
      printf '%s' "$candidate"
      return 0
    fi
  done
  return 1
}
# shellcheck disable=SC2086
dragonbox_include=$(first_dir "$root"/subprojects/dragonbox-*/include) || missing=1
# shellcheck disable=SC2086
dragonbox_source=$(first_dir "$root"/subprojects/dragonbox-*/source/dragonbox_to_chars.cpp) || missing=1
# shellcheck disable=SC2086
fast_float_include=$(first_dir "$root"/subprojects/fast_float-*/include) || missing=1
if [ -n "${missing:-}" ]; then
  echo "size_check: the wrapped dependencies are not downloaded, run meson subprojects download" >&2
  exit 2
fi
flags="$flags -I$dragonbox_include -I$fast_float_include"

# shellcheck disable=SC2086
"$cxx" $flags -c "$build/main.cpp" -o "$build/main.o"
mkdir -p "$build/ycpp" "$build/deps"
objects=""
for source in "$root"/src/*.cpp; do
  case "$(basename "$source")" in
    text.cpp | array.cpp | relative_position.cpp | xml.cpp | subdoc.cpp | undo_manager.cpp) continue ;;
  esac
  object="$build/ycpp/$(basename "$source" .cpp).o"
  # shellcheck disable=SC2086
  "$cxx" $flags -c "$source" -o "$object"
  objects="$objects $object"
done
# shellcheck disable=SC2086
"$cxx" $flags -c "$dragonbox_source" -o "$build/deps/dragonbox_to_chars.o"
objects="$objects $build/deps/dragonbox_to_chars.o"

# shellcheck disable=SC2086
# run() is the entry point, so --gc-sections keeps exactly what it reaches; nosys.specs stubs the syscalls.
# -nostartfiles drops crtbegin, but some libstdc++/newlib pairs (Ubuntu's GCC 13) still reference
# __dso_handle and _fini; without a definition their link fails with "bad value". Both are
# placeholders that add no code, so the measured size is unchanged.
"$cxx" $flags --specs=nosys.specs -nostartfiles -Wl,--gc-sections -Wl,-e,run -Wl,-Map,"$build/size_check.map" \
  -Wl,--defsym=__dso_handle=0 -Wl,--defsym=_fini=0 \
  "$build/main.o" $objects -o "$build/size_check.elf"
"$size" "$build/size_check.elf"

text=$("$size" "$build/size_check.elf" | awk 'NR == 2 { print $1 }')
# ycpp's own share: the .text and .rodata input sections the linker kept from ycpp's objects.
own=$(awk -v dir="$build/ycpp/" '
  /^Linker script and memory map/ { kept = 1; next }
  !kept { next }
  /^ \.(text|rodata)/ { if (NF >= 4 && index($4, dir) == 1) { sum += strtonum($3) } else { pending = 1 } next }
  pending && NF >= 3 && $1 ~ /^0x/ { if (index($3, dir) == 1) sum += strtonum($2); pending = 0; next }
  { pending = 0 }
  END { print sum + 0 }' "$build/size_check.map")
echo "size_check: ycpp objects ${own} bytes of text+rodata (the rest is libstdc++ and newlib)"
limit=$((limit_kb * 1024))
echo "size_check: text ${text} bytes, limit ${limit} bytes (${limit_kb} KB)"
if [ "$text" -gt "$limit" ]; then
  echo "size_check: FAILED, text is over the limit" >&2
  exit 1
fi
echo "size_check: ok"

# A board that shares text (PRISM's crdt flavor) compiles every source with every feature on, where
# std::uint32_t is unsigned long and std::size_t unsigned int: check they all still compile there.
mkdir -p "$build/all/ycpp"
sed -e 's/@\(YCPP_FEATURE_[A-Z_]*\)@/1/' "$root/include/ycpp/config.hpp.in" > "$build/all/ycpp/config.hpp"
for source in "$root"/src/*.cpp; do
  # shellcheck disable=SC2086
  "$cxx" ${flags/-I$build\/include/-I$build/all} -I"$root/src" -fsyntax-only "$source" || {
    echo "size_check: FAILED, $(basename "$source") does not compile for the board with every feature on" >&2
    exit 1
  }
done
echo "size_check: every source compiles for the board with every feature on"
