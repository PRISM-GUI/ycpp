// ycpp's side of the text benchmark: the public TextRef API, one transaction per call.
#include "text_engine.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/doc.hpp"
#include "ycpp/text.hpp"

namespace bench {
namespace {

using ycpp::AnyMap;
using ycpp::Doc;
using ycpp::TextRef;

void fail(const char* what) {
  std::fprintf(stderr, "text_bench: %s\n", what);
  std::abort();
}

class YcppText final : public TextEngineDoc {
public:
  YcppText(std::uint64_t client_id, bool gc) : doc_(client_id, gc), text_(doc_.text("root")) {}

  void insert(std::uint32_t index, std::string_view value) override {
    if (!text_.insert(index, value).has_value()) {
      fail("ycpp rejected an insert");
    }
  }

  void erase(std::uint32_t index, std::uint32_t length) override {
    text_.erase(index, length);
  }

  std::uint32_t length() const override { return static_cast<std::uint32_t>(text_.length()); }

  std::string text() const override { return text_.to_string(); }

  std::vector<byte> encode_state() const override { return doc_.encode_state_as_update(); }

  void apply(std::span<const byte> update) override {
    if (!doc_.apply_update(update).has_value()) {
      fail("ycpp rejected an update it produced itself");
    }
  }

private:
  Doc doc_;
  TextRef text_;
};

}

std::unique_ptr<TextEngineDoc> make_ycpp_text_doc(std::uint64_t client_id, bool gc) {
  return std::make_unique<YcppText>(client_id, gc);
}

}
