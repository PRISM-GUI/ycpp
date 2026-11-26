// ycpp's side of the benchmark: the public API, wrapped so that a workload cannot tell the engines
// apart.
#include "engine.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/map.hpp"
#include "ycpp/state_vector.hpp"

namespace bench {
namespace {

using ycpp::Decoder;
using ycpp::Doc;
using ycpp::Encoder;
using ycpp::MapRef;
using ycpp::StateVector;

void fail(const char* what) {
  std::fprintf(stderr, "map_bench: %s\n", what);
  std::abort();
}

class YcppDoc final : public EngineDoc {
public:
  YcppDoc(std::uint64_t client_id, bool gc) : doc_(client_id, gc), map_(doc_.map("root")) {}

  void set(std::string_view key, const Any& value) override { (void)map_.set(key, value); }

  std::vector<byte> encode_state() const override { return doc_.encode_state_as_update(); }

  // The peer's state vector arrives as bytes, as it would over the wire, and is decoded here.
  std::vector<byte> encode_state(std::span<const byte> peer) const override {
    Decoder decoder(peer);
    const auto state = StateVector::decode(decoder);
    if (!state.has_value() || !decoder.done()) {
      fail("the peer state vector did not decode");
    }
    return doc_.encode_state_as_update(*state);
  }

  std::vector<byte> state_vector() const override {
    Encoder encoder;
    doc_.state_vector().encode(encoder);
    const std::span<const byte> bytes = encoder.bytes();
    return std::vector<byte>(bytes.begin(), bytes.end());
  }

  void apply(std::span<const byte> update) override {
    if (!doc_.apply_update(update).has_value()) {
      fail("ycpp rejected an update it produced itself");
    }
  }

  std::string json() const override { return doc_.to_json("root"); }

private:
  Doc doc_;
  MapRef map_;
};

}

std::unique_ptr<EngineDoc> make_ycpp_doc(std::uint64_t client_id, bool gc) {
  return std::make_unique<YcppDoc>(client_id, gc);
}

}
