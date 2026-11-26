// The Yrs side of the benchmark: yffi, the C ABI of the y-crdt crate (libyrs.h), driven exactly
// like ycpp's API is.
#include "engine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libyrs.h>
}

namespace bench {
namespace {

using ycpp::AnyKind;

void fail(const char* what) {
  std::fprintf(stderr, "map_bench: %s\n", what);
  std::abort();
}

// yffi frees a transaction by committing it; there is no destroy call.
class Transaction {
public:
  explicit Transaction(YTransaction* handle) : handle_(handle) {
    if (handle_ == nullptr) {
      fail("yrs could not open a transaction");
    }
  }
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;
  ~Transaction() { commit(); }

  YTransaction* get() const { return handle_; }

  void commit() {
    if (handle_ != nullptr) {
      ytransaction_commit(handle_);
      handle_ = nullptr;
    }
  }

private:
  YTransaction* handle_ = nullptr;
};

std::vector<byte> take_binary(char* data, std::uint32_t length) {
  if (data == nullptr) {
    fail("yrs returned no bytes");
  }
  std::vector<byte> bytes(reinterpret_cast<const byte*>(data),
                          reinterpret_cast<const byte*>(data) + length);
  ybinary_destroy(data, length);
  return bytes;
}

YInput input_of(const Any& value, const std::string& text) {
  switch (value.kind()) {
    case AnyKind::boolean:
      return yinput_bool(value.as_bool() ? 1 : 0);
    case AnyKind::integer:
      // yrs keeps a Float as Number::Float, which lib0 writes as FLOAT32/FLOAT64 and never as the
      // INTEGER tag 125 that Yjs uses for a small whole number. yinput_long becomes Number::Int,
      // which reproduces Yjs's cascade (125, then FLOAT32, then FLOAT64).
      return yinput_long(static_cast<std::int64_t>(value.as_integer()));
    case AnyKind::real:
      return yinput_float(value.as_real());
    case AnyKind::string:
      return yinput_string(text.c_str());
    default:
      fail("the workloads only set integers, reals, strings and booleans");
      return yinput_null();
  }
}

class YrsDoc final : public EngineDoc {
public:
  YrsDoc(std::uint64_t client_id, bool gc) {
    YOptions options = yoptions();
    // Deterministic client ids: both engines then number their structs the same, so their
    // encodings can be compared byte for byte.
    options.id = client_id;
    options.flags = static_cast<std::uint8_t>(gc ? 0 : Y_SKIP_GC);
    doc_ = ydoc_new_with_options(options);
    if (doc_ == nullptr) {
      fail("yrs could not create a document");
    }
    map_ = ymap(doc_, "root");
  }

  YrsDoc(const YrsDoc&) = delete;
  YrsDoc& operator=(const YrsDoc&) = delete;

  ~YrsDoc() override { ydoc_destroy(doc_); }

  void set(std::string_view key, const Any& value) override {
    const std::string name(key);
    std::string text;
    if (value.kind() == AnyKind::string) {
      text = value.as_string();
    }
    const YInput input = input_of(value, text);
    Transaction txn(ydoc_write_transaction(doc_, 0, nullptr));
    ymap_insert(map_, txn.get(), name.c_str(), &input);
  }

  std::vector<byte> encode_state() const override { return diff(nullptr, 0); }

  std::vector<byte> encode_state(std::span<const byte> peer) const override {
    return diff(reinterpret_cast<const char*>(peer.data()),
                static_cast<std::uint32_t>(peer.size()));
  }

  std::vector<byte> state_vector() const override {
    Transaction txn(ydoc_read_transaction(doc_));
    std::uint32_t length = 0;
    char* data = ytransaction_state_vector_v1(txn.get(), &length);
    return take_binary(data, length);
  }

  void apply(std::span<const byte> update) override {
    Transaction txn(ydoc_write_transaction(doc_, 0, nullptr));
    const std::uint8_t code =
        ytransaction_apply(txn.get(), reinterpret_cast<const char*>(update.data()),
                           static_cast<std::uint32_t>(update.size()));
    if (code != 0) {
      fail("yrs rejected an update it should accept");
    }
  }

  std::string json() const override { return root_json(); }

private:
  // A null state pointer asks yffi for the whole state, which is encode_state().
  std::vector<byte> diff(const char* state, std::uint32_t length) const {
    Transaction txn(ydoc_read_transaction(doc_));
    std::uint32_t size = 0;
    char* data = ytransaction_state_diff_v1(txn.get(), state, length, &size);
    return take_binary(data, size);
  }

  std::string root_json() const {
    Transaction txn(ydoc_read_transaction(doc_));
    std::vector<std::pair<std::string, std::string>> entries;
    YMapIter* iterator = ymap_iter(map_, txn.get());
    while (YMapEntry* entry = ymap_iter_next(iterator)) {
      char* text = ymap_get_json(map_, txn.get(), entry->key);
      entries.emplace_back(entry->key, text == nullptr ? "null" : text);
      if (text != nullptr) {
        ystring_destroy(text);
      }
      ymap_entry_destroy(entry);
    }
    ymap_iter_destroy(iterator);
    std::sort(entries.begin(), entries.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    std::string json = "{";
    for (std::size_t index = 0; index < entries.size(); ++index) {
      if (index != 0) {
        json += ',';
      }
      json += ycpp::to_json_string(entries[index].first);
      json += ':';
      json += entries[index].second;
    }
    json += '}';
    return json;
  }

  YDoc* doc_ = nullptr;
  Branch* map_ = nullptr;
};

}

std::unique_ptr<EngineDoc> make_yrs_doc(std::uint64_t client_id, bool gc) {
  return std::make_unique<YrsDoc>(client_id, gc);
}

}
