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

// Every block carries its size in front of it: the compiler is free to call the unsized delete, so
// the size cannot be taken from the call, and a 16-byte header keeps malloc's alignment intact.
struct Block {
  std::size_t size;
  void* raw;
};

constexpr std::size_t header = sizeof(Block);
static_assert(header >= __STDCPP_DEFAULT_NEW_ALIGNMENT__,
              "the block header must keep the default new alignment");

void* allocate(std::size_t size, std::size_t alignment) {
  const std::size_t bytes = size == 0 ? 1 : size;
  const std::size_t slack = alignment > header ? alignment : 0;
  void* const raw = std::malloc(bytes + header + slack);
  if (raw == nullptr) {
    throw std::bad_alloc{};
  }
  const auto start = reinterpret_cast<std::uintptr_t>(raw) + header;
  const auto address = (start + alignment - 1) / alignment * alignment;
  auto* const block = reinterpret_cast<Block*>(address - header);
  block->size = bytes;
  block->raw = raw;
  live += bytes;
  if (live > peak) {
    peak = live;
  }
  return reinterpret_cast<void*>(address);
}

void release(void* pointer) noexcept {
  if (pointer == nullptr) {
    return;
  }
  auto* const block = reinterpret_cast<Block*>(static_cast<char*>(pointer) - header);
  live -= block->size;
  std::free(block->raw);
}

void reset_peak() { peak = live; }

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
void operator delete(void* pointer) noexcept { heap::release(pointer); }
void operator delete[](void* pointer) noexcept { heap::release(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { heap::release(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { heap::release(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { heap::release(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { heap::release(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept {
  heap::release(pointer);
}
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept {
  heap::release(pointer);
}

namespace {

using bench::Any;
using bench::byte;
using bench::EngineDoc;
using bench::MakeDoc;

// Overridable from the command line so a profiler run can take a single pass.
int repeats = 5;
constexpr std::size_t keys = 10000;

// yrs allocates through malloc, where a counting operator new cannot see it; glibc's mallinfo2
// can, sampled after every operation (which is why it runs outside the timed repeats).
std::size_t malloc_bytes() {
  const struct mallinfo2 info = mallinfo2();
  return static_cast<std::size_t>(info.uordblks) + static_cast<std::size_t>(info.hblkhd);
}

struct MemorySampler {
  std::size_t base = malloc_bytes();
  std::size_t peak = base;

  void tick() {
    const std::size_t used = malloc_bytes();
    if (used > peak) {
      peak = used;
    }
  }
};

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

using Run = Result (*)(MakeDoc make, MemorySampler* sample);

Result run_distinct_keys(MakeDoc make, MemorySampler* sample) {
  std::unique_ptr<EngineDoc> doc = make(1, true);
  for (std::size_t index = 0; index < keys; ++index) {
    doc->set(key_of(index), value_of(index));
    if (sample != nullptr) {
      sample->tick();
    }
  }
  return Result{std::move(doc), {}};
}

Result run_one_key(MakeDoc make, MemorySampler* sample) {
  std::unique_ptr<EngineDoc> doc = make(1, true);
  for (std::size_t index = 0; index < keys; ++index) {
    doc->set("k", value_of(index));
    if (sample != nullptr) {
      sample->tick();
    }
  }
  return Result{std::move(doc), {}};
}

Result run_many_clients(MakeDoc make, MemorySampler* sample) {
  std::vector<std::vector<byte>> updates;
  for (std::size_t peer = 0; peer < 100; ++peer) {
    std::unique_ptr<EngineDoc> source = make(100 + peer, true);
    for (std::size_t index = 0; index < 100; ++index) {
      source->set("peer" + std::to_string(peer) + "_" + key_of(index),
                  value_of(peer * 100 + index));
      if (sample != nullptr) {
        sample->tick();
      }
    }
    updates.push_back(source->encode_state());
  }
  std::unique_ptr<EngineDoc> merged = make(1, true);
  for (const std::vector<byte>& update : updates) {
    merged->apply(update);
    if (sample != nullptr) {
      sample->tick();
    }
  }
  return Result{std::move(merged), {}};
}

Result run_sync_stream(MakeDoc make, MemorySampler* sample) {
  std::unique_ptr<EngineDoc> source = make(2, true);
  std::unique_ptr<EngineDoc> target = make(1, true);
  std::vector<byte> seen = source->state_vector();
  for (std::size_t index = 0; index < keys; ++index) {
    source->set(key_of(index), value_of(index));
    target->apply(source->encode_state(seen));
    seen = source->state_vector();
    if (sample != nullptr) {
      sample->tick();
    }
  }
  return Result{std::move(target), {}};
}

Result run_full_state(MakeDoc make, MemorySampler* sample) {
  std::unique_ptr<EngineDoc> source = make(1, true);
  for (std::size_t index = 0; index < keys; ++index) {
    source->set(key_of(index), value_of(index));
    if (sample != nullptr) {
      sample->tick();
    }
  }
  const std::vector<byte> state = source->encode_state();
  std::unique_ptr<EngineDoc> copy = make(2, true);
  copy->apply(state);
  return Result{std::move(copy), {}};
}

Result run_state_diff(MakeDoc make, MemorySampler* sample) {
  std::unique_ptr<EngineDoc> server = make(1, true);
  std::unique_ptr<EngineDoc> peer = make(2, true);
  for (std::size_t index = 0; index < keys; ++index) {
    server->set(key_of(index), value_of(index));
    peer->set("peer_" + key_of(index), value_of(index + 1));
    if (sample != nullptr) {
      sample->tick();
    }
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

// `sampled_heap` is for the engine whose heap the counting operator new cannot see: its peak comes
// from a mallinfo2 sample after every operation of one extra, untimed run.
Measurement measure(MakeDoc make, Run run, bool sampled_heap) {
  std::vector<double> samples;
  samples.reserve(repeats);
  std::size_t heap_peak = 0;
  std::string json;
  std::vector<byte> encoded;
  for (int repeat = 0; repeat < repeats; ++repeat) {
    heap::reset_peak();
    const std::size_t before = heap::live;
    const auto start = std::chrono::steady_clock::now();
    Result result = run(make, nullptr);
    const auto stop = std::chrono::steady_clock::now();
    samples.push_back(std::chrono::duration<double, std::milli>(stop - start).count());
    if (!sampled_heap) {
      heap_peak = std::max(heap_peak, heap::peak - before);
    }
    if (repeat + 1 == repeats) {
      json = result.doc->json();
      encoded = result.produced.empty() ? result.doc->encode_state() : result.produced;
    }
  }
  if (sampled_heap) {
    MemorySampler sampler;
    const Result result = run(make, &sampler);
    heap_peak = sampler.peak - sampler.base;
  }
  return Measurement{median(std::move(samples)), heap_peak, std::move(json), std::move(encoded)};
}

void print_engine_row(const Workload& work, const char* engine, const char* method,
                      const Measurement& result) {
  std::printf("| %s %s | %s | %.3f | %zu | %zu (%s) |\n", work.name, work.detail, engine,
              result.milliseconds, result.encoded.size(), result.heap, method);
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
  std::printf("- **ycpp heap**: peak of a counting global `operator new`/`delete`, exact, max over "
              "the runs.\n");
  std::printf("- **yrs heap**: `mallinfo2()` (uordblks + hblkhd) sampled after every operation of "
              "one extra, untimed run: Rust allocates through malloc, where the counting operator "
              "cannot see it.\n\n");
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
    ycpp_results.push_back(measure(bench::make_ycpp_doc, work.run, false));
#if BENCH_YRS
    yrs_results.push_back(measure(bench::make_yrs_doc, work.run, true));
#endif
  }

  std::printf("| workload | engine | median ms | encoded bytes | heap peak bytes |\n");
  std::printf("| --- | --- | --- | --- | --- |\n");
  for (std::size_t row = 0; row < selected.size(); ++row) {
    print_engine_row(workloads[selected[row]], "ycpp", "new/delete", ycpp_results[row]);
#if BENCH_YRS
    print_engine_row(workloads[selected[row]], "yrs", "mallinfo2", yrs_results[row]);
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
