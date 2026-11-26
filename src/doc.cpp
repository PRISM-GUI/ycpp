// yjs/src/utils/Doc.js, with the apply path of yjs/src/utils/encoding.js applyUpdate
#include "ycpp/doc.hpp"

namespace ycpp {

void Connection::disconnect() {}

Doc::Doc(std::uint64_t client_id, std::pmr::memory_resource* memory)
    : client_id_(client_id), memory_(memory), store_(memory), observers_(memory) {}

std::expected<void, Error> Doc::apply_update(std::span<const byte>) {
  return {};
}

StateVector Doc::state_vector() const {
  return StateVector{};
}

std::vector<byte> Doc::encode_state_as_update(const StateVector&) const {
  return {};
}

std::string Doc::to_json(std::string_view) const {
  return {};
}

Connection Doc::on_update(UpdateHandler, void*) {
  return Connection{};
}

}
