// yjs/src/types/YXml{Fragment,Element,Text,Hook}.js and yjs/src/utils/YXmlEvent.js, with the Xml
// cases of yjs tests/y-xml.tests.js. tests/differential/gen_xml.mjs produces the scripted sessions
// replayed at the end, byte for byte against Yjs.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ycpp/any.hpp"
#include "ycpp/content.hpp"
#include "ycpp/doc.hpp"
#include "ycpp/json.hpp"
#include "ycpp/map.hpp"
#include "ycpp/xml.hpp"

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

std::string hex_of(std::span<const byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text;
  for (const byte value : bytes) {
    text.push_back(digits[value >> 4]);
    text.push_back(digits[value & 0x0f]);
  }
  return text;
}

std::string hex_of(const std::vector<byte>& bytes) { return hex_of(std::span<const byte>(bytes)); }

const Any& field(const Any& value, std::string_view key) {
  REQUIRE_MESSAGE(value.kind() == AnyKind::map, "not a map while reading " << key);
  for (const auto& [name, entry] : value.as_map().entries) {
    if (name == key) {
      return entry;
    }
  }
  REQUIRE_MESSAGE(false, "missing field " << key);
  static const Any empty;
  return empty;
}

bool has_field(const Any& value, std::string_view key) {
  if (value.kind() != AnyKind::map) {
    return false;
  }
  for (const auto& [name, entry] : value.as_map().entries) {
    if (name == key) {
      return true;
    }
  }
  return false;
}

std::string string_field(const Any& value, std::string_view key) {
  const Any& entry = field(value, key);
  REQUIRE_MESSAGE(entry.kind() == AnyKind::string, "field " << key << " is not a string");
  return std::string(entry.as_string());
}

std::size_t index_field(const Any& value, std::string_view key) {
  return static_cast<std::size_t>(field(value, key).as_integer());
}

// A canonical rendering of an Any: the fixture and the events ycpp reports are both compared
// through it, so no field ordering or number formatting can hide a difference.
void canon_into(const Any& value, std::string& out) {
  switch (value.kind()) {
    case AnyKind::map: {
      std::map<std::string_view, const Any*> sorted;
      for (const auto& [key, entry] : value.as_map().entries) {
        sorted.emplace(key, &entry);
      }
      out.push_back('{');
      bool first = true;
      for (const auto& [key, entry] : sorted) {
        if (!first) {
          out.push_back(',');
        }
        first = false;
        out.append(key);
        out.push_back(':');
        canon_into(*entry, out);
      }
      out.push_back('}');
      return;
    }
    case AnyKind::array: {
      out.push_back('[');
      bool first = true;
      for (const Any& entry : value.as_array().items) {
        if (!first) {
          out.push_back(',');
        }
        first = false;
        canon_into(entry, out);
      }
      out.push_back(']');
      return;
    }
    case AnyKind::string:
      out.push_back('"');
      out.append(value.as_string());
      out.push_back('"');
      return;
    case AnyKind::boolean:
      out.append(value.as_bool() ? "true" : "false");
      return;
    case AnyKind::integer:
      out.append(std::to_string(value.as_integer()));
      return;
    case AnyKind::big_int:
      out.append(std::to_string(value.as_big_int()));
      return;
    case AnyKind::real:
      out.append(std::to_string(value.as_real()));
      return;
    case AnyKind::null:
      out.append("null");
      return;
    case AnyKind::binary:
      out.append("binary");
      return;
    case AnyKind::undefined:
      out.append("undefined");
      return;
  }
}

std::string canon(const Any& value) {
  std::string out;
  canon_into(value, out);
  return out;
}

AnyMap map_with(std::initializer_list<std::pair<std::string_view, Any>> entries) {
  AnyMap map{};
  for (const auto& [key, value] : entries) {
    map.entries.emplace_back(std::pmr::string(key), value);
  }
  return map;
}

AnyArray array_with(std::initializer_list<Any> values) {
  AnyArray array{};
  for (const Any& value : values) {
    array.items.push_back(value);
  }
  return array;
}

std::string xml_kind_name(std::uint32_t type_ref) {
  switch (type_ref) {
    case xml_fragment_ref:
      return "fragment";
    case xml_element_ref:
      return "element";
    case xml_text_ref:
    case text_ref:
      return "text";
    case xml_hook_ref:
      return "hook";
    default:
      return "other";
  }
}

std::string node_kind_name(XmlKind kind) {
  switch (kind) {
    case XmlKind::fragment:
      return "fragment";
    case XmlKind::element:
      return "element";
    case XmlKind::text:
      return "text";
    case XmlKind::hook:
      return "hook";
  }
  return "other";
}

Any describe_node(const XmlNodeRef& node) {
  std::string name;
  if (const XmlElementRef element = as_element(node); element.connected()) {
    name = element.node_name();
  }
  const std::string text = node.to_string();
  return Any{map_with({{"kind", Any{std::string_view(node_kind_name(node.kind()))}},
                       {"name", Any{std::string_view(name)}},
                       {"str", Any{std::string_view(text)}}})};
}

Any describe_delta(std::span<const Any> delta) {
  AnyArray ops{};
  for (const Any& op : delta) {
    ops.items.push_back(op);
  }
  return Any{ops};
}

// A shallow event as the fixture writes it: the type that reported it, its child-list flag, the
// attributes it changed, its key changes and its delta.
struct CapturedEvent {
  std::string target;
  std::string name;
  bool child_list = false;
  std::vector<std::string> attributes;
  std::vector<Any> keys;
  AnyArray delta;
};

struct ShallowLog {
  std::vector<CapturedEvent> events;
};

Any action_name(MapAction action) {
  return Any{std::string_view(action == MapAction::added
                                  ? "add"
                                  : (action == MapAction::updated ? "update" : "delete"))};
}

Any map_change_any(const MapChange& change) {
  return Any{array_with({Any{std::string_view(change.key)}, action_name(change.action),
                         change.old_value.value_or(Any{nullptr})})};
}

Any event_any(const CapturedEvent& event) {
  AnyArray attributes{};
  for (const std::string& key : event.attributes) {
    attributes.items.push_back(Any{std::string_view(key)});
  }
  AnyArray keys{};
  for (const Any& change : event.keys) {
    keys.items.push_back(change);
  }
  return Any{map_with({{"target", Any{std::string_view(event.target)}},
                       {"name", Any{std::string_view(event.name)}},
                       {"childList", Any{event.child_list}},
                       {"attributes", Any{attributes}},
                       {"keys", Any{keys}},
                       {"delta", describe_delta(event.delta.items)}})};
}

// One node whose shallow events are logged.
struct WatchedNode {
  std::string kind;
  std::string name;
  ShallowLog* log = nullptr;
};

void on_shallow(void* raw, const XmlEvent& event) {
  auto* watched = static_cast<WatchedNode*>(raw);
  CapturedEvent captured;
  captured.target = watched->kind;
  captured.name = watched->name;
  captured.child_list = event.child_list_changed;
  for (const std::pmr::string& key : event.attributes_changed) {
    captured.attributes.emplace_back(key.begin(), key.end());
  }
  for (const MapChange& change : event.keys) {
    captured.keys.push_back(map_change_any(change));
  }
  for (const Any& op : event.delta) {
    captured.delta.items.push_back(op);
  }
  watched->log->events.push_back(std::move(captured));
}

struct DeepLog {
  std::vector<std::vector<Any>> calls;
};

void on_deep(void* raw, std::span<const Event> events) {
  auto* log = static_cast<DeepLog*>(raw);
  std::vector<Any> call;
  for (const Event& event : events) {
    AnyArray path{};
    for (const PathStep& step : event.path()) {
      if (const auto* key = std::get_if<std::pmr::string>(&step)) {
        path.items.push_back(Any{std::string_view(*key)});
      } else {
        path.items.push_back(Any{std::get<std::size_t>(step)});
      }
    }
    AnyArray keys{};
    for (const MapChange& change : event.keys()) {
      keys.items.push_back(map_change_any(change));
    }
    call.push_back(Any{map_with(
        {{"kind", Any{std::string_view(xml_kind_name(event.target_type_ref()))}},
         {"name", Any{std::string_view(event.target_name())}},
         {"path", Any{path}},
         {"keys", Any{keys}},
         {"delta", describe_delta(event.delta())}})});
  }
  log->calls.push_back(std::move(call));
}

std::vector<Any> describe_children(const XmlFragmentRef& fragment) {
  std::vector<Any> children;
  for (const XmlNodeRef& node : fragment.to_array()) {
    children.push_back(describe_node(node));
  }
  return children;
}

std::string children_canon(const std::vector<Any>& children) {
  std::string out = "[";
  bool first = true;
  for (const Any& child : children) {
    if (!first) {
      out.push_back(',');
    }
    first = false;
    out.append(canon(child));
  }
  out.push_back(']');
  return out;
}

std::vector<Any> children_of(const Any& step) {
  std::vector<Any> children;
  for (const Any& child : field(step, "children").as_array().items) {
    children.push_back(child);
  }
  return children;
}

XmlFragmentRef children_of(const XmlNodeRef& node) {
  return node.kind() == XmlKind::element ? as_element(node).children() : as_fragment(node);
}

XmlNodeRef node_at(const XmlFragmentRef& root, const Any& target) {
  XmlFragmentRef fragment = root;
  XmlNodeRef node;
  for (const Any& step : field(target, "path").as_array().items) {
    const std::optional<XmlNodeRef> next =
        fragment.get(static_cast<std::size_t>(step.as_integer()));
    REQUIRE_MESSAGE(next.has_value(), "no node at path step");
    node = *next;
    fragment = children_of(node);
  }
  return node;
}

void apply_op(Doc& doc, XmlFragmentRef root, const Any& op) {
  const std::string name = string_field(op, "op");
  if (name == "insert_element") {
    REQUIRE(root.insert_element(index_field(op, "index"), string_field(op, "name")).has_value());
    return;
  }
  if (name == "insert_text" || name == "insert_text_after") {
    // YXmlText's constructor inserts its string before the node is in the document, so Yjs writes
    // the type item and its text in one change.
    auto guard = doc.transact();
    std::optional<XmlTextRef> text;
    if (name == "insert_text") {
      text = root.insert_text(index_field(op, "index"));
    } else {
      const std::optional<XmlNodeRef> reference = root.get(index_field(op, "ref"));
      REQUIRE(reference.has_value());
      text = root.insert_text_after(*reference);
    }
    REQUIRE(text.has_value());
    if (has_field(op, "text")) {
      REQUIRE(text->text().insert(0, string_field(op, "text")).has_value());
    }
    return;
  }
  if (name == "insert_element_after") {
    const std::optional<XmlNodeRef> reference = root.get(index_field(op, "ref"));
    REQUIRE(reference.has_value());
    REQUIRE(root.insert_element_after(*reference, string_field(op, "name")).has_value());
    return;
  }
  if (name == "delete") {
    REQUIRE(root.erase(index_field(op, "index"),
                       has_field(op, "length") ? index_field(op, "length") : 1));
    return;
  }
  REQUIRE_MESSAGE(has_field(op, "target"), "op " << name << " needs a target");
  const XmlNodeRef node = node_at(root, field(op, "target"));
  if (name == "text_insert") {
    REQUIRE(as_text(node).text().insert(index_field(op, "at"), string_field(op, "text")).has_value());
    return;
  }
  if (name == "text_format") {
    REQUIRE(as_text(node).text()
                .format(index_field(op, "start"), index_field(op, "length"),
                        field(op, "attributes").as_map())
                .has_value());
    return;
  }
  if (name == "element_insert_text") {
    // Yjs runs one op in one transaction, so creating the text node and filling it is one change.
    auto guard = doc.transact();
    const std::optional<XmlTextRef> text = as_element(node).insert_text(index_field(op, "index"));
    REQUIRE(text.has_value());
    if (has_field(op, "text")) {
      REQUIRE(text->text().insert(0, string_field(op, "text")).has_value());
    }
    return;
  }
  if (name == "set_attribute") {
    REQUIRE(as_element(node).set_attribute(string_field(op, "key"), field(op, "value")));
    return;
  }
  if (name == "remove_attribute") {
    as_element(node).remove_attribute(string_field(op, "key"));
    return;
  }
  FAIL("unknown op " << name);
}

// Observes every node the fragment holds, once, the way the fixture does.
struct WatchState {
  std::vector<XmlNodeRef> observed;
  std::vector<std::unique_ptr<WatchedNode>> contexts;
  ShallowLog log;
};

void watch_children(const XmlFragmentRef& parent, WatchState& state) {
  for (const XmlNodeRef& child : parent.to_array()) {
    bool seen = false;
    for (const XmlNodeRef& node : state.observed) {
      seen = seen || node.same_as(child);
    }
    // Yjs watches every node it can reach: an element already watched still has new children.
    if (!seen) {
      state.observed.push_back(child);
      auto context = std::make_unique<WatchedNode>();
      context->kind = node_kind_name(child.kind());
      if (const XmlElementRef element = as_element(child); element.connected()) {
        context->name = element.node_name();
      }
      context->log = &state.log;
      WatchedNode* raw = context.get();
      state.contexts.push_back(std::move(context));
      if (child.kind() == XmlKind::element) {
        as_element(child).observe(&on_shallow, raw);
      } else if (child.kind() == XmlKind::text) {
        as_text(child).observe(&on_shallow, raw);
      }
    }
    if (child.kind() == XmlKind::element) {
      watch_children(as_element(child).children(), state);
    }
  }
}

}

TEST_CASE("xml attributes set, read, has and remove") {
  Doc doc(1801);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  std::optional<XmlElementRef> element = fragment.insert_element(0, "span");
  REQUIRE(element.has_value());

  REQUIRE(element->set_attribute("class", Any{std::string_view("bold")}));
  REQUIRE(element->get_attribute("class").has_value());
  CHECK(*element->get_attribute("class") == Any{std::string_view("bold")});
  CHECK(element->has_attribute("class"));
  element->set_attribute("class", Any{std::string_view("italic")});
  CHECK(*element->get_attribute("class") == Any{std::string_view("italic")});

  const std::vector<std::pair<std::string, Any>> attributes = element->get_attributes();
  REQUIRE(attributes.size() == 1);
  CHECK(attributes[0].first == "class");
  CHECK(attributes[0].second == Any{std::string_view("italic")});

  element->remove_attribute("class");
  CHECK(!element->has_attribute("class"));
  CHECK(!element->get_attribute("class").has_value());
  CHECK(element->to_string() == "<span></span>");

  Doc remote(1802);
  REQUIRE(remote.apply_update(doc.encode_state_as_update()).has_value());
  XmlFragmentRef mirrored = remote.xml_fragment("frag");
  REQUIRE(mirrored.length() == 1);
  CHECK(mirrored.to_string() == "<span></span>");
}

TEST_CASE("xml events report attribute keys and child list changes") {
  Doc doc(1803);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  ShallowLog log;
  WatchedNode watcher{"fragment", "", &log};
  fragment.observe(&on_shallow, &watcher);

  fragment.insert_element(0, "p");
  REQUIRE(log.events.size() == 1);
  CHECK(log.events[0].child_list);
  CHECK(log.events[0].attributes.empty());

  const std::optional<XmlNodeRef> node = fragment.get(0);
  REQUIRE(node.has_value());
  XmlElementRef element = as_element(*node);
  ShallowLog element_log;
  WatchedNode element_watcher{"element", "p", &element_log};
  element.observe(&on_shallow, &element_watcher);

  element.set_attribute("key", Any{std::string_view("value")});
  REQUIRE(element_log.events.size() == 1);
  CHECK(!element_log.events[0].child_list);
  REQUIRE(element_log.events[0].attributes.size() == 1);
  CHECK(element_log.events[0].attributes[0] == "key");

  element.remove_attribute("key");
  REQUIRE(element_log.events.size() == 2);
  CHECK(!element_log.events[1].child_list);
  REQUIRE(element_log.events[1].attributes.size() == 1);
  CHECK(element_log.events[1].attributes[0] == "key");

  fragment.erase(0);
  REQUIRE(log.events.size() == 2);
  CHECK(log.events[1].child_list);
}

TEST_CASE("xml text renders its formatting as nested elements") {
  Doc doc(1804);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  std::optional<XmlTextRef> text = fragment.insert_text(0);
  REQUIRE(text.has_value());

  TextRef half = text->text();
  REQUIRE(half.insert(0, "A").has_value());
  REQUIRE(half.insert(1, "B").has_value());
  REQUIRE(half.insert(2, "C").has_value());
  AnyMap attributes{};
  attributes.entries.emplace_back("em", Any{AnyMap{}});
  REQUIRE(half.format(0, 1, attributes).has_value());
  CHECK(fragment.to_string() == "<em>A</em>BC");
  CHECK(text->length() == 3);

  const std::vector<Any> delta = text->to_delta();
  REQUIRE(!delta.empty());
  CHECK(delta[0].kind() == AnyKind::map);
}

TEST_CASE("xml siblings and children") {
  Doc doc(1805);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  std::optional<XmlTextRef> first = fragment.insert_text(0);
  std::optional<XmlTextRef> second = fragment.insert_text(1);
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());

  const std::optional<XmlNodeRef> first_node = fragment.get(0);
  const std::optional<XmlNodeRef> second_node = fragment.get(1);
  REQUIRE(first_node.has_value());
  REQUIRE(second_node.has_value());
  REQUIRE(first->next_sibling().has_value());
  CHECK(first->next_sibling()->same_as(*second_node));
  REQUIRE(second->prev_sibling().has_value());
  CHECK(second->prev_sibling()->same_as(*first_node));
  REQUIRE(fragment.first_child().has_value());
  CHECK(fragment.first_child()->same_as(*first_node));
  CHECK(!fragment.get(2).has_value());
}

TEST_CASE("xml insert after a node keeps the order") {
  Doc doc(1806);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  std::optional<XmlTextRef> first = fragment.insert_text(0);
  REQUIRE(first.has_value());
  const std::optional<XmlNodeRef> node = fragment.get(0);
  REQUIRE(node.has_value());

  REQUIRE(fragment.insert_element_after(*node, "br").has_value());
  CHECK(fragment.length() == 2);
  const std::vector<XmlNodeRef> nodes = fragment.to_array();
  REQUIRE(nodes.size() == 2);
  CHECK(nodes[0].kind() == XmlKind::text);
  CHECK(nodes[1].kind() == XmlKind::element);
  CHECK(nodes[1].to_string() == "<br></br>");
  CHECK(fragment.to_string() == "<br></br>");
}

TEST_CASE("xml element children") {
  Doc doc(1807);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  std::optional<XmlElementRef> element = fragment.insert_element(0, "div");
  REQUIRE(element.has_value());

  REQUIRE(element->insert_text(0).has_value());
  REQUIRE(element->insert_text(1).has_value());
  CHECK(element->length() == 2);
  XmlFragmentRef children = element->children();
  CHECK(children.length() == 2);
  CHECK(element->to_string() == "<div></div>");
}

TEST_CASE("xml fixture: Yjs rendering, bytes and events") {
  const std::string text = read_fixture(std::string(TEST_FIXTURE_DIR) + "/xml.json");
  const auto parsed = parse_json(text);
  REQUIRE(parsed.has_value());

  const Any& scenarios = field(*parsed, "scenarios");
  REQUIRE(scenarios.kind() == AnyKind::array);
  for (const Any& scenario : scenarios.as_array().items) {
    INFO(string_field(scenario, "name"));
    Doc doc(static_cast<std::uint64_t>(index_field(scenario, "client")));
    XmlFragmentRef fragment = doc.xml_fragment("frag");
    WatchState state;
    WatchedNode root_watcher{"fragment", "", &state.log};
    fragment.observe(&on_shallow, &root_watcher);
    DeepLog deep;
    fragment.observe_deep(&on_deep, &deep);

    for (const Any& step : field(scenario, "steps").as_array().items) {
      state.log.events.clear();
      deep.calls.clear();
      const Any& op = field(step, "op");
      const std::string op_type = string_field(op, "op");
      CAPTURE(op_type);
      watch_children(fragment, state);
      apply_op(doc, fragment, op);
      watch_children(fragment, state);

      CHECK(fragment.to_string() == string_field(step, "str"));
      CHECK(fragment.length() == index_field(step, "length"));
      CHECK(children_canon(describe_children(fragment)) == children_canon(children_of(step)));
      CHECK(hex_of(doc.encode_state_as_update()) == string_field(step, "v1"));
      CHECK(hex_of(doc.encode_state_as_update_v2()) == string_field(step, "v2"));

      const Any& expected_events = field(step, "events");
      REQUIRE(state.log.events.size() == expected_events.as_array().items.size());
      for (std::size_t index = 0; index < state.log.events.size(); ++index) {
        CAPTURE(index);
        CHECK(canon(event_any(state.log.events[index])) ==
              canon(expected_events.as_array().items[index]));
      }

      // The events themselves are what a deep observer sees; how a replay groups them into
      // transactions is the replay's business, so the calls are compared flattened.
      std::vector<std::string> expected_deep;
      for (const Any& call : field(step, "deep").as_array().items) {
        for (const Any& event : call.as_array().items) {
          expected_deep.push_back(canon(event));
        }
      }
      std::vector<std::string> actual_deep;
      for (const std::vector<Any>& call : deep.calls) {
        for (const Any& event : call) {
          actual_deep.push_back(canon(event));
        }
      }
      REQUIRE(actual_deep.size() == expected_deep.size());
      for (std::size_t index = 0; index < actual_deep.size(); ++index) {
        CAPTURE(index);
        INFO(actual_deep[index]);
        INFO(expected_deep[index]);
        CHECK(actual_deep[index] == expected_deep[index]);
      }
    }
  }
}

// Review of b38baf4, L1: a listener disconnected from another listener's callback must not be
// called afterwards; its Python context has already been freed by then.
TEST_CASE("xml: a listener disconnected during dispatch is not called") {
  Doc doc(70);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  REQUIRE(fragment.insert_element(0, "a").has_value());

  struct Watch {
    int first = 0;
    int second = 0;
    Connection* other = nullptr;
  } watch;
  Connection second;
  watch.other = &second;
  const Connection first = fragment.observe(
      [](void* raw, const XmlEvent&) {
        auto& state = *static_cast<Watch*>(raw);
        ++state.first;
        state.other->disconnect();
      },
      &watch);
  second = fragment.observe([](void* raw, const XmlEvent&) { ++static_cast<Watch*>(raw)->second; },
                           &watch);
  REQUIRE(fragment.insert_element(1, "b").has_value());
  CHECK(watch.first == 1);
  CHECK(watch.second == 0);

  // A listener disconnected before a transaction is not called either, and the id is freed.
  second.disconnect();
  REQUIRE(fragment.insert_element(2, "c").has_value());
  CHECK(watch.first == 2);
  CHECK(watch.second == 0);
  CHECK_FALSE(second.connected());
}

TEST_CASE("xml: a subdocs listener disconnected during dispatch is not called") {
  Doc parent(71);
  struct Watch {
    int first = 0;
    int second = 0;
    Connection* other = nullptr;
  } watch;
  Connection second;
  watch.other = &second;
  const Connection first = parent.observe_subdocs(
      [](void* raw, const SubdocsEvent&) {
        auto& state = *static_cast<Watch*>(raw);
        ++state.first;
        state.other->disconnect();
      },
      &watch);
  second = parent.observe_subdocs(
      [](void* raw, const SubdocsEvent&) { ++static_cast<Watch*>(raw)->second; }, &watch);
  std::shared_ptr<Doc> child = std::make_shared<Doc>(72);
  child->set_guid("child-guid");
  REQUIRE(parent.map("m").set_doc("child", child));
  CHECK(watch.first == 1);
  CHECK(watch.second == 0);
}

// Review of b38baf4, D6: toString renders a non-string attribute as JavaScript's String() does.
TEST_CASE("xml: attribute values render as JavaScript stringifies them") {
  Doc doc(73);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  std::optional<XmlElementRef> div = fragment.insert_element(0, "div");
  REQUIRE(div.has_value());
  REQUIRE(div->set_attribute("a", Any{std::int64_t{3}}));
  REQUIRE(div->set_attribute("b", Any{true}));
  REQUIRE(div->set_attribute("c", Any{nullptr}));
  AnyArray list;
  list.items.push_back(Any{std::int64_t{1}});
  list.items.push_back(Any{std::int64_t{2}});
  REQUIRE(div->set_attribute("d", Any{list}));
  AnyMap object;
  object.entries.emplace_back(std::pmr::string("k"), Any{std::string_view("v")});
  REQUIRE(div->set_attribute("e", Any{object}));
  REQUIRE(div->set_attribute("f", Any{std::string_view("x")}));
  CHECK(div->to_string() ==
        "<div a=\"3\" b=\"true\" c=\"null\" d=\"1,2\" e=\"[object Object]\" f=\"x\"></div>");

  // Numbers as JavaScript's String() writes them: no exponent below 1e21, shortest digits.
  std::optional<XmlElementRef> nums = fragment.insert_element(1, "n");
  REQUIRE(nums.has_value());
  REQUIRE(nums->set_attribute("a", Any{1e20}));
  REQUIRE(nums->set_attribute("b", Any{1e21}));
  REQUIRE(nums->set_attribute("c", Any{0.1}));
  REQUIRE(nums->set_attribute("d", Any{-1.5e-7}));
  CHECK(nums->to_string() ==
        "<n a=\"100000000000000000000\" b=\"1e+21\" c=\"0.1\" d=\"-1.5e-7\"></n>");

  // The same coercion applies to the formatting attributes of an xml text.
  std::optional<XmlTextRef> node = fragment.insert_text(1);
  REQUIRE(node.has_value());
  TextRef text = node->text();
  REQUIRE(text.insert(0, "abc").has_value());
  AnyMap bold;
  AnyMap bold_attributes;
  bold_attributes.entries.emplace_back(std::pmr::string("k"), Any{list});
  bold.entries.emplace_back(std::pmr::string("bold"), Any{bold_attributes});
  REQUIRE(text.format(0, 3, bold).has_value());
  CHECK(node->to_string() == "<bold k=\"1,2\">abc</bold>");
}

// Review of b38baf4, D6: toLocaleLowerCase, not an ASCII-only fold.
TEST_CASE("xml: node names are lowercased beyond ASCII") {
  Doc doc(74);
  XmlFragmentRef fragment = doc.xml_fragment("frag");
  const std::optional<XmlElementRef> latin = fragment.insert_element(0, "\xC3\x85");
  REQUIRE(latin.has_value());
  CHECK(latin->to_string() == "<\xC3\xA5></\xC3\xA5>");
  const std::optional<XmlElementRef> greek = fragment.insert_element(1, "\xCE\x91");
  REQUIRE(greek.has_value());
  CHECK(greek->to_string() == "<\xCE\xB1></\xCE\xB1>");
  const std::optional<XmlElementRef> cyrillic = fragment.insert_element(2, "\xD0\x90");
  REQUIRE(cyrillic.has_value());
  CHECK(cyrillic->to_string() == "<\xD0\xB0></\xD0\xB0>");
}
