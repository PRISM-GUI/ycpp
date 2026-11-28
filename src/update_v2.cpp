// yjs/src/utils/updates.js mergeUpdatesV2, encodeStateVectorFromUpdateV2, LazyStructWriter,
// convertUpdateFormat and yjs/src/utils/UpdateEncoder.js UpdateEncoderV2. The struct reader/writer
// itself is shared with v1 through src/update_shared.hpp.
#include "ycpp/update.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "ycpp/content.hpp"
#include "ycpp/item.hpp"

#include "update_shared.hpp"

namespace ycpp {

namespace {

using update_detail::max_clock;
using update_detail::read_struct_body;
using update_detail::write_delete_set;

bool is_skip(const Struct& value) { return std::holds_alternative<Skip>(value); }

std::uint64_t end_clock(const Struct& value) {
  return std::uint64_t{struct_clock(value)} + struct_length(value);
}

// GC.mergeWith: yjs merges two adjacent structs of the same kind. The merger's readers filter Skips
// out, so only GC+GC can merge here.
bool merge_adjacent(Struct& left, const Struct& right) {
  auto* left_gc = std::get_if<Gc>(&left);
  const auto* right_gc = std::get_if<Gc>(&right);
  if (left_gc == nullptr || right_gc == nullptr) {
    return false;
  }
  if (struct_client(left) != struct_client(right) || end_clock(left) != struct_clock(right)) {
    return false;
  }
  left_gc->len += right_gc->len;
  return true;
}

// lazyStructReaderGenerator: one struct at a time, so merging never holds a whole update as structs.
template <class Codec>
class StructReader {
public:
  static std::expected<StructReader, Error> create(std::span<const byte> data,
                                                   std::pmr::memory_resource* memory,
                                                   bool filter_skips) {
    auto codec = update_detail::make_update_decoder<Codec>(data, memory);
    if (!codec) {
      return std::unexpected(codec.error());
    }
    StructReader reader(std::move(*codec), memory, filter_skips);
    reader.struct_limit_ = update_detail::struct_limit_for(data.size());
    const auto blocks = reader.codec_.read_raw_var_uint();
    if (!blocks) {
      return std::unexpected(blocks.error());
    }
    reader.blocks_left_ = *blocks;
    auto first = reader.advance();
    if (!first) {
      return std::unexpected(first.error());
    }
    return reader;
  }

  bool current() const { return current_.has_value(); }
  Struct& value() { return *current_; }
  const Struct& value() const { return *current_; }

  std::expected<void, Error> advance() {
    do {
      auto next = next_struct();
      if (!next) {
        return std::unexpected(next.error());
      }
    } while (filter_skips_ && current_.has_value() && is_skip(*current_));
    return {};
  }

  std::expected<DeleteSet, Error> read_deletes() {
    return update_detail::read_delete_set(codec_);
  }

private:
  StructReader(Codec codec, std::pmr::memory_resource* memory, bool filter_skips)
      : codec_(std::move(codec)),
        keys_(memory),
        filter_skips_(filter_skips),
        subdocs_(std::numeric_limits<std::size_t>::max()) {
    // Converting and merging only re-encode a ContentDoc from its guid and options, so a document is
    // never delivered and never has to exist: no budget, and none is built.
    subdocs_.build = false;
  }

  std::expected<void, Error> next_struct() {
    while (structs_left_ == 0) {
      if (blocks_left_ == 0) {
        current_.reset();
        return {};
      }
      const auto count = codec_.read_raw_var_uint();
      if (!count) {
        return std::unexpected(count.error());
      }
      const auto client = codec_.read_client();
      if (!client) {
        return std::unexpected(client.error());
      }
      const auto clock = codec_.read_raw_var_uint();
      if (!clock) {
        return std::unexpected(clock.error());
      }
      if (*clock > max_clock) {
        return std::unexpected(Error::malformed);
      }
      --blocks_left_;
      structs_left_ = *count;
      client_ = *client;
      clock_ = static_cast<std::uint32_t>(*clock);
    }
    if (decoded_ >= struct_limit_) {
      return std::unexpected(Error::malformed);
    }
    ++decoded_;
    const auto info = codec_.read_info();
    if (!info) {
      return std::unexpected(Error::malformed);
    }
    auto value = read_struct_body(codec_, *info, client_, clock_, keys_, nullptr, &subdocs_);
    if (!value) {
      return std::unexpected(value.error());
    }
    const std::uint32_t length = struct_length(*value);
    if (length == 0 || std::uint64_t{clock_} + length > max_clock) {
      return std::unexpected(Error::malformed);
    }
    clock_ += length;
    --structs_left_;
    current_ = std::move(*value);
    return {};
  }

  Codec codec_;
  KeyPool keys_;
  bool filter_skips_ = false;
  std::uint64_t blocks_left_ = 0;
  std::uint64_t structs_left_ = 0;
  std::uint64_t client_ = 0;
  std::uint32_t clock_ = 0;
  std::uint64_t decoded_ = 0;
  std::uint64_t struct_limit_ = 0;
  update_detail::SubdocUnits subdocs_;
  std::optional<Struct> current_;
};

// LazyStructWriter: the structs of each client are buffered separately, then the fragment table is
// written first, so the reader knows how many structs each client block holds.
template <class Codec>
class LazyStructWriter {
public:
  explicit LazyStructWriter(Codec& codec) : codec_(codec), fragments_(codec.memory()) {}

  void write(const Struct& value, std::uint32_t offset) {
    const std::uint64_t client = struct_client(value);
    if (written_ > 0 && client_ != client) {
      flush();
    }
    if (written_ == 0) {
      client_ = client;
      codec_.write_client(client);
      codec_.write_raw_var_uint(struct_clock(value) + offset);
    }
    update_detail::write_struct(codec_, value, offset);
    ++written_;
  }

  void finish() {
    flush();
    codec_.write_raw_var_uint(fragments_.size());
    for (const Fragment& fragment : fragments_) {
      codec_.write_raw_var_uint(fragment.written);
      codec_.write_raw(fragment.bytes);
    }
  }

private:
  struct Fragment {
    std::size_t written = 0;
    std::pmr::vector<byte> bytes;
  };

  void flush() {
    if (written_ == 0) {
      return;
    }
    fragments_.push_back(Fragment{written_, codec_.take_rest()});
    written_ = 0;
  }

  Codec& codec_;
  std::uint64_t client_ = 0;
  std::size_t written_ = 0;
  std::pmr::vector<Fragment> fragments_;
};

// Content.splice for the right half of an item that another update already covers (sliceStruct).
std::expected<Struct, Error> slice_struct(const Struct& value, std::uint32_t diff,
                                          std::pmr::memory_resource* memory) {
  const ID id = struct_id(value);
  const std::uint32_t clock = static_cast<std::uint32_t>(id.clock + diff);
  if (const auto* gc = std::get_if<Gc>(&value)) {
    return Struct{Gc{ID{id.client, clock}, gc->len - diff}};
  }
  if (const auto* skip = std::get_if<Skip>(&value)) {
    return Struct{Skip{ID{id.client, clock}, skip->len - diff}};
  }
  const Item& item = std::get<Item>(value);
  Item right{};
  right.id = ID{id.client, clock};
  right.origin = ID{id.client, static_cast<std::uint32_t>(clock - 1)};
  right.right_origin = item.right_origin;
  right.parent = item.parent;
  right.parent_sub = item.parent_sub;
  right.content = content_suffix(item.content, diff, memory);
  right.deleted = item.deleted;
  return Struct{std::move(right)};
}

bool sorts_before(const Struct& lhs, const Struct& rhs) {
  if (struct_client(lhs) != struct_client(rhs)) {
    return struct_client(lhs) > struct_client(rhs);
  }
  if (struct_clock(lhs) != struct_clock(rhs)) {
    return struct_clock(lhs) < struct_clock(rhs);
  }
  const bool lhs_skip = is_skip(lhs);
  const bool rhs_skip = is_skip(rhs);
  if (lhs_skip == rhs_skip) {
    return false;
  }
  return !lhs_skip;
}

template <class Reader, class Codec>
std::expected<void, Error> write_converted(Reader& reader, Codec& codec) {
  LazyStructWriter<Codec> writer(codec);
  while (reader.current()) {
    writer.write(reader.value(), 0);
    auto advanced = reader.advance();
    if (!advanced) {
      return std::unexpected(advanced.error());
    }
  }
  writer.finish();
  auto deletes = reader.read_deletes();
  if (!deletes) {
    return std::unexpected(deletes.error());
  }
  write_delete_set(codec, *deletes);
  return {};
}

}

namespace {

template <class Decoder, class EncoderT>
std::expected<std::vector<byte>, Error> merge_updates_impl(
    std::span<const std::span<const byte>> updates, EncoderT& encoder) {
  if (updates.size() == 1) {
    return std::vector<byte>(updates[0].begin(), updates[0].end());
  }
  std::pmr::memory_resource* memory = std::pmr::new_delete_resource();
  std::pmr::vector<StructReader<Decoder>> readers(memory);
  readers.reserve(updates.size());
  for (const std::span<const byte> update : updates) {
    auto reader = StructReader<Decoder>::create(update, memory, true);
    if (!reader) {
      return std::unexpected(reader.error());
    }
    readers.push_back(std::move(*reader));
  }

  LazyStructWriter<EncoderT> writer(encoder);
  DeleteSet merged(memory);
  std::optional<Struct> curr_write;
  std::uint32_t offset = 0;

  // The readers own the key pools the structs name their parent with, so a reader stays alive until
  // the end even once it is exhausted; only this index is filtered while merging.
  std::pmr::vector<StructReader<Decoder>*> active(memory);
  active.reserve(readers.size());
  for (StructReader<Decoder>& reader : readers) {
    active.push_back(&reader);
  }

  while (true) {
    std::erase_if(active, [](const StructReader<Decoder>* reader) {
      return !reader->current();
    });
    if (active.empty()) {
      break;
    }
    std::stable_sort(active.begin(), active.end(),
                     [](const StructReader<Decoder>* lhs,
                        const StructReader<Decoder>* rhs) {
                       return sorts_before(lhs->value(), rhs->value());
                     });
    StructReader<Decoder>& decoder = *active.front();
    const std::uint64_t first_client = struct_client(decoder.value());

    if (curr_write.has_value()) {
      bool iterated = false;
      while (decoder.current() &&
             end_clock(decoder.value()) <= end_clock(*curr_write) &&
             struct_client(decoder.value()) >= struct_client(*curr_write)) {
        auto advanced = decoder.advance();
        if (!advanced) {
          return std::unexpected(advanced.error());
        }
        iterated = true;
      }
      if (!decoder.current() || struct_client(decoder.value()) != first_client ||
          (iterated && struct_clock(decoder.value()) > end_clock(*curr_write))) {
        continue;
      }
      if (first_client != struct_client(*curr_write)) {
        writer.write(*curr_write, offset);
        curr_write = std::optional<Struct>{std::move(decoder.value())};
        offset = 0;
        auto advanced = decoder.advance();
        if (!advanced) {
          return std::unexpected(advanced.error());
        }
      } else if (end_clock(*curr_write) < struct_clock(decoder.value())) {
        if (is_skip(*curr_write)) {
          std::get<Skip>(*curr_write).len =
              static_cast<std::uint32_t>(end_clock(decoder.value()) -
                                         struct_clock(*curr_write));
        } else {
          const std::uint32_t filler_clock = static_cast<std::uint32_t>(end_clock(*curr_write));
          writer.write(*curr_write, offset);
          const std::uint32_t diff = struct_clock(decoder.value()) - filler_clock;
          curr_write = std::optional<Struct>{
              Skip{ID{first_client, filler_clock}, diff}};
          offset = 0;
        }
      } else {
        const std::uint32_t diff =
            static_cast<std::uint32_t>(end_clock(*curr_write) - struct_clock(decoder.value()));
        if (diff > 0) {
          if (is_skip(*curr_write)) {
            std::get<Skip>(*curr_write).len -= diff;
          } else {
            auto sliced = slice_struct(decoder.value(), diff, memory);
            if (!sliced) {
              return std::unexpected(sliced.error());
            }
            decoder.value() = std::move(*sliced);
          }
        }
        if (!merge_adjacent(*curr_write, decoder.value())) {
          writer.write(*curr_write, offset);
          curr_write = std::optional<Struct>{std::move(decoder.value())};
          offset = 0;
          auto advanced = decoder.advance();
          if (!advanced) {
            return std::unexpected(advanced.error());
          }
        }
      }
    } else {
      curr_write = std::optional<Struct>{std::move(decoder.value())};
      offset = 0;
      auto advanced = decoder.advance();
      if (!advanced) {
        return std::unexpected(advanced.error());
      }
    }

    while (decoder.current() && struct_client(decoder.value()) == first_client &&
           struct_clock(decoder.value()) == end_clock(*curr_write) &&
           !is_skip(decoder.value())) {
      writer.write(*curr_write, offset);
      curr_write = std::optional<Struct>{std::move(decoder.value())};
      offset = 0;
      auto advanced = decoder.advance();
      if (!advanced) {
        return std::unexpected(advanced.error());
      }
    }
  }
  if (curr_write.has_value()) {
    writer.write(*curr_write, offset);
  }
  writer.finish();

  // readDeleteSet happens once every struct of a decoder is consumed: the delete set follows them.
  for (StructReader<Decoder>& reader : readers) {
    auto deletes = reader.read_deletes();
    if (!deletes) {
      return std::unexpected(deletes.error());
    }
    merged.merge(*deletes);
  }
  write_delete_set(encoder, merged);
  return encoder.finish();
}

template <class Decoder>
std::expected<std::vector<byte>, Error> encode_state_vector_from_update_impl(
    std::span<const byte> update) {
  std::pmr::memory_resource* memory = std::pmr::new_delete_resource();
  auto reader = StructReader<Decoder>::create(update, memory, false);
  if (!reader) {
    return std::unexpected(reader.error());
  }

  std::pmr::vector<std::pair<std::uint64_t, std::uint64_t>> entries(memory);
  if (reader->current()) {
    std::uint64_t current_client = struct_client(reader->value());
    bool stopped = struct_clock(reader->value()) != 0;
    std::uint64_t current_clock = stopped ? 0 : end_clock(reader->value());
    while (reader->current()) {
      const Struct& value = reader->value();
      if (current_client != struct_client(value)) {
        if (current_clock != 0) {
          // The size is written first, so the pairs wait until the walk is over.
          entries.emplace_back(current_client, current_clock);
        }
        current_client = struct_client(value);
        current_clock = 0;
        stopped = struct_clock(value) != 0;
      }
      if (is_skip(value)) {
        stopped = true;
      }
      if (!stopped) {
        current_clock = end_clock(value);
      }
      auto advanced = reader->advance();
      if (!advanced) {
        return std::unexpected(advanced.error());
      }
    }
    if (current_clock != 0) {
      entries.emplace_back(current_client, current_clock);
    }
  }

  Encoder encoder(memory);
  encoder.write_var_uint(entries.size());
  for (const auto& [client, clock] : entries) {
    encoder.write_var_uint(client);
    encoder.write_var_uint(clock);
  }
  return std::vector<byte>(encoder.bytes().begin(), encoder.bytes().end());
}

}  // namespace

std::expected<std::vector<byte>, Error> merge_updates_v2(
    std::span<const std::span<const byte>> updates) {
  UpdateEncoderV2 encoder;
  return merge_updates_impl<UpdateDecoderV2>(updates, encoder);
}

std::expected<std::vector<byte>, Error> merge_updates(
    std::span<const std::span<const byte>> updates) {
  Encoder rest;
  UpdateEncoderV1 encoder(rest);
  return merge_updates_impl<UpdateDecoderV1>(updates, encoder);
}

std::expected<std::vector<byte>, Error> encode_state_vector_from_update_v2(
    std::span<const byte> update) {
  return encode_state_vector_from_update_impl<UpdateDecoderV2>(update);
}

std::expected<std::vector<byte>, Error> encode_state_vector_from_update(
    std::span<const byte> update) {
  return encode_state_vector_from_update_impl<UpdateDecoderV1>(update);
}

std::expected<std::vector<byte>, Error> get_update(std::span<const byte> update,
                                                   std::span<const byte> state) {
  std::pmr::memory_resource* memory = std::pmr::new_delete_resource();
  // Yrs decodes the state vector first, so a malformed state is reported as such whatever the
  // update holds.
  Decoder source(state);
  std::expected<StateVector, Error> vector = StateVector::decode(source);
  if (!vector) {
    return std::unexpected(vector.error());
  }
  if (!source.done()) {
    return std::unexpected(Error::malformed);
  }
  std::expected<DecodedUpdate, Error> decoded = decode_update(update, memory);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }
  Encoder out(memory);
  write_state_as_update(out, decoded->store, decoded->deletes, *vector);
  return std::vector<byte>(out.bytes().begin(), out.bytes().end());
}

std::expected<std::vector<byte>, Error> convert_update_v1_to_v2(std::span<const byte> update) {
  std::pmr::memory_resource* memory = std::pmr::new_delete_resource();
  auto reader = StructReader<UpdateDecoderV1>::create(update, memory, false);
  if (!reader) {
    return std::unexpected(reader.error());
  }
  UpdateEncoderV2 encoder(memory);
  const auto written = write_converted(*reader, encoder);
  if (!written) {
    return std::unexpected(written.error());
  }
  return encoder.finish();
}

std::expected<std::vector<byte>, Error> convert_update_v2_to_v1(std::span<const byte> update) {
  std::pmr::memory_resource* memory = std::pmr::new_delete_resource();
  auto reader = StructReader<UpdateDecoderV2>::create(update, memory, false);
  if (!reader) {
    return std::unexpected(reader.error());
  }
  Encoder bytes(memory);
  UpdateEncoderV1 encoder(bytes);
  const auto written = write_converted(*reader, encoder);
  if (!written) {
    return std::unexpected(written.error());
  }
  return encoder.finish();
}

}
