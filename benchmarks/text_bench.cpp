// The text benchmark driver, the sibling of map_bench.cpp: one workload table run against every
// engine in text_engine.hpp. The workloads are crdt-benchmarks' B1.1-B1.4 and a smaller B2; the
// operations of each workload are drawn up before the clock starts, so both engines execute exactly
// the same sequence.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "heap_tracker.hpp"
#include "text_engine.hpp"
#include "ycpp/utf8.hpp"

namespace {

using bench::byte;
using bench::MakeTextDoc;
using bench::TextEngineDoc;

int repeats = 5;
constexpr std::uint32_t characters = 10000;

// A fixed stream of edits: the same op at the same index on both engines, and reproducible across
// runs so a profile sees the same work.
class Rng {
public:
  explicit Rng(std::uint64_t seed) : state_(seed == 0 ? 0x9e3779b97f4a7c15ULL : seed) {}

  std::uint32_t below(std::uint32_t bound) {
    state_ ^= state_ << 13;
    state_ ^= state_ >> 7;
    state_ ^= state_ << 17;
    return static_cast<std::uint32_t>(state_ % bound);
  }

private:
  std::uint64_t state_;
};

char letter(std::size_t index) { return static_cast<char>('a' + index % 26); }

struct Edit {
  std::uint32_t index = 0;
  std::uint32_t length = 0;
  std::string value;
};

std::vector<Edit> appends() {
  std::vector<Edit> edits;
  edits.reserve(characters);
  for (std::uint32_t index = 0; index < characters; ++index) {
    edits.push_back(Edit{index, 1, std::string(1, letter(index))});
  }
  return edits;
}

std::vector<Edit> random_inserts(std::uint64_t seed) {
  Rng rng(seed);
  std::vector<Edit> edits;
  edits.reserve(characters);
  for (std::uint32_t index = 0; index < characters; ++index) {
    edits.push_back(Edit{rng.below(index + 1), 1, std::string(1, letter(index))});
  }
  return edits;
}

// Random blocks of one to eight characters, until the text is empty.
std::vector<Edit> random_deletes(std::uint64_t seed) {
  Rng rng(seed);
  std::vector<Edit> edits;
  std::uint32_t length = characters;
  while (length > 0) {
    const std::uint32_t index = rng.below(length);
    const std::uint32_t remaining = length - index;
    const std::uint32_t want = 1 + rng.below(8);
    const std::uint32_t size = std::min(want, remaining);
    edits.push_back(Edit{index, size, {}});
    length -= size;
  }
  return edits;
}

// T1/T2: typing words outside ASCII. The table cycles so every insert is a real multi-byte string;
// positions are UTF-16 code units, so a 4-byte code point adds two of them.
const std::vector<std::string>& accent_and_cjk_words() {
  static const std::vector<std::string> words{"café", "naïve", "über", "Résumé", "漢字", "日本語"};
  return words;
}

const std::vector<std::string>& emoji_words() {
  static const std::vector<std::string> words{"😀", "🚀", "🎉", "🦀"};
  return words;
}

std::vector<Edit> word_appends(const std::vector<std::string>& words) {
  std::vector<Edit> edits;
  edits.reserve(characters);
  std::uint32_t index = 0;
  for (std::uint32_t step = 0; step < characters; ++step) {
    const std::string& word = words[step % words.size()];
    edits.push_back(Edit{index, 1, word});
    index += *ycpp::utf8::utf16_length(word);
  }
  return edits;
}

// T5: one CJK character (three bytes, one UTF-16 unit) at a random position of the text built so
// far, so most inserts split a multi-byte run.
std::vector<Edit> cjk_random_inserts(std::uint64_t seed) {
  static const char* const chars[] = {"漢", "字", "日"};
  Rng rng(seed);
  std::vector<Edit> edits;
  edits.reserve(characters);
  for (std::uint32_t step = 0; step < characters; ++step) {
    edits.push_back(Edit{rng.below(step + 1), 1, chars[step % 3]});
  }
  return edits;
}

std::string mixed_block(std::size_t bytes) {
  static const std::vector<std::string> parts{"ascii ", "café ", "漢字 ", "😀 ", "naïve ", "тест "};
  std::string block;
  block.reserve(bytes + 16);
  for (std::size_t step = 0; block.size() < bytes; ++step) {
    block += parts[step % parts.size()];
  }
  return block;
}

struct Result {
  std::unique_ptr<TextEngineDoc> doc;
  // The second document of B2, so the cross-check can compare both peers.
  std::unique_ptr<TextEngineDoc> peer;
  bool has_peer = false;
};

using Run = Result (*)(MakeTextDoc make);

Result run_append(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  for (const Edit& edit : appends()) {
    doc->insert(edit.index, edit.value);
  }
  return Result{std::move(doc), nullptr, false};
}

Result run_random_inserts(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  for (const Edit& edit : random_inserts(7)) {
    doc->insert(edit.index, edit.value);
  }
  return Result{std::move(doc), nullptr, false};
}

Result run_one_insert(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  std::string block;
  block.reserve(characters);
  for (std::uint32_t index = 0; index < characters; ++index) {
    block.push_back(letter(index));
  }
  doc->insert(0, block);
  return Result{std::move(doc), nullptr, false};
}

Result run_random_deletes(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  std::string block;
  block.reserve(characters);
  for (std::uint32_t index = 0; index < characters; ++index) {
    block.push_back(letter(index));
  }
  doc->insert(0, block);
  for (const Edit& edit : random_deletes(11)) {
    doc->erase(edit.index, edit.length);
  }
  return Result{std::move(doc), nullptr, false};
}

Result run_two_clients(MakeTextDoc make) {
  constexpr std::uint32_t each = characters / 2;
  const std::vector<Edit> first = random_inserts(13);
  const std::vector<Edit> second = random_inserts(17);
  std::unique_ptr<TextEngineDoc> left = make(1, true);
  std::unique_ptr<TextEngineDoc> right = make(2, true);
  for (std::uint32_t index = 0; index < each; ++index) {
    left->insert(first[index].index, first[index].value);
    right->insert(second[index].index, second[index].value);
  }
  left->apply(right->encode_state());
  right->apply(left->encode_state());
  return Result{std::move(left), std::move(right), true};
}

Result run_word_appends(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  for (const Edit& edit : word_appends(accent_and_cjk_words())) {
    doc->insert(edit.index, edit.value);
  }
  return Result{std::move(doc), nullptr, false};
}

Result run_emoji_appends(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  for (const Edit& edit : word_appends(emoji_words())) {
    doc->insert(edit.index, edit.value);
  }
  return Result{std::move(doc), nullptr, false};
}

// T3/T4: the paste's bytes and its update are built once, before the clock starts.
std::string paste_block;
std::vector<byte> large_text_update;

Result run_paste(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  doc->insert(0, paste_block);
  return Result{std::move(doc), nullptr, false};
}

Result run_large_apply(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  doc->apply(large_text_update);
  return Result{std::move(doc), nullptr, false};
}

Result run_cjk_random_inserts(MakeTextDoc make) {
  std::unique_ptr<TextEngineDoc> doc = make(1, true);
  for (const Edit& edit : cjk_random_inserts(19)) {
    doc->insert(edit.index, edit.value);
  }
  return Result{std::move(doc), nullptr, false};
}

struct Workload {
  const char* name;
  const char* detail;
  Run run;
};

constexpr std::array<Workload, 10> workloads{{
    {"B1.1", "10k chars appended one by one", run_append},
    {"B1.2", "10k chars inserted at random positions", run_random_inserts},
    {"B1.3", "one 10k-char string inserted at once", run_one_insert},
    {"B1.4", "random deletes until empty", run_random_deletes},
    {"B2", "two clients x 5k random inserts, synced both ways", run_two_clients},
    {"T1", "10k accent and CJK words appended one by one", run_word_appends},
    {"T2", "10k emoji appended one by one (surrogate pairs)", run_emoji_appends},
    {"T3", "one 1 MB mixed paste", run_paste},
    {"T4", "apply the update of a 1 MB paste", run_large_apply},
    {"T5", "10k CJK chars inserted at random positions", run_cjk_random_inserts},
}};

struct Measurement {
  double milliseconds = 0.0;
  std::size_t heap = 0;
  std::string text;
  std::string peer_text;
  bool has_peer = false;
  std::vector<byte> encoded;
};

double median(std::vector<double> samples) {
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

Measurement measure(MakeTextDoc make, Run run) {
  std::vector<double> samples;
  samples.reserve(repeats);
  std::size_t heap_peak = 0;
  std::string text;
  std::string peer_text;
  bool has_peer = false;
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
      text = result.doc->text();
      peer_text = result.peer == nullptr ? std::string{} : result.peer->text();
      has_peer = result.has_peer;
      encoded = result.doc->encode_state();
    }
  }
  return Measurement{median(std::move(samples)), heap_peak, std::move(text), std::move(peer_text),
                     has_peer, std::move(encoded)};
}

void print_engine_row(const Workload& work, const char* engine, const Measurement& result) {
  std::printf("| %s %s | %s | %.3f | %zu | %zu | %zu |\n", work.name, work.detail, engine,
              result.milliseconds, result.encoded.size(), result.heap, result.text.size());
}

void print_intro() {
  std::printf("# ycpp vs Yrs, text workloads (crdt-benchmarks B1-B2, T1-T5 non-ASCII)\n\n");
  std::printf("Median of %d runs; the clock (`std::chrono::steady_clock`) covers the workload only, "
              "encoding and the final string happen after it stops. Both engines run the same "
              "precomputed edit sequence, ASCII text, positions in UTF-16 code units (Yrs is "
              "created with `Y_OFFSET_UTF16`, ycpp counts UTF-16 natively).\n\n",
              repeats);
  std::printf("- **heap peak**: live bytes of every allocation the engine makes, measured the same "
              "way for both: `malloc_usable_size` over blocks seen by a `--wrap` on "
              "malloc/calloc/realloc/free/aligned_alloc/posix_memalign plus the global `operator "
              "new`/`delete` (see heap_tracker.cpp). Peak over the runs, taken inside the timed "
              "repeats.\n\n");
  std::printf("- **chars** is the byte length of the final text, which equals the character count "
              "only for the ASCII workloads. `BENCH_NO_YRS=1` measures ycpp alone, for profiling.\n\n");
}

}

int main(int argc, char** argv) {
  const std::string_view only = argc > 1 ? std::string_view{argv[1]} : std::string_view{};
  if (argc > 2) {
    repeats = std::atoi(argv[2]);
  }
  print_intro();
  paste_block = mixed_block(1u << 20);
  {
    std::unique_ptr<TextEngineDoc> source = bench::make_ycpp_text_doc(1, true);
    source->insert(0, paste_block);
    large_text_update = source->encode_state();
  }
#if BENCH_YRS
  const bool with_yrs = std::getenv("BENCH_NO_YRS") == nullptr;
#else
  [[maybe_unused]] constexpr bool with_yrs = false;
#endif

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
    ycpp_results.push_back(measure(bench::make_ycpp_text_doc, work.run));
#if BENCH_YRS
    if (with_yrs) {
      yrs_results.push_back(measure(bench::make_yrs_text_doc, work.run));
    }
#endif
  }

  std::printf("| workload | engine | median ms | encoded bytes | heap peak bytes | chars |\n");
  std::printf("| --- | --- | --- | --- | --- | --- |\n");
  for (std::size_t row = 0; row < selected.size(); ++row) {
    print_engine_row(workloads[selected[row]], "ycpp", ycpp_results[row]);
#if BENCH_YRS
    if (with_yrs) {
      print_engine_row(workloads[selected[row]], "yrs", yrs_results[row]);
    }
#endif
  }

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
  if (!with_yrs) {
    return 0;
  }
  std::printf("\nCross-check: the text each engine ends with, and the bytes it produced.\n\n");
  std::printf("| workload | text | length | both peers agree | encoded bytes |\n| --- | --- | --- | "
              "--- | --- |\n");
  std::size_t mismatches = 0;
  for (std::size_t row = 0; row < selected.size(); ++row) {
    const Measurement& ycpp = ycpp_results[row];
    const Measurement& yrs = yrs_results[row];
    const bool same_text = ycpp.text == yrs.text;
    const bool peers_agree =
        ycpp.has_peer && ycpp.text == ycpp.peer_text && yrs.has_peer && yrs.text == yrs.peer_text;
    const bool same_bytes = ycpp.encoded == yrs.encoded;
    std::printf("| %s | %s | %zu | %s | %s |\n", workloads[selected[row]].name,
                same_text ? "same" : "DIFFERENT", ycpp.text.size(),
                ycpp.has_peer ? (peers_agree ? "yes" : "NO") : "-",
                same_bytes ? "same" : "DIFFERENT");
    if (!same_text || (ycpp.has_peer && !peers_agree)) {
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
