// y-protocols/sync.js and the framing of y-websocket/src/y-websocket.js
#include "ycpp/sync.hpp"

#include "ycpp/doc.hpp"
#include "ycpp/state_vector.hpp"

namespace ycpp {

void write_sync_step1(Encoder& encoder, const Doc& doc) {
  Encoder state_vector(encoder.memory());
  doc.state_vector().encode(state_vector);
  encoder.write_var_uint(static_cast<std::uint64_t>(SyncMessageType::step1));
  encoder.write_var_uint8_array(state_vector.bytes());
}

std::expected<void, Error> write_sync_step2(Encoder& encoder, const Doc& doc,
                                            std::span<const byte> state_vector) {
  StateVector since(encoder.memory());
  if (!state_vector.empty()) {
    Decoder decoder(state_vector, encoder.memory());
    const std::expected<StateVector, Error> decoded = StateVector::decode(decoder);
    if (!decoded) {
      return std::unexpected(decoded.error());
    }
    since = std::move(*decoded);
  }
  Encoder update(encoder.memory());
  doc.encode_state_as_update(update, since);
  encoder.write_var_uint(static_cast<std::uint64_t>(SyncMessageType::step2));
  encoder.write_var_uint8_array(update.bytes());
  return {};
}

void write_update(Encoder& encoder, std::span<const byte> update) {
  encoder.write_var_uint(static_cast<std::uint64_t>(SyncMessageType::update));
  encoder.write_var_uint8_array(update);
}

void write_message(Encoder& encoder, MessageType type, std::span<const byte> payload) {
  encoder.write_var_uint(static_cast<std::uint64_t>(type));
  encoder.write_raw(payload);
}

void write_awareness_message(Encoder& encoder, std::span<const byte> update) {
  encoder.write_var_uint(static_cast<std::uint64_t>(MessageType::awareness));
  encoder.write_var_uint8_array(update);
}

namespace {

std::expected<SyncMessageType, Error> read_step1(Decoder& decoder, Encoder& reply, Doc& doc) {
  const std::expected<std::span<const byte>, Error> state_vector =
      decoder.read_var_uint8_array_view();
  if (!state_vector) {
    return std::unexpected(state_vector.error());
  }
  const std::expected<void, Error> written =
      write_sync_step2(reply, doc, *state_vector);
  if (!written) {
    reply.clear();
    return std::unexpected(written.error());
  }
  return SyncMessageType::step1;
}

std::expected<SyncMessageType, Error> read_applied(Decoder& decoder, Doc& doc,
                                                   SyncMessageType type) {
  const std::expected<std::span<const byte>, Error> update = decoder.read_var_uint8_array_view();
  if (!update) {
    return std::unexpected(update.error());
  }
  const std::expected<void, Error> applied = doc.apply_update(*update);
  if (!applied) {
    return std::unexpected(applied.error());
  }
  return type;
}

}

std::expected<SyncMessageType, Error> read_sync_message(Decoder& decoder, Encoder& reply, Doc& doc) {
  const std::expected<std::uint64_t, Error> type = decoder.read_var_uint();
  if (!type) {
    return std::unexpected(type.error());
  }
  switch (static_cast<SyncMessageType>(*type)) {
    case SyncMessageType::step1:
      return read_step1(decoder, reply, doc);
    case SyncMessageType::step2:
      return read_applied(decoder, doc, SyncMessageType::step2);
    case SyncMessageType::update:
      return read_applied(decoder, doc, SyncMessageType::update);
  }
  return std::unexpected(Error::malformed);
}

std::expected<std::pmr::vector<byte>, Error> handle_sync_message(std::span<const byte> message,
                                                                 Doc& doc) {
  Decoder decoder(message, doc.memory());
  Encoder reply(doc.memory());
  const std::expected<SyncMessageType, Error> type = read_sync_message(decoder, reply, doc);
  if (!type) {
    return std::unexpected(type.error());
  }
  std::pmr::vector<byte> reply_bytes(doc.memory());
  reply_bytes.assign(reply.bytes().begin(), reply.bytes().end());
  return reply_bytes;
}

std::expected<std::pmr::vector<byte>, Error> handle_message(std::span<const byte> frame, Doc& doc) {
  Decoder decoder(frame, doc.memory());
  const std::expected<std::uint64_t, Error> type = decoder.read_var_uint();
  if (!type) {
    return std::unexpected(type.error());
  }
  if (static_cast<MessageType>(*type) != MessageType::sync) {
    return std::pmr::vector<byte>(doc.memory());
  }
  const std::expected<std::pmr::vector<byte>, Error> reply = handle_sync_message(decoder.rest(), doc);
  if (!reply) {
    return std::unexpected(reply.error());
  }
  if (reply->empty()) {
    return reply;
  }
  // A frame in, a frame out: the caller hands the reply to the socket without wrapping it.
  Encoder framed(doc.memory());
  write_message(framed, MessageType::sync, *reply);
  std::pmr::vector<byte> bytes(doc.memory());
  bytes.assign(framed.bytes().begin(), framed.bytes().end());
  return bytes;
}

}
