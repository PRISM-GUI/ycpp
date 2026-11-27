// The text benchmarks' two engines behind one interface, the sibling of engine.hpp: a document with
// a single root text, positioned in UTF-16 code units on both sides, so a workload is the same code
// for ycpp and Yrs.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"

namespace bench {

using byte = ycpp::byte;

class TextEngineDoc {
public:
  TextEngineDoc() = default;
  TextEngineDoc(const TextEngineDoc&) = delete;
  TextEngineDoc& operator=(const TextEngineDoc&) = delete;
  virtual ~TextEngineDoc() = default;

  // One call is one transaction, exactly as an editor would type.
  virtual void insert(std::uint32_t index, std::string_view value) = 0;
  virtual void erase(std::uint32_t index, std::uint32_t length) = 0;
  // UTF-16 code units, the unit Yjs counts positions in.
  virtual std::uint32_t length() const = 0;
  virtual std::string text() const = 0;
  virtual std::vector<byte> encode_state() const = 0;
  virtual void apply(std::span<const byte> update) = 0;
};

using MakeTextDoc = std::unique_ptr<TextEngineDoc> (*)(std::uint64_t client_id, bool gc);

std::unique_ptr<TextEngineDoc> make_ycpp_text_doc(std::uint64_t client_id, bool gc);

#if BENCH_YRS
std::unique_ptr<TextEngineDoc> make_yrs_text_doc(std::uint64_t client_id, bool gc);
#endif

}
