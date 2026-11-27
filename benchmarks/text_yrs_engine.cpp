// The Yrs side of the text benchmark: yffi's YText, driven exactly like ycpp's API is. Yrs counts
// text positions in UTF-8 bytes unless Y_OFFSET_UTF16 is set, so the document is created with the
// Yjs unit; the workloads also stay ASCII, where both units agree.
#include "text_engine.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <libyrs.h>
}

namespace bench {
namespace {

void fail(const char* what) {
  std::fprintf(stderr, "text_bench: %s\n", what);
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

class YrsText final : public TextEngineDoc {
public:
  YrsText(std::uint64_t client_id, bool gc) {
    YOptions options = yoptions();
    options.id = client_id;
    options.flags = static_cast<std::uint8_t>(Y_OFFSET_UTF16 | (gc ? 0 : Y_SKIP_GC));
    doc_ = ydoc_new_with_options(options);
    if (doc_ == nullptr) {
      fail("yrs could not create a document");
    }
    text_ = ytext(doc_, "root");
  }

  YrsText(const YrsText&) = delete;
  YrsText& operator=(const YrsText&) = delete;

  ~YrsText() override { ydoc_destroy(doc_); }

  void insert(std::uint32_t index, std::string_view value) override {
    const std::string text(value);
    Transaction txn(ydoc_write_transaction(doc_, 0, nullptr));
    ytext_insert(text_, txn.get(), index, text.c_str(), nullptr);
  }

  void erase(std::uint32_t index, std::uint32_t length) override {
    Transaction txn(ydoc_write_transaction(doc_, 0, nullptr));
    ytext_remove_range(text_, txn.get(), index, length);
  }

  std::uint32_t length() const override {
    Transaction txn(ydoc_read_transaction(doc_));
    return ytext_len(text_, txn.get());
  }

  std::string text() const override {
    Transaction txn(ydoc_read_transaction(doc_));
    char* data = ytext_string(text_, txn.get());
    if (data == nullptr) {
      return {};
    }
    std::string result(data);
    ystring_destroy(data);
    return result;
  }

  std::vector<byte> encode_state() const override {
    Transaction txn(ydoc_read_transaction(doc_));
    std::uint32_t size = 0;
    char* data = ytransaction_state_diff_v1(txn.get(), nullptr, 0, &size);
    return take_binary(data, size);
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

private:
  YDoc* doc_ = nullptr;
  Branch* text_ = nullptr;
};

}

std::unique_ptr<TextEngineDoc> make_yrs_text_doc(std::uint64_t client_id, bool gc) {
  return std::make_unique<YrsText>(client_id, gc);
}

}
