// y-protocols/sync.js, with the outer message framing of y-websocket/src/y-websocket.js
#pragma once

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <vector>

#include "ycpp/encoding.hpp"
#include "ycpp/error.hpp"

namespace ycpp {

class Doc;

// The first varuint of every websocket frame. y-websocket routes a frame by it before y-protocols
// sees the rest.
enum class MessageType : std::uint64_t {
  sync = 0,
  awareness = 1,
  auth = 2,
  query_awareness = 3,
};

// The first varuint of a sync payload: what the peer is asked for, or what is sent.
enum class SyncMessageType : std::uint64_t {
  step1 = 0,
  step2 = 1,
  update = 2,
};

void write_sync_step1(Encoder& encoder, const Doc& doc);

// An empty state vector means the whole document. A malformed one fails before anything is written.
std::expected<void, Error> write_sync_step2(Encoder& encoder, const Doc& doc,
                                            std::span<const byte> state_vector = {});

void write_update(Encoder& encoder, std::span<const byte> update);

// The outer frame: the message type, then the payload bytes as they are. A sync payload is the
// sub-message its own writer framed (sub-type, then length-prefixed data); an awareness payload is a
// length-prefixed update, which write_awareness_message produces.
void write_message(Encoder& encoder, MessageType type, std::span<const byte> payload);

// type + length-prefixed update: the frame y-websocket sends for a set of awareness states.
void write_awareness_message(Encoder& encoder, std::span<const byte> update);

// Reads one sync sub-message, writing the reply a step1 asks for into `reply`, and applying a step2
// or an update to `doc`. `reply` stays empty for everything but a step1.
std::expected<SyncMessageType, Error> read_sync_message(Decoder& decoder, Encoder& reply, Doc& doc);

// A sync payload the way pycrdt's handle_sync_message takes it: the sub-type first, no outer frame.
// The reply is empty unless the message was a step1.
std::expected<std::pmr::vector<byte>, Error> handle_sync_message(std::span<const byte> message,
                                                                 Doc& doc);

// A whole websocket frame. The reply is a whole frame too, ready to send back, and empty when there
// is nothing to say. A frame that is not a sync message is another reader's business, so it returns
// an empty reply instead of an error.
std::expected<std::pmr::vector<byte>, Error> handle_message(std::span<const byte> frame, Doc& doc);

}
