// y-protocols/sync.js, with the outer framing of y-websocket/src/y-websocket.js. The byte fixtures
// come from tests/differential/gen_protocol.mjs; the JS reference has no sync tests of its own.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/encoding.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
#include "ycpp/state_vector.hpp"
#include "ycpp/sync.hpp"

using namespace ycpp;

namespace {

std::string read_fixture(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  REQUIRE_MESSAGE(file != nullptr, "cannot open " << path);
  std::string text;
  char chunk[4096];
  std::size_t read = 0;
  while ((read = std::fread(chunk, 1, sizeof(chunk), file)) != 0) {
    text.append(chunk, read);
  }
  std::fclose(file);
  return text;
}

std::vector<byte> unhex(std::string_view text) {
  auto digit = [](char value) -> std::uint8_t {
    if (value >= '0' && value <= '9') {
      return static_cast<std::uint8_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
      return static_cast<std::uint8_t>(value - 'a' + 10);
    }
    return 0;
  };
  std::vector<byte> bytes;
  for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
    bytes.push_back(static_cast<byte>(digit(text[index]) * 16 + digit(text[index + 1])));
  }
  return bytes;
}

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
}

const Any& field(const Any& value, std::string_view key) {
  for (const auto& entry : value.as_map().entries) {
    if (entry.first == key) {
      return entry.second;
    }
  }
  REQUIRE_MESSAGE(false, "missing field " << key);
  return value;
}

std::vector<byte> bytes_of(const Any& value, std::string_view key) {
  return unhex(field(value, key).as_string());
}

Any fixture() {
  const std::expected<Any, Error> parsed =
      parse_json(read_fixture(std::string(TEST_FIXTURE_DIR) + "/protocol.json"));
  REQUIRE(parsed.has_value());
  return *parsed;
}

// The v1 update a sync payload carries, whatever its sub-type: the framing is what the tests under
// test check, so the payload is pulled out the plain way here.
std::span<const byte> update_payload(std::span<const byte> message) {
  Decoder decoder(message);
  REQUIRE(decoder.read_var_uint().has_value());
  const std::expected<std::span<const byte>, Error> update = decoder.read_var_uint8_array_view();
  REQUIRE(update.has_value());
  return *update;
}

void require_same_document(const Doc& left, const Doc& right) {
  REQUIRE(left.to_json("root") == right.to_json("root"));
}

}

TEST_CASE("the reference step1 asks for the whole document") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc doc(1001);
  REQUIRE(doc.apply_update(update_payload(bytes_of(map, "update"))).has_value());

  Encoder encoder;
  write_sync_step1(encoder, doc);
  CHECK(hex_of(encoder.bytes()) == std::string(field(map, "step1").as_string()));
  Encoder state_vector;
  doc.state_vector().encode(state_vector);
  CHECK(hex_of(state_vector.bytes()) == std::string(field(map, "state_vector").as_string()));

  Encoder framed;
  write_message(framed, MessageType::sync, encoder.bytes());
  CHECK(hex_of(framed.bytes()) == std::string(field(map, "sync_frame").as_string()));
}

TEST_CASE("a step2 and an update carry the document's state") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc doc(1001);
  REQUIRE(doc.apply_update(update_payload(bytes_of(map, "update"))).has_value());

  Encoder step2;
  REQUIRE(write_sync_step2(step2, doc).has_value());
  CHECK(hex_of(step2.bytes()) == std::string(field(map, "step2").as_string()));

  const std::vector<byte> update = doc.encode_state_as_update();
  Encoder encoded_update;
  write_update(encoded_update, update);
  CHECK(hex_of(encoded_update.bytes()) == std::string(field(map, "update").as_string()));

  Encoder framed;
  write_message(framed, MessageType::sync, encoded_update.bytes());
  CHECK(hex_of(framed.bytes()) == std::string(field(map, "update_frame").as_string()));
}

TEST_CASE("a step2 since a state vector only carries the rest") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");
  const Any& partial = field(fixture_json, "step2_since_partial");

  Doc doc(1001);
  REQUIRE(doc.apply_update(update_payload(bytes_of(map, "update"))).has_value());

  const std::vector<byte> state_vector = bytes_of(partial, "state_vector");
  Encoder encoder;
  REQUIRE(write_sync_step2(encoder, doc, state_vector).has_value());
  CHECK(hex_of(encoder.bytes()) == std::string(field(partial, "step2").as_string()));

  // A state vector that does not decode is refused before anything is written.
  const std::vector<byte> malformed{0xff, 0xff};
  Encoder refused;
  const std::expected<void, Error> encoded = write_sync_step2(refused, doc, malformed);
  CHECK_FALSE(encoded.has_value());
  CHECK(refused.size() == 0);
}

TEST_CASE("a step1 reader replies with a step2") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc doc(1001);
  REQUIRE(doc.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  // The fixture's step1 carries the state vector of the map alone, so one more local value is the
  // whole difference the reply has to carry.
  REQUIRE(doc.map("root").set("after", Any{"the snapshot"}));

  const std::vector<byte> message = bytes_of(map, "step1");
  Decoder decoder(message);
  Encoder reply;
  const std::expected<SyncMessageType, Error> type = read_sync_message(decoder, reply, doc);
  REQUIRE(type.has_value());
  CHECK(*type == SyncMessageType::step1);
  REQUIRE_FALSE(reply.bytes().empty());

  Doc peer(2002);
  REQUIRE(peer.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  REQUIRE(handle_sync_message(reply.bytes(), peer).has_value());
  require_same_document(doc, peer);
}

TEST_CASE("a step2 or an update reader applies the document") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc reference(1001);
  REQUIRE(reference.apply_update(update_payload(bytes_of(map, "update"))).has_value());

  for (const char* key : {"step2", "update"}) {
    Doc doc(2002);
    const std::vector<byte> message = bytes_of(map, key);
    Decoder decoder(message);
    Encoder reply;
    const std::expected<SyncMessageType, Error> type = read_sync_message(decoder, reply, doc);
    REQUIRE_MESSAGE(type.has_value(), key);
    CHECK(*type == (std::string_view(key) == "step2" ? SyncMessageType::step2
                                                     : SyncMessageType::update));
    CHECK(reply.size() == 0);
    require_same_document(reference, doc);
  }
}

TEST_CASE("handle_sync_message takes the payload without the outer frame") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc source(1001);
  REQUIRE(source.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  REQUIRE(source.map("root").set("after", Any{"the snapshot"}));

  const std::vector<byte> step1 = bytes_of(map, "step1");
  const std::expected<std::pmr::vector<byte>, Error> reply = handle_sync_message(step1, source);
  REQUIRE(reply.has_value());
  REQUIRE_FALSE(reply->empty());

  Doc asked(2002);
  REQUIRE(asked.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  REQUIRE(handle_sync_message(*reply, asked).has_value());
  require_same_document(source, asked);

  // A step2 carries the whole document, so a fresh document ends up with the map alone.
  Doc fresh(2002);
  const std::expected<std::pmr::vector<byte>, Error> none =
      handle_sync_message(bytes_of(map, "step2"), fresh);
  REQUIRE(none.has_value());
  CHECK(none->empty());
  Doc baseline(3003);
  REQUIRE(baseline.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  require_same_document(baseline, fresh);
}

TEST_CASE("handle_message reads the outer frame") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc source(1001);
  REQUIRE(source.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  REQUIRE(source.map("root").set("after", Any{"the snapshot"}));

  const std::expected<std::pmr::vector<byte>, Error> reply =
      handle_message(bytes_of(map, "sync_frame"), source);
  REQUIRE(reply.has_value());
  REQUIRE_FALSE(reply->empty());

  Doc asked(2002);
  REQUIRE(asked.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  REQUIRE(handle_message(*reply, asked).has_value());
  require_same_document(source, asked);

  Doc fresh(2002);
  const std::expected<std::pmr::vector<byte>, Error> applied =
      handle_message(bytes_of(map, "update_frame"), fresh);
  REQUIRE(applied.has_value());
  CHECK(applied->empty());
  Doc baseline(3003);
  REQUIRE(baseline.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  require_same_document(baseline, fresh);
}

TEST_CASE("the reply to a step1 frame is a frame of its own") {
  const Any fixture_json = fixture();
  const Any& map = field(fixture_json, "map");

  Doc source(1001);
  REQUIRE(source.apply_update(update_payload(bytes_of(map, "update"))).has_value());
  REQUIRE(source.map("root").set("after", Any{"the snapshot"}));

  Doc asker(2002);
  Encoder asking;
  write_sync_step1(asking, asker);
  Encoder frame;
  write_message(frame, MessageType::sync, asking.bytes());

  const std::expected<std::pmr::vector<byte>, Error> reply = handle_message(frame.bytes(), source);
  REQUIRE(reply.has_value());
  REQUIRE_FALSE(reply->empty());

  // Nothing has to wrap it: the reply is the frame to send back.
  const std::expected<std::pmr::vector<byte>, Error> applied = handle_message(*reply, asker);
  REQUIRE(applied.has_value());
  CHECK(applied->empty());
  require_same_document(source, asker);
}

TEST_CASE("a frame from another protocol is left to its reader") {
  const Any fixture_json = fixture();
  const std::vector<byte> frame =
      bytes_of(field(fixture_json, "awareness"), "encoded_all_frame");

  Doc doc(2002);
  const std::expected<std::pmr::vector<byte>, Error> reply = handle_message(frame, doc);
  REQUIRE(reply.has_value());
  CHECK(reply->empty());
  CHECK(doc.root_names().empty());
}

TEST_CASE("a malformed message is an error, not a crash") {
  Doc doc(2002);

  {
    Decoder decoder;
    Encoder reply;
    CHECK_FALSE(read_sync_message(decoder, reply, doc).has_value());
  }

  {
    Encoder encoder;
    encoder.write_var_uint(7);
    Decoder decoder(encoder.bytes());
    Encoder reply;
    const std::expected<SyncMessageType, Error> type = read_sync_message(decoder, reply, doc);
    REQUIRE_FALSE(type.has_value());
    CHECK(type.error() == Error::malformed);
    CHECK(reply.size() == 0);
  }

  {
    // A length that promises far more than the buffer holds must not be trusted.
    Encoder encoder;
    encoder.write_var_uint(0);
    encoder.write_var_uint(std::uint64_t{1} << 34);
    Decoder decoder(encoder.bytes());
    Encoder reply;
    CHECK_FALSE(read_sync_message(decoder, reply, doc).has_value());
    CHECK(reply.size() == 0);
  }

  {
    Encoder encoder;
    encoder.write_var_uint(1);
    encoder.write_var_uint(3);
    encoder.write_var_uint(0);
    Decoder decoder(encoder.bytes());
    Encoder reply;
    CHECK_FALSE(read_sync_message(decoder, reply, doc).has_value());
  }

  {
    const std::vector<byte> frame{0, 2, 3, 0xff, 0xff, 0xff};
    const std::expected<std::pmr::vector<byte>, Error> reply = handle_message(frame, doc);
    CHECK_FALSE(reply.has_value());
  }

  CHECK(doc.root_names().empty());
}

TEST_CASE("two peers converge through the sync helpers") {
  Doc left(10);
  Doc right(11);
  REQUIRE(left.map("root").set("x", Any{1}));

  // The handshake: the right asks with its state vector, the left answers with the difference.
  Encoder asking;
  write_sync_step1(asking, right);
  const std::expected<std::pmr::vector<byte>, Error> answer =
      handle_sync_message(asking.bytes(), left);
  REQUIRE(answer.has_value());
  REQUIRE_FALSE(answer->empty());
  const std::expected<std::pmr::vector<byte>, Error> applied =
      handle_sync_message(*answer, right);
  REQUIRE(applied.has_value());
  CHECK(applied->empty());
  require_same_document(left, right);

  // Then each local change travels as its own update message.
  REQUIRE(left.map("root").set("y", Any{"two"}));
  Encoder from_left;
  write_update(from_left, left.encode_state_as_update());
  const std::expected<std::pmr::vector<byte>, Error> left_reply =
      handle_sync_message(from_left.bytes(), right);
  REQUIRE(left_reply.has_value());
  CHECK(left_reply->empty());
  require_same_document(left, right);

  REQUIRE(right.map("root").set("z", Any{3}));
  Encoder from_right;
  write_update(from_right, right.encode_state_as_update());
  const std::expected<std::pmr::vector<byte>, Error> right_reply =
      handle_sync_message(from_right.bytes(), left);
  REQUIRE(right_reply.has_value());
  CHECK(right_reply->empty());
  require_same_document(left, right);

  // A whole frame reaches the same reader through handle_message.
  REQUIRE(right.map("root").set("w", Any{4}));
  Encoder update;
  write_update(update, right.encode_state_as_update());
  Encoder frame;
  write_message(frame, MessageType::sync, update.bytes());
  Doc third(12);
  const std::expected<std::pmr::vector<byte>, Error> third_reply =
      handle_message(frame.bytes(), third);
  REQUIRE(third_reply.has_value());
  require_same_document(right, third);
}
