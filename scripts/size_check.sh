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

# A board build has no heap and no host headers, so the program only uses what ycpp itself needs.
cat > "$build/main.cpp" <<'EOF'
#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/map.hpp"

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

flags="-std=c++23 -Os -mcpu=cortex-m7 -mthumb -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -ffunction-sections -fdata-sections -Wno-psabi -I$root/include -DYCPP_MAX_ANY_DEPTH=8"

# shellcheck disable=SC2086
"$cxx" $flags -c "$build/main.cpp" -o "$build/main.o"
objects=""
for source in "$root"/src/*.cpp; do
  object="$build/$(basename "$source" .cpp).o"
  # shellcheck disable=SC2086
  "$cxx" $flags -c "$source" -o "$object"
  objects="$objects $object"
done

# shellcheck disable=SC2086
# run() is the entry point, so --gc-sections keeps exactly what it reaches; nosys.specs stubs the syscalls.
"$cxx" $flags --specs=nosys.specs -nostartfiles -Wl,--gc-sections -Wl,-e,run -Wl,-Map,"$build/size_check.map" \
  "$build/main.o" $objects -o "$build/size_check.elf"
"$size" "$build/size_check.elf"

text=$("$size" "$build/size_check.elf" | awk 'NR == 2 { print $1 }')
# ycpp's own share: the .text and .rodata input sections the linker kept from ycpp's objects.
own=$(awk -v dir="$build/" '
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
