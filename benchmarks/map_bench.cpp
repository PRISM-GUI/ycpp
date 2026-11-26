// The benchmark driver: one workload table, run against every engine in engine.hpp. The clock
// covers the workload alone; the final encode and JSON render happen after it stops.
#include <malloc.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine.hpp"
#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/item.hpp"

namespace heap {

std::size_t live = 0;
std::size_t peak = 0;

// One measure for both engines: the live bytes of every block the malloc family hands out, as
// malloc_usable_size reports them (ycpp: the C++ allocator inside libstdc++ calls malloc, so it is
// counted here too; Yrs: Rust allocates through malloc directly).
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

namespace {

using bench::Any;
using bench::byte;
using bench::EngineDoc;
using bench::MakeDoc;

// Overridable from the command line so a profiler run can take a single pass.
int repeats = 5;
constexpr std::size_t keys = 10000;

// malloc_usable_size reports whole blocks, so both engines are measured on the same basis.
// The tracking is a plain add/subtract on the path of every allocation; the timed repeats pay it,
// but both engines pay the same, and it is the only way to see a Rust allocation from here.
std::string key_of(std::size_t index) {
  char text[32];
  std::snprintf(text, sizeof(text), "key%05zu", index);
  return text;
}

// The value mix every workload writes: an integer, a real, a 16-character string and a boolean.
Any value_of(std::size_t index) {
  switch (index % 4) {
    case 0:
      return Any{static_cast<std::int64_t>(index)};
    case 1:
      return Any{0.5 + static_cast<double>(index)};
    case 2: {
      // size_t prints up to 20 digits; every workload stays below 10000, so this is 16 characters.
      char text[32];
      std::snprintf(text, sizeof(text), "value-%010zu", index);
      return Any{std::string_view(text)};
    }
    default:
      return Any{index % 8 < 4};
  }
}

struct Result {
  std::unique_ptr<EngineDoc> doc;
  // What the workload produced for a peer when that is not the document's own encoding (M6's
  // diff); empty means "the document's encode_state()".
  std::vector<byte> produced;
};

using Run = Result (*)(MakeDoc make);

Result run_distinct_keys(MakeDoc make) {
  std::unique_ptr<EngineDoc> doc = make(1, true);
  for (std::size_t index = 0; index < keys; ++index) {
    doc->set(key_of(index), value_of(index));
  }
  return Result{std::move(doc), {}};
}

Result run_one_key(MakeDoc make) {
  std::unique_ptr<EngineDoc> doc = make(1, true);
  for (std::size_t index = 0; index < keys; ++index) {
    doc->set("k", value_of(index));
  }
  return Result{std::move(doc), {}};
}

Result run_many_clients(MakeDoc make) {
  std::vector<std::vector<byte>> updates;
  for (std::size_t peer = 0; peer < 100; ++peer) {
    std::unique_ptr<EngineDoc> source = make(100 + peer, true);
    for (std::size_t index = 0; index < 100; ++index) {
      source->set("peer" + std::to_string(peer) + "_" + key_of(index),
                  value_of(peer * 100 + index));
    }
    updates.push_back(source->encode_state());
  }
  std::unique_ptr<EngineDoc> merged = make(1, true);
  for (const std::vector<byte>& update : updates) {
    merged->apply(update);
  }
  return Result{std::move(merged), {}};
}

Result run_sync_stream(MakeDoc make) {
  std::unique_ptr<EngineDoc> source = make(2, true);
  std::unique_ptr<EngineDoc> target = make(1, true);
  std::vector<byte> seen = source->state_vector();
  for (std::size_t index = 0; index < keys; ++index) {
    source->set(key_of(index), value_of(index));
    target->apply(source->encode_state(seen));
    seen = source->state_vector();
  }
  return Result{std::move(target), {}};
}

Result run_full_state(MakeDoc make) {
  std::unique_ptr<EngineDoc> source = make(1, true);
  for (std::size_t index = 0; index < keys; ++index) {
    source->set(key_of(index), value_of(index));
  }
  const std::vector<byte> state = source->encode_state();
  std::unique_ptr<EngineDoc> copy = make(2, true);
  copy->apply(state);
  return Result{std::move(copy), {}};
}

Result run_state_diff(MakeDoc make) {
  std::unique_ptr<EngineDoc> server = make(1, true);
  std::unique_ptr<EngineDoc> peer = make(2, true);
  for (std::size_t index = 0; index < keys; ++index) {
    server->set(key_of(index), value_of(index));
    peer->set("peer_" + key_of(index), value_of(index + 1));
  }
  const std::vector<byte> state = peer->state_vector();
  const std::vector<byte> diff = server->encode_state(state);
  peer->apply(diff);
  return Result{std::move(peer), diff};
}

struct Workload {
  const char* name;
  const char* detail;
  Run run;
};

constexpr std::array<Workload, 6> workloads{{
    {"M1", "10k distinct keys, one transaction each", run_distinct_keys},
    {"M2", "10k overwrites of one key (gc on)", run_one_key},
    {"M3", "100 clients x 100 sets, 100 updates merged", run_many_clients},
    {"M4", "10k single-set updates applied one by one", run_sync_stream},
    {"M5", "encode the M1 state, apply it into a fresh doc", run_full_state},
    {"M6", "state vector + diff from a peer, applied (sync step 2)", run_state_diff},
}};

struct Measurement {
  double milliseconds = 0.0;
  std::size_t heap = 0;
  std::string json;
  std::vector<byte> encoded;
};

double median(std::vector<double> samples) {
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

// Both engines report the same way: the peak live heap the tracker saw during the run.
Measurement measure(MakeDoc make, Run run) {
  std::vector<double> samples;
  samples.reserve(repeats);
  std::size_t heap_peak = 0;
  std::string json;
  std::vector<byte> encoded;
  for (int repeat = 0; repeat < repeats; ++repeat) {
    heap::reset_peak();
    const std::size_t before = heap::live;
    const auto start = std::chrono::steady_clock::now();
    Result result = run(make);
    const auto stop = std::chrono::steady_clock::now();
    samples.push_back(std::chrono::duration<double, std::milli>(stop - start).count());
    heap_peak = std::max(heap_peak, heap::peak - before);
    if (repeat + 1 == repeats) {
      json = result.doc->json();
      encoded = result.produced.empty() ? result.doc->encode_state() : result.produced;
    }
  }
  return Measurement{median(std::move(samples)), heap_peak, std::move(json), std::move(encoded)};
}

void print_engine_row(const Workload& work, const char* engine, const Measurement& result) {
  std::printf("| %s %s | %s | %.3f | %zu | %zu |\n", work.name, work.detail, engine,
              result.milliseconds, result.encoded.size(), result.heap);
}

// The two containers dominate an item's footprint, so their size decides what a document costs.
void print_sizes() {
  std::printf("\n## Struct sizes (bytes)\n\n");
  std::printf("| type | size |\n| --- | --- |\n");
  std::printf("| `ID` | %zu |\n", sizeof(ycpp::ID));
  std::printf("| `std::optional<ID>` | %zu |\n", sizeof(std::optional<ycpp::ID>));
  std::printf("| `Parent` | %zu |\n", sizeof(ycpp::Parent));
  std::printf("| `std::optional<std::pmr::string>` | %zu |\n", sizeof(std::optional<std::pmr::string>));
  std::printf("| `Any` | %zu |\n", sizeof(ycpp::Any));
  std::printf("| `ContentString` | %zu |\n", sizeof(ycpp::ContentString));
  std::printf("| `ContentAny` | %zu |\n", sizeof(ycpp::ContentAny));
  std::printf("| `ContentEmbed` | %zu |\n", sizeof(ycpp::ContentEmbed));
  std::printf("| `ContentFormat` | %zu |\n", sizeof(ycpp::ContentFormat));
  std::printf("| `Content` | %zu |\n", sizeof(ycpp::Content));
  std::printf("| `Item` | %zu |\n", sizeof(ycpp::Item));
  std::printf("| `Gc` | %zu |\n", sizeof(ycpp::Gc));
  std::printf("| `Struct` | %zu |\n", sizeof(ycpp::Struct));
  std::printf("| `MapChange` | %zu |\n", sizeof(ycpp::MapChange));
}

void print_intro() {
  std::printf("# ycpp vs Yrs, map workloads\n\n");
  std::printf("Median of %d runs; the clock (`std::chrono::steady_clock`) covers the workload only, "
              "encoding and JSON rendering happen after it stops.\n\n",
              repeats);
  std::printf("- **heap peak**: live bytes of every allocation the engine makes, measured the same "
              "way for both: `malloc_usable_size` over blocks seen by a `--wrap` on "
              "malloc/calloc/realloc/free/aligned_alloc/posix_memalign (that is how libyrs.a and "
              "libc allocate) plus the global `operator new`/`delete`, because libstdc++ is a "
              "shared library whose own allocator cannot be wrapped at link time. Peak over the "
              "runs, taken inside the timed repeats.\n\n");
}

}

int main(int argc, char** argv) {
  // `map_bench [workload] [repeats]`: naming one workload keeps a profiling run short.
  const std::string_view only = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
  if (argc > 2) {
    repeats = std::atoi(argv[2]);
  }
  print_intro();

  std::vector<std::size_t> selected;
  for (std::size_t index = 0; index < workloads.size(); ++index) {
    if (only.empty() || only == workloads[index].name) {
      selected.push_back(index);
    }
  }
  if (selected.empty()) {
    std::fprintf(stderr, "no workload named %s\n", argv[1]);
    return 2;
  }

  std::vector<Measurement> ycpp_results;
  std::vector<Measurement> yrs_results;
  ycpp_results.reserve(selected.size());
  yrs_results.reserve(selected.size());
  for (const std::size_t index : selected) {
    const Workload& work = workloads[index];
    ycpp_results.push_back(measure(bench::make_ycpp_doc, work.run));
#if BENCH_YRS
    yrs_results.push_back(measure(bench::make_yrs_doc, work.run));
#endif
  }

  std::printf("| workload | engine | median ms | encoded bytes | heap peak bytes |\n");
  std::printf("| --- | --- | --- | --- | --- |\n");
  for (std::size_t row = 0; row < selected.size(); ++row) {
    print_engine_row(workloads[selected[row]], "ycpp", ycpp_results[row]);
#if BENCH_YRS
    print_engine_row(workloads[selected[row]], "yrs", yrs_results[row]);
#endif
  }

  print_sizes();

  // `BENCH_DUMP_HEX=map_bench M1 1` prints the encoded bytes of each workload, for a byte-level
  // comparison against another implementation (see yjs_m1.mjs).
  if (std::getenv("BENCH_DUMP_HEX") != nullptr) {
    for (std::size_t row = 0; row < selected.size(); ++row) {
      const std::vector<byte>& bytes = ycpp_results[row].encoded;
      std::printf("\nhex %s %zu\n", workloads[selected[row]].name, bytes.size());
      for (const byte value : bytes) {
        std::printf("%02x", static_cast<unsigned>(value));
      }
      std::printf("\n");
    }
  }

#if BENCH_YRS
  std::printf("\nCross-check: the final JSON of each workload and the bytes it produced.\n\n");
  std::printf("| workload | final json | encoded bytes |\n| --- | --- | --- |\n");
  std::size_t mismatches = 0;
  for (std::size_t row = 0; row < selected.size(); ++row) {
    const bool same_json = ycpp_results[row].json == yrs_results[row].json;
    const bool same_bytes = ycpp_results[row].encoded == yrs_results[row].encoded;
    std::printf("| %s | %s | %s |\n", workloads[selected[row]].name, same_json ? "same" : "DIFFERENT",
                same_bytes ? "same" : "DIFFERENT");
    if (!same_json || !same_bytes) {
      ++mismatches;
    }
  }
  return mismatches == 0 ? 0 : 1;
#else
  std::printf("\nbench_yrs is disabled: configure with `-Dbenchmarks=true -Dbench_yrs=enabled` to "
              "run the Yrs comparison too.\n");
  return 0;
#endif
}
