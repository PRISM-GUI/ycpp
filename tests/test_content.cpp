// yjs/src/structs/ContentAny.js and Content.js
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <initializer_list>
#include <memory_resource>
#include <utility>

#include "ycpp/content.hpp"
#include "ycpp/utf8.hpp"

using namespace ycpp;

namespace {

std::pmr::vector<Any> values_of(std::initializer_list<std::int64_t> numbers) {
  std::pmr::vector<Any> values;
  for (const std::int64_t number : numbers) {
    values.push_back(Any{number});
  }
  return values;
}

std::int64_t integer_at(const ContentAny& values, std::size_t index) {
  return values[index].as_integer();
}

}

TEST_CASE("content any starts empty") {
  const ContentAny values;
  CHECK_EQ(values.size(), 0u);
  CHECK(values.empty());
  CHECK_EQ(content_length(Content{values}), 0u);
  CHECK_EQ(content_kind(Content{values}), ContentKind::any);
}

TEST_CASE("content any holds one value without a run") {
  const ContentAny values(values_of({7}));
  CHECK_EQ(values.size(), 1u);
  CHECK_FALSE(values.empty());
  CHECK_EQ(values.back().as_integer(), 7);
  CHECK_EQ(content_length(Content{values}), 1u);
}

TEST_CASE("content any holds a run in order") {
  const ContentAny values(values_of({1, 2, 3}));
  CHECK_EQ(values.size(), 3u);
  CHECK_EQ(integer_at(values, 0), 1);
  CHECK_EQ(integer_at(values, 1), 2);
  CHECK_EQ(integer_at(values, 2), 3);
  CHECK_EQ(values.back().as_integer(), 3);
  CHECK_EQ(content_length(Content{values}), 3u);
}

TEST_CASE("content any keeps a single structured value as one value") {
  AnyArray array{std::pmr::vector<Any>()};
  array.items.push_back(Any{5});
  std::pmr::vector<Any> values;
  values.push_back(Any{std::move(array)});
  const ContentAny held(std::move(values));
  CHECK_EQ(held.size(), 1u);
  CHECK_EQ(held.back().kind(), AnyKind::array);
  CHECK_EQ(held.back().as_array().items.size(), 1u);
}

TEST_CASE("content prefix and suffix cut a single value") {
  const Content content = ContentAny(values_of({4}));
  const Content empty_head = content_prefix(content, 0, std::pmr::new_delete_resource());
  REQUIRE(std::holds_alternative<ContentAny>(empty_head));
  CHECK_EQ(content_length(empty_head), 0u);

  const Content head = content_prefix(content, 1, std::pmr::new_delete_resource());
  REQUIRE(std::holds_alternative<ContentAny>(head));
  CHECK_EQ(content_length(head), 1u);
  CHECK_EQ(std::get<ContentAny>(head).back().as_integer(), 4);

  const Content tail = content_suffix(content, 1, std::pmr::new_delete_resource());
  REQUIRE(std::holds_alternative<ContentAny>(tail));
  CHECK_EQ(content_length(tail), 0u);
}

TEST_CASE("content prefix and suffix cut a run") {
  const Content content = ContentAny(values_of({1, 2, 3}));

  const Content head = content_prefix(content, 2, std::pmr::new_delete_resource());
  REQUIRE(std::holds_alternative<ContentAny>(head));
  const ContentAny& head_values = std::get<ContentAny>(head);
  CHECK_EQ(head_values.size(), 2u);
  CHECK_EQ(integer_at(head_values, 0), 1);
  CHECK_EQ(integer_at(head_values, 1), 2);

  const Content tail = content_suffix(content, 1, std::pmr::new_delete_resource());
  REQUIRE(std::holds_alternative<ContentAny>(tail));
  const ContentAny& tail_values = std::get<ContentAny>(tail);
  CHECK_EQ(tail_values.size(), 2u);
  CHECK_EQ(integer_at(tail_values, 0), 2);
  CHECK_EQ(integer_at(tail_values, 1), 3);

  CHECK_EQ(content_length(content_suffix(content, 3, std::pmr::new_delete_resource())), 0u);
  CHECK_EQ(content_length(content_prefix(content, 0, std::pmr::new_delete_resource())), 0u);
}

TEST_CASE("content any appends a value, a run and nothing") {
  ContentAny empty;
  ContentAny single(values_of({1}));
  ContentAny run(values_of({2, 3}));

  empty.append(ContentAny(values_of({9})), std::pmr::new_delete_resource());
  CHECK_EQ(empty.size(), 1u);
  CHECK_EQ(empty.back().as_integer(), 9);

  empty.append(ContentAny(values_of({10, 11})), std::pmr::new_delete_resource());
  CHECK_EQ(empty.size(), 3u);
  CHECK_EQ(integer_at(empty, 0), 9);
  CHECK_EQ(integer_at(empty, 1), 10);
  CHECK_EQ(integer_at(empty, 2), 11);

  single.append(ContentAny(values_of({4})), std::pmr::new_delete_resource());
  CHECK_EQ(single.size(), 2u);
  CHECK_EQ(integer_at(single, 0), 1);
  CHECK_EQ(integer_at(single, 1), 4);

  run.append(ContentAny(), std::pmr::new_delete_resource());
  CHECK_EQ(run.size(), 2u);
  CHECK_EQ(integer_at(run, 0), 2);
  CHECK_EQ(integer_at(run, 1), 3);

  ContentAny also_empty;
  also_empty.append(ContentAny(), std::pmr::new_delete_resource());
  CHECK(also_empty.empty());

  ContentAny grown;
  for (int value = 0; value < 100; ++value) {
    grown.append(ContentAny(values_of({value})), std::pmr::new_delete_resource());
  }
  REQUIRE_EQ(grown.size(), 100u);
  for (int value = 0; value < 100; ++value) {
    CHECK_EQ(integer_at(grown, static_cast<std::size_t>(value)), value);
  }
}

TEST_CASE("content any reserves room for a merge") {
  ContentAny values(values_of({1}));
  values.reserve(100, std::pmr::new_delete_resource());
  CHECK_GE(values.capacity(), 100u);
  CHECK_EQ(values.size(), 1u);
  values.append(ContentAny(values_of({2, 3})), std::pmr::new_delete_resource());
  CHECK_EQ(values.size(), 3u);
  CHECK_EQ(integer_at(values, 0), 1);
  CHECK_EQ(integer_at(values, 2), 3);
}

namespace {

std::string string_content_text(const Content& content) {
  return std::string(std::get<ContentString>(content).text);
}

}

// Yjs counts text in UTF-16 units and repairs a split that lands between the halves of a surrogate
// pair with U+FFFD on both sides (ContentString.splice). The cut must never land inside a UTF-8
// sequence, and must agree with utf16_length for every unit index.
TEST_CASE("string splits land on code unit boundaries") {
  const std::string mixed = "a\xC3\xA9\xF0\x9F\x98\x80" "b";  // a, e-acute, emoji, b: 8 bytes, 5 units
  const Content content = Content{ContentString{std::pmr::string(mixed), 5}};
  const auto head = [&](std::uint32_t units) {
    return string_content_text(content_prefix(content, units, std::pmr::new_delete_resource()));
  };
  const auto tail = [&](std::uint32_t units) {
    return string_content_text(content_suffix(content, units, std::pmr::new_delete_resource()));
  };

  CHECK_EQ(head(0), "");
  CHECK_EQ(head(1), "a");
  CHECK_EQ(head(2), "a\xC3\xA9");
  CHECK_EQ(head(3), "a\xC3\xA9\xEF\xBF\xBD");  // inside the surrogate pair
  CHECK_EQ(head(4), "a\xC3\xA9\xF0\x9F\x98\x80");
  CHECK_EQ(head(5), mixed);

  CHECK_EQ(tail(0), mixed);
  CHECK_EQ(tail(1), "\xC3\xA9\xF0\x9F\x98\x80" "b");
  CHECK_EQ(tail(2), "\xF0\x9F\x98\x80" "b");
  CHECK_EQ(tail(3), "\xEF\xBF\xBD" "b");  // inside the surrogate pair
  CHECK_EQ(tail(4), "b");
  CHECK_EQ(tail(5), "");
}

TEST_CASE("string splits count the same units as the utf8 helper") {
  const std::string mixed =
      "ascii \xC3\xA9\xC3\xA8 \xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x98\x80\xF0\x9F\x91\x8D tail";
  const std::uint32_t units = utf8::utf16_length(mixed).value_or(0);
  REQUIRE(units > 0);
  const Content content = Content{ContentString{std::pmr::string(mixed), units}};
  for (std::uint32_t cut = 0; cut <= units; ++cut) {
    const std::string head = string_content_text(content_prefix(content, cut, std::pmr::new_delete_resource()));
    CHECK_EQ(utf8::utf16_length(head).value_or(999), cut);
    CHECK(utf8::is_valid(head));
  }
}
