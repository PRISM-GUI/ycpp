// y-protocols/sync.js and the framing of y-websocket/src/y-websocket.js
#include "ycpp/sync.hpp"

#include "ycpp/doc.hpp"
#include "ycpp/state_vector.hpp"

namespace ycpp {

void write_sync_step1(Encoder& encoder, const Doc&) {
  encoder.write_var_uint(static_cast<std::uint64_t>(SyncMessageType::step1));
}

std::expected<void, Error> write_sync_step2(Encoder& encoder, const Doc&,
                                            std::span<const byte>) {
  encoder.write_var_uint(static_cast<std::uint64_t>(SyncMessageType::step2));
  return {};
}

void write_update(Encoder& encoder, std::span<const byte>) {
  encoder.write_var_uint(static_cast<std::uint64_t>(SyncMessageType::update));
}

void write_message(Encoder& encoder, MessageType type, std::span<const byte> payload) {
  encoder.write_var_uint(static_cast<std::uint64_t>(type));
  encoder.write_raw(payload);
}

void write_awareness_message(Encoder& encoder, std::span<const byte> update) {
  encoder.write_var_uint(static_cast<std::uint64_t>(MessageType::awareness));
  encoder.write_var_uint8_array(update);
}

std::expected<SyncMessageType, Error> read_sync_message(Decoder&, Encoder&, Doc&) {
  return SyncMessageType::step1;
}

std::expected<std::pmr::vector<byte>, Error> handle_sync_message(std::span<const byte>, Doc& doc) {
  return std::pmr::vector<byte>(doc.memory());
}

std::expected<std::pmr::vector<byte>, Error> handle_message(std::span<const byte>, Doc& doc) {
  return std::pmr::vector<byte>(doc.memory());
}

}
