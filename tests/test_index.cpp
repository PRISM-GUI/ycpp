// yjs/src/types/AbstractType.js (parent._map) and the YATA sets of yjs/src/structs/Item.js integrate
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "ycpp/index.hpp"

using namespace ycpp;

TEST_CASE("key pool interns one copy of a key") {
  KeyPool pool;
  const std::uint32_t first = pool.intern_slot("alpha");
  const std::uint32_t second = pool.intern_slot("alpha");
  CHECK_EQ(first, second);
  CHECK_EQ(pool.size(), 1u);
  CHECK_EQ(pool.text(first), "alpha");
  CHECK_EQ(pool.intern_slot(hash_text("alpha"), "alpha"), first);
  CHECK_EQ(pool.find_slot(hash_text("alpha"), "alpha").value(), first);
  CHECK_EQ(pool.find("alpha").value(), first);
  CHECK_EQ(pool.intern("alpha"), "alpha");
  CHECK_EQ(pool.size(), 1u);
}

TEST_CASE("key pool finds only the keys it holds") {
  KeyPool pool;
  pool.intern("present");
  CHECK(pool.find("present").has_value());
  CHECK_FALSE(pool.find("absent").has_value());
  CHECK_FALSE(pool.find("presen").has_value());
  CHECK_FALSE(pool.find("presentt").has_value());
  CHECK_FALSE(pool.find("").has_value());
}

TEST_CASE("key pool holds an empty key") {
  KeyPool pool;
  const std::uint32_t slot = pool.intern_slot("");
  CHECK_EQ(pool.text(slot), "");
  CHECK_EQ(pool.find("").value(), slot);
  CHECK_EQ(pool.size(), 1u);
}

TEST_CASE("key pool keeps interned views valid as it grows") {
  KeyPool pool;
  const std::string_view first = pool.intern("first");
  for (int index = 0; index < 1000; ++index) {
    pool.intern("key" + std::to_string(index));
  }
  CHECK_EQ(first, "first");
  CHECK_EQ(pool.text(pool.find("key999").value()), "key999");
}

TEST_CASE("moving a key pool keeps its interned views") {
  KeyPool first;
  const std::string_view view = first.intern("before-move");
  KeyPool second = std::move(first);
  CHECK_EQ(view, "before-move");
  CHECK_EQ(second.text(second.find("before-move").value()), "before-move");
}

TEST_CASE("key index points at pooled keys") {
  KeyPool pool;
  KeyIndex index(&pool);
  index.assign("a", ID{1, 2});

  const ID* found = index.find("a");
  REQUIRE(found != nullptr);
  CHECK_EQ(found->client, 1u);
  CHECK_EQ(found->clock, 2u);
  CHECK(index.find("b") == nullptr);

  const KeyIndex::Entry* entry = index.entry("a");
  REQUIRE(entry != nullptr);
  CHECK_EQ(entry->id.client, 1u);
  CHECK_EQ(index.key(*entry), "a");
  CHECK_EQ(index.size(), 1u);

  index.assign("a", ID{3, 4});
  CHECK_EQ(index.size(), 1u);
  CHECK_EQ(index.find("a")->client, 3u);
  CHECK_EQ(index.find("a")->clock, 4u);
  CHECK_EQ(index.key(*index.entry("a")), "a");

  index.clear();
  CHECK(index.empty());
  CHECK(index.find("a") == nullptr);
}

TEST_CASE("key index keeps every assignment through growth") {
  KeyPool pool;
  KeyIndex index(&pool);
  constexpr int count = 2000;
  for (int value = 0; value < count; ++value) {
    index.assign("k" + std::to_string(value), ID{static_cast<std::uint64_t>(value) + 1, 0});
  }
  CHECK_EQ(index.size(), static_cast<std::size_t>(count));
  for (int value = 0; value < count; ++value) {
    const ID* found = index.find("k" + std::to_string(value));
    REQUIRE(found != nullptr);
    CHECK_EQ(found->client, static_cast<std::uint64_t>(value) + 1);
  }
}

TEST_CASE("key index shares a key with the pool") {
  KeyPool pool;
  KeyIndex index(&pool);
  index.assign("shared", ID{1, 0});
  index.assign("other", ID{2, 0});
  CHECK_EQ(pool.size(), 2u);
  CHECK_EQ(index.key(index.entries()[0]), "shared");
  CHECK_EQ(index.key(index.entries()[1]), "other");
}
