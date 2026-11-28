// nanobind core of the ycpp Python package: a thin, thread-safe facade over ycpp::Doc and
// ycpp::MapRef. All the pycrdt-shaped API lives in the Python layer (ycpp/_*.py).
#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>

#include <ycpp/any.hpp>
#include <ycpp/array.hpp>
#include <ycpp/doc.hpp>
#include <ycpp/encoding.hpp>
#include <ycpp/map.hpp>
#include <ycpp/state_vector.hpp>
#include <ycpp/text.hpp>

#include <cmath>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nb = nanobind;

namespace {

using ycpp::Any;
using ycpp::ArrayRef;
using ycpp::AnyArray;
using ycpp::AnyKind;
using ycpp::AnyMap;
using ycpp::Binary;
using ycpp::byte;
using ycpp::Connection;
using ycpp::Decoder;
using ycpp::Doc;
using ycpp::Encoder;
using ycpp::Error;
using ycpp::Event;
using ycpp::EventKind;
using ycpp::MapAction;
using ycpp::MapChange;
using ycpp::MapRef;
using ycpp::PathStep;
using ycpp::StateVector;
using ycpp::TextRef;

// ycpp refuses to decode an Any nested deeper than this; refuse to build one too, so a deep Python
// value cannot exhaust the C++ stack on the way in.
constexpr std::uintmax_t max_depth = ycpp::max_any_depth;
// Above 2**53 a double no longer names every integer, so pycrdt hands those back as Python ints.
constexpr double two_pow_53 = 9007199254740992.0;
constexpr double two_pow_63 = 9223372036854775808.0;

[[noreturn]] void throw_python_error() { throw nb::python_error(); }

const char* error_name(Error error) {
  switch (error) {
    case Error::truncated:
      return "truncated data";
    case Error::malformed:
      return "malformed data";
    case Error::unsupported:
      return "unsupported data";
    case Error::too_deep:
      return "value nested too deeply";
    case Error::clock_exhausted:
      return "this client has used up its 32-bit clock space";
  }
  return "malformed data";
}

// A borrowed view of any Python buffer (bytes, bytearray, memoryview, ...), released on scope exit.
class Buffer {
public:
  explicit Buffer(nb::handle source) {
    if (PyObject_GetBuffer(source.ptr(), &view_, PyBUF_SIMPLE) != 0) {
      throw_python_error();
    }
    held_ = true;
  }

  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;

  ~Buffer() {
    if (held_) {
      PyBuffer_Release(&view_);
    }
  }

  std::span<const byte> bytes() const {
    return {static_cast<const byte*>(view_.buf), static_cast<std::size_t>(view_.len)};
  }

private:
  Py_buffer view_{};
  bool held_ = false;
};

std::string_view utf8(nb::handle text) {
  Py_ssize_t size = 0;
  const char* data = PyUnicode_AsUTF8AndSize(text.ptr(), &size);
  if (data == nullptr) {
    throw_python_error();
  }
  return {data, static_cast<std::size_t>(size)};
}

std::string_view to_key(nb::handle key) {
  if (!PyUnicode_Check(key.ptr())) {
    throw nb::type_error("Key must be of type string");
  }
  return utf8(key);
}

nb::object from_any(const Any& value);

// Delta counts are integers in Yjs (retain/delete lengths), so they come back as Python ints,
// while the rest of a delta (inserted values, attributes) keeps the normal map-value conversion.
nb::object int_or_float(const Any& value) {
  if (value.kind() == AnyKind::integer) {
    return nb::int_(value.as_integer());
  }
  const double real = value.as_real();
  if (std::fmod(real, 1.0) == 0.0 && std::fabs(real) < two_pow_63) {
    return nb::int_(static_cast<std::int64_t>(real));
  }
  return nb::float_(real);
}

nb::object delta_op(const Any& item) {
  if (item.kind() != AnyKind::map) {
    return from_any(item);
  }
  nb::dict operation;
  for (const auto& [key, value] : item.as_map().entries) {
    const bool count = key == "retain" || key == "delete";
    operation[nb::str(key.data(), key.size())] = count ? int_or_float(value) : from_any(value);
  }
  return operation;
}

nb::object number_from_any(const Any& value) {
  const bool integer = value.kind() == AnyKind::integer;
  const double real = integer ? static_cast<double>(value.as_integer()) : value.as_real();
  const double magnitude = std::fabs(real);
  if (magnitude >= two_pow_53 && magnitude < two_pow_63 && std::fmod(real, 1.0) == 0.0) {
    return nb::int_(static_cast<std::int64_t>(real));
  }
  return nb::float_(real);
}

nb::object from_any(const Any& value) {
  switch (value.kind()) {
    case AnyKind::undefined:
    case AnyKind::null:
      return nb::none();
    case AnyKind::boolean:
      return nb::bool_(value.as_bool());
    case AnyKind::integer:
    case AnyKind::real:
      return number_from_any(value);
    case AnyKind::big_int:
      return nb::int_(value.as_big_int());
    case AnyKind::string: {
      const std::string_view text = value.as_string();
      return nb::str(text.data(), text.size());
    }
    case AnyKind::binary: {
      const std::span<const byte> bytes = value.as_binary();
      return nb::bytearray(bytes.data(), bytes.size());
    }
    case AnyKind::array: {
      nb::list items;
      for (const Any& item : value.as_array().items) {
        items.append(from_any(item));
      }
      return items;
    }
    case AnyKind::map: {
      nb::dict entries;
      for (const auto& [key, item] : value.as_map().entries) {
        entries[nb::str(key.data(), key.size())] = from_any(item);
      }
      return entries;
    }
  }
  return nb::none();
}

Any to_any(nb::handle value, std::uintmax_t depth = 0) {
  // The decoder refuses a container at depth max_depth, so a value may nest at most that far.
  if (depth >= max_depth) {
    throw nb::value_error("Value is nested too deeply");
  }
  if (value.is_none()) {
    return Any(nullptr);
  }
  if (PyBool_Check(value.ptr())) {
    return Any(nb::cast<bool>(value));
  }
  // ycpp writes numbers as lib0 Any, exactly like Yrs: a Python int becomes a double.
  if (PyLong_Check(value.ptr())) {
    const double number = PyLong_AsDouble(value.ptr());
    if (number == -1.0 && PyErr_Occurred() != nullptr) {
      throw_python_error();
    }
    return Any(number);
  }
  if (PyFloat_Check(value.ptr())) {
    return Any(nb::cast<double>(value));
  }
  if (PyUnicode_Check(value.ptr())) {
    return Any(utf8(value));
  }
  if (PyObject_CheckBuffer(value.ptr()) && !PyUnicode_Check(value.ptr())) {
    const Buffer buffer(value);
    const std::span<const byte> bytes = buffer.bytes();
    return Any(Binary{std::pmr::vector<byte>(bytes.begin(), bytes.end())});
  }
  if (PyList_Check(value.ptr()) || PyTuple_Check(value.ptr())) {
    AnyArray items;
    const Py_ssize_t size = PySequence_Size(value.ptr());
    for (Py_ssize_t index = 0; index < size; ++index) {
      nb::object item = nb::steal<nb::object>(PySequence_GetItem(value.ptr(), index));
      items.items.push_back(to_any(item, depth + 1));
    }
    return Any(std::move(items));
  }
  if (PyDict_Check(value.ptr())) {
    AnyMap entries;
    PyObject* key = nullptr;
    PyObject* item = nullptr;
    Py_ssize_t position = 0;
    while (PyDict_Next(value.ptr(), &position, &key, &item)) {
      entries.entries.emplace_back(to_key(nb::borrow<nb::object>(key)),
                                    to_any(nb::borrow<nb::object>(item), depth + 1));
    }
    return Any(std::move(entries));
  }
  throw nb::type_error("Value cannot be stored in a ycpp map");
}

class LowDoc;
class LowMap;
class LowText;
class LowArray;

// What a queued event, or an observer, belongs to.
enum class Kind { document, map, text, array };

struct Ctx {
  LowDoc* owner = nullptr;
  int id = 0;
};

#if defined(NB_FREE_THREADED)
using DocMutex = nb::ft_mutex;
using DocLock = nb::ft_lock_guard;

// The mutex is held for every call into the Doc, and it is taken with the GIL already released:
// no thread ever waits for a Doc while blocking Python, and no Python object is touched inside the
// critical section. Unlocking happens before the GIL is reacquired (member order).
class Work {
public:
  explicit Work(DocMutex& mutex) : release_(), lock_(mutex) {}

  Work(const Work&) = delete;
  Work& operator=(const Work&) = delete;

private:
  nb::gil_scoped_release release_;
  DocLock lock_;
};
#else
// With the GIL only one thread at a time runs inside a document, so the GIL itself is the lock:
// taking a mutex or dropping the GIL here would only add overhead.
using DocMutex = std::mutex;

struct DocLock {
  explicit DocLock(DocMutex&) {}
};

class Work {
public:
  explicit Work(DocMutex&) {}
};
#endif

class LowMap {
public:
  LowMap() = default;
  LowMap(LowDoc* doc, MapRef ref) : doc_(doc), ref_(std::move(ref)) {}

  LowDoc& doc() const { return *doc_; }
  const MapRef& ref() const { return ref_; }
  bool connected() const { return ref_.connected(); }
  bool same_as(const LowMap& other) const { return ref_.same_as(other.ref_); }

  std::size_t size() const;
  bool contains(nb::handle key) const;
  nb::object get(nb::handle key) const;
  nb::tuple lookup(nb::handle key) const;
  void set(nb::handle key, nb::handle value);
  bool erase(nb::handle key);
  void clear();
  LowMap child(nb::handle key) const;
  LowMap make_child(nb::handle key);
  LowText child_text(nb::handle key) const;
  LowArray child_array(nb::handle key) const;
  LowText make_text(nb::handle key);
  LowArray make_array(nb::handle key);
  nb::list keys() const;
  nb::dict as_dict() const;
  nb::str to_json() const;

private:
  static void collect_key(void* raw, std::string_view key, const Any& value);
  static void collect_entry(void* raw, std::string_view key, const Any& value);

  LowDoc* doc_ = nullptr;
  MapRef ref_;
};

class LowText {
public:
  LowText() = default;
  LowText(LowDoc* doc, TextRef ref) : doc_(doc), ref_(std::move(ref)) {}

  LowDoc& doc() const { return *doc_; }
  const TextRef& ref() const { return ref_; }
  bool connected() const { return ref_.connected(); }
  bool same_as(const LowText& other) const { return ref_.same_as(other.ref_); }

  std::size_t length() const;
  nb::str to_string() const;
  nb::list to_delta() const;
  void insert(std::size_t index, nb::handle value, nb::handle attributes);
  void insert_embed(std::size_t index, nb::handle value, nb::handle attributes);
  void erase(std::size_t index, std::size_t length);
  void format(std::size_t index, std::size_t length, nb::handle attributes);
  void apply_delta(nb::handle delta, bool sanitize);
  std::size_t cleanup_formatting();
  // YText.sticky_index: the position at `index` as bytes, so a handle may outlive this one.
  nb::bytes sticky_index(std::size_t index, std::int32_t assoc) const;

private:
  LowDoc* doc_ = nullptr;
  TextRef ref_;
};

class LowArray {
public:
  LowArray() = default;
  LowArray(LowDoc* doc, ArrayRef ref) : doc_(doc), ref_(std::move(ref)) {}

  LowDoc& doc() const { return *doc_; }
  const ArrayRef& ref() const { return ref_; }
  bool connected() const { return ref_.connected(); }
  bool same_as(const LowArray& other) const { return ref_.same_as(other.ref_); }

  std::size_t length() const;
  nb::object get(std::size_t index) const;
  nb::tuple lookup(std::size_t index) const;
  nb::list slice(std::ptrdiff_t start, std::ptrdiff_t stop) const;
  LowMap child_map(std::size_t index) const;
  LowText child_text(std::size_t index) const;
  LowArray child_array(std::size_t index) const;
  LowMap insert_map(std::size_t index);
  LowText insert_text(std::size_t index);
  LowArray insert_array(std::size_t index);
  void insert(std::size_t index, nb::handle values);
  void insert_one(std::size_t index, nb::handle value);
  void append_one(nb::handle value);
  bool erase(std::size_t index, std::size_t length);
  void clear();
  nb::str to_json() const;
  // YArray.sticky_index: the position at `index` as bytes.
  nb::bytes sticky_index(std::size_t index, std::int32_t assoc) const;

private:
  LowDoc* doc_ = nullptr;
  ArrayRef ref_;
};

struct QueuedChange {
  std::string key;
  MapAction action = MapAction::added;
  std::optional<Any> old_value;
  std::optional<Any> new_value;
  std::optional<LowMap> new_map;
};

struct QueuedEvent {
  int observer = 0;
  Kind kind = Kind::document;
  bool deep = false;
  std::vector<byte> update;
  std::vector<QueuedChange> changes;
  std::vector<Any> delta;
  // One changed type as a deep observer sees it: a target handle, the path from the observed type
  // to it, and the keys or delta of that change.
  struct Nested {
    Kind kind = Kind::map;
    std::optional<LowMap> map;
    std::optional<LowText> text;
    std::optional<LowArray> array;
    std::vector<std::variant<std::string, std::size_t>> path;
    std::vector<QueuedChange> changes;
    std::vector<Any> delta;
  };
  std::vector<Nested> nested;
};

struct ObserverEntry {
  int id = 0;
  Kind kind = Kind::document;
  bool deep = false;
  nb::object callback;
  Connection connection;
  MapRef map;
  TextRef text;
  ArrayRef array;
  std::unique_ptr<Ctx> context;
};

class LowDoc {
  friend class LowMap;
  friend class LowArray;
  friend class LowText;

public:
  LowDoc(std::uint64_t client_id, bool gc) : doc_(client_id, gc) {}

  LowDoc(const LowDoc&) = delete;
  LowDoc& operator=(const LowDoc&) = delete;

  ~LowDoc() {
    for (const std::unique_ptr<ObserverEntry>& entry : observers_) {
      entry->connection.disconnect();
    }
  }

  std::uint64_t client_id() const { return doc_.client_id(); }

  nb::bytes state() {
    std::vector<byte> encoded;
    {
      Work work(mutex_);
      encoded = encode_state();
    }
    drain();
    return nb::bytes(encoded.data(), encoded.size());
  }

  nb::bytes update(nb::handle state) {
    std::vector<byte> encoded;
    if (state.is_none()) {
      Work work(mutex_);
      encoded = doc_.encode_state_as_update();
    } else {
      const Buffer buffer(state);
      Work work(mutex_);
      const std::span<const byte> bytes = buffer.bytes();
      Decoder decoder(bytes);
      std::expected<StateVector, Error> vector = StateVector::decode(decoder);
      if (!vector.has_value()) {
        throw nb::value_error(error_name(vector.error()));
      }
      encoded = doc_.encode_state_as_update(*vector);
    }
    drain();
    return nb::bytes(encoded.data(), encoded.size());
  }

  void apply_update(nb::handle update) {
    const Buffer buffer(update);
    std::optional<Error> failure;
    {
      Work work(mutex_);
      capture_before();
      const std::span<const byte> bytes = buffer.bytes();
      const std::expected<void, Error> applied = doc_.apply_update(bytes);
      if (!applied.has_value()) {
        failure = applied.error();
      }
    }
    drain();
    if (failure.has_value()) {
      throw nb::value_error(error_name(*failure));
    }
  }

  LowMap get_map(nb::handle name) {
    const std::string_view root = to_key(name);
    MapRef ref;
    {
      Work work(mutex_);
      ref = doc_.map(root);
    }
    return LowMap(this, ref);
  }

  int observe(nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::document);
    entry->connection = doc_.on_update(&LowDoc::on_doc_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  LowText get_text(nb::handle name) {
    const std::string_view root = to_key(name);
    TextRef ref;
    {
      Work work(mutex_);
      ref = doc_.text(root);
    }
    return LowText(this, ref);
  }

  LowArray get_array(nb::handle name) {
    const std::string_view root = to_key(name);
    ArrayRef ref;
    {
      Work work(mutex_);
      ref = doc_.array(root);
    }
    return LowArray(this, ref);
  }

  int observe_text(LowText text, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::text);
    entry->text = text.ref();
    if (!entry->text.connected()) {
      return 0;
    }
    entry->connection = entry->text.observe(&LowDoc::on_text_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_array(LowArray array, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::array);
    entry->array = array.ref();
    if (!entry->array.connected()) {
      return 0;
    }
    entry->connection = entry->array.observe(&LowDoc::on_array_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_map(LowMap map, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::map);
    entry->map = map.ref();
    if (!entry->map.connected()) {
      return 0;
    }
    entry->connection = entry->map.observe(&LowDoc::on_map_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_deep_map(LowMap map, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::map);
    entry->deep = true;
    entry->map = map.ref();
    if (!entry->map.connected()) {
      return 0;
    }
    entry->connection = entry->map.observe_deep(&LowDoc::on_deep_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_deep_text(LowText text, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::text);
    entry->deep = true;
    entry->text = text.ref();
    if (!entry->text.connected()) {
      return 0;
    }
    entry->connection = entry->text.observe_deep(&LowDoc::on_deep_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_deep_array(LowArray array, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::array);
    entry->deep = true;
    entry->array = array.ref();
    if (!entry->array.connected()) {
      return 0;
    }
    entry->connection = entry->array.observe_deep(&LowDoc::on_deep_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  // A pycrdt observer runs inside a read-only transaction: the document may not be written until
  // the callback has returned.
  void check_writable() const {
    if (in_callback_) {
      throw std::runtime_error(
          "Read-only transaction cannot be used to modify document structure");
    }
  }

  std::int64_t sticky_offset(nb::handle data) {
    const Buffer buffer(data);
    std::optional<std::size_t> index;
    {
      const Work work(mutex_);
      const std::optional<ycpp::RelativePosition> position =
          ycpp::decode_relative_position(buffer.bytes(), doc_.memory());
      if (position.has_value()) {
        const std::optional<ycpp::AbsolutePosition> absolute = doc_.absolute_position(*position);
        if (absolute.has_value()) {
          index = absolute->index;
        }
      }
    }
    if (!index.has_value()) {
      throw nb::value_error("malformed data");
    }
    return static_cast<std::int64_t>(*index);
  }

  void unobserve(int id) {
    DocLock guard(mutex_);
    for (auto entry = observers_.begin(); entry != observers_.end(); ++entry) {
      if ((*entry)->id == id) {
        (*entry)->connection.disconnect();
        observers_.erase(entry);
        return;
      }
    }
  }

  void drain() {
    for (;;) {
      QueuedEvent event;
      nb::object callback;
      std::vector<byte> before;
      std::vector<byte> after;
      {
        DocLock guard(mutex_);
        if (queue_.empty()) {
          return;
        }
        event = std::move(queue_.front());
        queue_.pop_front();
        ObserverEntry* entry = find_entry(event.observer);
        if (entry == nullptr) {
          continue;
        }
        callback = entry->callback;
        if (event.kind == Kind::document) {
          before = pending_before_;
          after = encode_state();
        }
      }
      in_callback_ = true;
      invoke(event, callback, before, after);
      in_callback_ = false;
    }
  }

  // Mutation helpers, called with the mutex held.
  void capture_before() {
    if (has_doc_observers()) {
      pending_before_ = encode_state();
    }
  }

  void queue_doc_event(int id, std::span<const byte> update) {
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::document;
    event.update.assign(update.begin(), update.end());
    queue_.push_back(std::move(event));
  }

  void queue_text_event(int id, std::span<const Any> delta) {
    if (delta.empty()) {
      return;
    }
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::text;
    event.delta.assign(delta.begin(), delta.end());
    queue_.push_back(std::move(event));
  }

  void queue_array_event(int id, std::span<const Any> delta) {
    if (delta.empty()) {
      return;
    }
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::array;
    event.delta.assign(delta.begin(), delta.end());
    queue_.push_back(std::move(event));
  }

  void fill_map_changes(const MapRef& map, std::span<const MapChange> changes,
                        std::vector<QueuedChange>& out) {
    for (const MapChange& change : changes) {
      QueuedChange queued;
      queued.key = std::string(change.key);
      queued.action = change.action;
      queued.old_value = change.old_value;
      if (change.action != MapAction::removed) {
        MapRef probe = map;
        const MapRef child = map.contains(change.key) ? probe.map(change.key) : MapRef{};
        if (child.connected()) {
          queued.new_map.emplace(this, child);
        } else {
          queued.new_value = map.get(change.key);
        }
      }
      out.push_back(std::move(queued));
    }
  }

  void queue_map_event(int id, const MapRef& map, std::span<const MapChange> changes) {
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::map;
    fill_map_changes(map, changes, event.changes);
    queue_.push_back(std::move(event));
  }

  void queue_deep_event(int id, std::span<const Event> events) {
    QueuedEvent queued;
    queued.observer = id;
    queued.deep = true;
    for (const Event& event : events) {
      QueuedEvent::Nested nested;
      if (event.target_kind() == EventKind::map) {
        nested.kind = Kind::map;
        nested.map.emplace(this, doc_.map_handle(event.target_parent(), event.target_name()));
      } else if (event.target_kind() == EventKind::array) {
        nested.kind = Kind::array;
        nested.array.emplace(this, doc_.array_handle(event.target_parent(), event.target_name()));
      } else {
        nested.kind = Kind::text;
        nested.text.emplace(this, doc_.text_handle(event.target_parent(), event.target_name()));
      }
      for (const PathStep& step : event.path()) {
        if (const auto* key = std::get_if<std::pmr::string>(&step)) {
          nested.path.emplace_back(std::string(*key));
        } else {
          nested.path.emplace_back(std::get<std::size_t>(step));
        }
      }
      if (nested.kind == Kind::map && nested.map.has_value()) {
        fill_map_changes(nested.map->ref(), event.keys(), nested.changes);
      } else {
        nested.delta.assign(event.delta().begin(), event.delta().end());
      }
      queued.nested.push_back(std::move(nested));
    }
    queue_.push_back(std::move(queued));
  }

  std::vector<byte> encode_state() const {
    const StateVector vector = doc_.state_vector();
    Encoder encoder;
    vector.encode(encoder);
    const std::span<const byte> bytes = encoder.bytes();
    return std::vector<byte>(bytes.begin(), bytes.end());
  }

private:
  static void on_doc_update(void* raw, std::span<const byte> update) {
    Ctx* context = static_cast<Ctx*>(raw);
    context->owner->queue_doc_event(context->id, update);
  }

  static void on_map_update(void* raw, std::span<const MapChange> changes) {
    Ctx* context = static_cast<Ctx*>(raw);
    ObserverEntry* entry = context->owner->find_entry(context->id);
    if (entry == nullptr) {
      return;
    }
    context->owner->queue_map_event(context->id, entry->map, changes);
  }

  static void on_text_update(void* raw, std::span<const Any> delta) {
    Ctx* context = static_cast<Ctx*>(raw);
    context->owner->queue_text_event(context->id, delta);
  }

  static void on_array_update(void* raw, std::span<const Any> delta) {
    Ctx* context = static_cast<Ctx*>(raw);
    context->owner->queue_array_event(context->id, delta);
  }

  static void on_deep_update(void* raw, std::span<const Event> events) {
    Ctx* context = static_cast<Ctx*>(raw);
    context->owner->queue_deep_event(context->id, events);
  }

  std::unique_ptr<ObserverEntry> make_entry(nb::object callback, Kind kind) {
    // The id alone is handed to ycpp, so the entry can be dropped while a queued event still names
    // it: the dispatcher simply skips an observer it no longer knows.
    auto entry = std::make_unique<ObserverEntry>();
    entry->id = ++last_observer_;
    entry->kind = kind;
    entry->callback = std::move(callback);
    entry->context = std::make_unique<Ctx>(this, entry->id);
    return entry;
  }

  ObserverEntry* find_entry(int id) {
    for (const std::unique_ptr<ObserverEntry>& entry : observers_) {
      if (entry->id == id) {
        return entry.get();
      }
    }
    return nullptr;
  }

  bool has_doc_observers() const {
    for (const std::unique_ptr<ObserverEntry>& entry : observers_) {
      if (entry->kind == Kind::document) {
        return true;
      }
    }
    return false;
  }

  static nb::list delta_payload(const std::vector<Any>& delta) {
    nb::list items;
    for (const Any& item : delta) {
      items.append(delta_op(item));
    }
    return items;
  }

  static nb::dict map_payload(const std::vector<QueuedChange>& changes) {
    nb::dict keys;
    for (const QueuedChange& change : changes) {
      nb::dict item;
      switch (change.action) {
        case MapAction::added:
          item["action"] = nb::str("add");
          break;
        case MapAction::updated:
          item["action"] = nb::str("update");
          break;
        case MapAction::removed:
          item["action"] = nb::str("delete");
          break;
      }
      if (change.action != MapAction::added && change.old_value.has_value()) {
        item["oldValue"] = from_any(*change.old_value);
      }
      if (change.action != MapAction::removed) {
        if (change.new_map.has_value()) {
          item["newValue"] = nb::cast(*change.new_map);
        } else if (change.new_value.has_value()) {
          item["newValue"] = from_any(*change.new_value);
        } else {
          item["newValue"] = nb::none();
        }
      }
      keys[nb::str(change.key.data(), change.key.size())] = item;
    }
    return keys;
  }

  static nb::list deep_payload(const QueuedEvent& event) {
    nb::list events;
    for (const QueuedEvent::Nested& nested : event.nested) {
      nb::dict payload;
      if (nested.kind == Kind::map) {
        payload["kind"] = nb::str("map");
        payload["target"] = nb::cast(*nested.map);
      } else if (nested.kind == Kind::text) {
        payload["kind"] = nb::str("text");
        payload["target"] = nb::cast(*nested.text);
      } else {
        payload["kind"] = nb::str("array");
        payload["target"] = nb::cast(*nested.array);
      }
      nb::list path;
      for (const std::variant<std::string, std::size_t>& step : nested.path) {
        if (const auto* key = std::get_if<std::string>(&step)) {
          path.append(nb::str(key->data(), key->size()));
        } else {
          path.append(nb::int_(std::get<std::size_t>(step)));
        }
      }
      payload["path"] = path;
      if (nested.kind == Kind::map) {
        payload["keys"] = map_payload(nested.changes);
      } else {
        payload["delta"] = delta_payload(nested.delta);
      }
      events.append(payload);
    }
    return events;
  }

  static void invoke(const QueuedEvent& event, const nb::object& callback,
                     const std::vector<byte>& before, const std::vector<byte>& after) {
    try {
      const nb::int_ observer(event.observer);
      if (event.deep) {
        nb::object result = callback(observer, deep_payload(event));
        (void)result;
      } else if (event.kind == Kind::map) {
        nb::object result = callback(observer, map_payload(event.changes));
        (void)result;
      } else if (event.kind == Kind::text || event.kind == Kind::array) {
        nb::object result = callback(observer, delta_payload(event.delta));
        (void)result;
      } else {
        nb::object result = callback(observer, nb::bytes(event.update.data(), event.update.size()),
                                     nb::bytes(before.data(), before.size()),
                                     nb::bytes(after.data(), after.size()));
        (void)result;
      }
    } catch (nb::python_error&) {
      // Same contract as pycrdt: an observer that raises does not break the writer.
      PyErr_Clear();
    }
  }

  DocMutex mutex_;
  Doc doc_;
  std::vector<std::unique_ptr<ObserverEntry>> observers_;
  std::deque<QueuedEvent> queue_;
  std::vector<byte> pending_before_;
  int last_observer_ = 0;
  // Set while a Python observer callback runs: pycrdt forbids writing from one.
  bool in_callback_ = false;
};

std::int32_t sticky_assoc(nb::handle data) {
  const Buffer buffer(data);
  const std::optional<ycpp::RelativePosition> position =
      ycpp::decode_relative_position(buffer.bytes());
  if (!position.has_value()) {
    throw nb::value_error("malformed data");
  }
  return position->assoc;
}

nb::str sticky_json(nb::handle data) {
  const Buffer buffer(data);
  const std::optional<ycpp::RelativePosition> position =
      ycpp::decode_relative_position(buffer.bytes());
  if (!position.has_value()) {
    throw nb::value_error("malformed data");
  }
  const std::string json = ycpp::relative_position_to_json(*position);
  return nb::str(json.data(), json.size());
}

nb::bytes sticky_from_json(nb::handle json) {
  const std::string text = nb::cast<std::string>(nb::str(json));
  const std::optional<ycpp::RelativePosition> position =
      ycpp::relative_position_from_json(text);
  if (!position.has_value()) {
    throw nb::value_error("malformed data");
  }
  const std::vector<byte> bytes = ycpp::encode_relative_position(*position);
  return nb::bytes(bytes.data(), bytes.size());
}

std::size_t LowMap::size() const {
  const Work work(doc_->mutex_);
  return ref_.size();
}

bool LowMap::contains(nb::handle key) const {
  const std::string_view name = to_key(key);
  const Work work(doc_->mutex_);
  return ref_.contains(name);
}

nb::object LowMap::get(nb::handle key) const {
  const std::string_view name = to_key(key);
  std::optional<Any> value;
  {
    const Work work(doc_->mutex_);
    value = ref_.get(name);
  }
  return value.has_value() ? from_any(*value) : nb::none();
}

namespace {

// One item read out of a container: a plain value, or a nested type that only a probe tells from
// a JSON value or a string of the same shape (a text's snapshot is its string).
struct LookedUp {
  int kind = 0;  // 0 missing, 1 value, 2 map, 3 text, 4 array
  std::optional<Any> value;
  MapRef map;
  TextRef text;
  ArrayRef array;
};

nb::tuple tag(LowDoc* doc, LookedUp& looked_up) {
  nb::object payload = nb::none();
  switch (looked_up.kind) {
    case 1:
      payload = from_any(*looked_up.value);
      break;
    case 2:
      payload = nb::cast(LowMap(doc, std::move(looked_up.map)));
      break;
    case 3:
      payload = nb::cast(LowText(doc, std::move(looked_up.text)));
      break;
    case 4:
      payload = nb::cast(LowArray(doc, std::move(looked_up.array)));
      break;
    default:
      break;
  }
  return nb::make_tuple(looked_up.kind, payload);
}

}

nb::tuple LowMap::lookup(nb::handle key) const {
  const std::string_view name = to_key(key);
  LookedUp looked_up;
  {
    const Work work(doc_->mutex_);
    looked_up.value = ref_.get(name);
    if (looked_up.value.has_value()) {
      looked_up.kind = 1;
      MapRef source = ref_;
      switch (looked_up.value->kind()) {
        case AnyKind::map:
          looked_up.map = source.map(name);
          if (looked_up.map.connected()) {
            looked_up.kind = 2;
          } else if (looked_up.text = ref_.child_text(name); looked_up.text.connected()) {
            looked_up.kind = 3;
          } else if (looked_up.array = ref_.child_array(name); looked_up.array.connected()) {
            looked_up.kind = 4;
          }
          break;
        case AnyKind::array:
          looked_up.array = ref_.child_array(name);
          if (looked_up.array.connected()) {
            looked_up.kind = 4;
          } else if (looked_up.map = source.map(name); looked_up.map.connected()) {
            looked_up.kind = 2;
          }
          break;
        case AnyKind::string:
          looked_up.text = ref_.child_text(name);
          if (looked_up.text.connected()) {
            looked_up.kind = 3;
          }
          break;
        default:
          break;
      }
    }
  }
  return tag(doc_, looked_up);
}

void LowMap::set(nb::handle key, nb::handle value) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  const Any converted = to_any(value);
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    (void)ref_.set(name, converted);
  }
  doc_->drain();
}

bool LowMap::erase(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  bool erased = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    erased = ref_.erase(name);
  }
  doc_->drain();
  return erased;
}

void LowMap::clear() {
  doc_->check_writable();
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    ref_.clear();
  }
  doc_->drain();
}

LowMap LowMap::child(nb::handle key) const {
  const std::string_view name = to_key(key);
  const Work work(doc_->mutex_);
  if (!ref_.contains(name)) {
    return LowMap(doc_, MapRef{});
  }
  MapRef ref = ref_;
  return LowMap(doc_, ref.map(name));
}

LowMap LowMap::make_child(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  MapRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    MapRef parent = ref_;
    child = parent.map(name);
  }
  doc_->drain();
  return LowMap(doc_, child);
}

nb::list LowMap::keys() const {
  std::vector<std::string> names;
  {
    const Work work(doc_->mutex_);
    ref_.for_each(&LowMap::collect_key, &names);
  }
  nb::list result;
  for (const std::string& name : names) {
    result.append(nb::str(name.data(), name.size()));
  }
  return result;
}

nb::dict LowMap::as_dict() const {
  std::vector<std::pair<std::string, Any>> entries;
  {
    const Work work(doc_->mutex_);
    ref_.for_each(&LowMap::collect_entry, &entries);
  }
  nb::dict result;
  for (const auto& [key, value] : entries) {
    result[nb::str(key.data(), key.size())] = from_any(value);
  }
  return result;
}

nb::str LowMap::to_json() const {
  std::string json;
  {
    const Work work(doc_->mutex_);
    json = ref_.to_json();
  }
  return nb::str(json.data(), json.size());
}

void LowMap::collect_key(void* raw, std::string_view key, const Any&) {
  auto* names = static_cast<std::vector<std::string>*>(raw);
  names->emplace_back(key);
}

void LowMap::collect_entry(void* raw, std::string_view key, const Any& value) {
  auto* entries = static_cast<std::vector<std::pair<std::string, Any>>*>(raw);
  entries->emplace_back(std::string(key), value);
}

AnyMap to_attributes(nb::handle attributes) {
  AnyMap result;
  if (attributes.is_none()) {
    return result;
  }
  if (!PyDict_Check(attributes.ptr())) {
    throw nb::type_error("Attributes must be a dict");
  }
  PyObject* key = nullptr;
  PyObject* value = nullptr;
  Py_ssize_t position = 0;
  while (PyDict_Next(attributes.ptr(), &position, &key, &value)) {
    result.entries.emplace_back(std::pmr::string(to_key(nb::borrow<nb::object>(key))),
                                to_any(nb::borrow<nb::object>(value)));
  }
  return result;
}

void check_text(const std::expected<void, Error>& result) {
  if (!result.has_value()) {
    throw nb::value_error(error_name(result.error()));
  }
}

std::size_t LowArray::length() const {
  const Work work(doc_->mutex_);
  return ref_.length();
}

nb::object LowArray::get(std::size_t index) const {
  std::optional<Any> value;
  {
    const Work work(doc_->mutex_);
    value = ref_.get(index);
  }
  return value.has_value() ? from_any(*value) : nb::none();
}

nb::tuple LowArray::lookup(std::size_t index) const {
  LookedUp looked_up;
  {
    const Work work(doc_->mutex_);
    looked_up.value = ref_.get(index);
    if (looked_up.value.has_value()) {
      looked_up.kind = 1;
      switch (looked_up.value->kind()) {
        case AnyKind::map:
          looked_up.map = ref_.child_map(index);
          if (looked_up.map.connected()) {
            looked_up.kind = 2;
          } else if (looked_up.text = ref_.child_text(index); looked_up.text.connected()) {
            looked_up.kind = 3;
          } else if (looked_up.array = ref_.child_array(index); looked_up.array.connected()) {
            looked_up.kind = 4;
          }
          break;
        case AnyKind::array:
          looked_up.array = ref_.child_array(index);
          if (looked_up.array.connected()) {
            looked_up.kind = 4;
          }
          break;
        case AnyKind::string:
          looked_up.text = ref_.child_text(index);
          if (looked_up.text.connected()) {
            looked_up.kind = 3;
          }
          break;
        default:
          break;
      }
    }
  }
  return tag(doc_, looked_up);
}

nb::list LowArray::slice(std::ptrdiff_t start, std::ptrdiff_t stop) const {
  std::vector<Any> values;
  {
    const Work work(doc_->mutex_);
    values = ref_.slice(start, stop);
  }
  nb::list items;
  for (const Any& value : values) {
    items.append(from_any(value));
  }
  return items;
}

void LowArray::insert(std::size_t index, nb::handle values) {
  doc_->check_writable();
  nb::object sequence = nb::steal<nb::object>(PySequence_Fast(values.ptr(), "values must be a sequence"));
  const Py_ssize_t size = PySequence_Fast_GET_SIZE(sequence.ptr());
  std::vector<Any> converted;
  converted.reserve(static_cast<std::size_t>(size));
  for (Py_ssize_t position = 0; position < size; ++position) {
    converted.push_back(to_any(nb::handle(PySequence_Fast_GET_ITEM(sequence.ptr(), position))));
  }
  bool inserted = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.insert(index, std::span<const Any>(converted.data(), converted.size()));
  }
  doc_->drain();
  if (!inserted) {
    throw nb::value_error("index out of bounds");
  }
}

void LowArray::insert_one(std::size_t index, nb::handle value) {
  doc_->check_writable();
  const Any converted = to_any(value);
  bool inserted = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.insert(index, std::span<const Any>(&converted, 1));
  }
  doc_->drain();
  if (!inserted) {
    throw nb::value_error("index out of bounds");
  }
}

void LowArray::append_one(nb::handle value) {
  doc_->check_writable();
  const Any converted = to_any(value);
  bool inserted = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.insert(ref_.length(), std::span<const Any>(&converted, 1));
  }
  doc_->drain();
  if (!inserted) {
    throw nb::value_error("index out of bounds");
  }
}

bool LowArray::erase(std::size_t index, std::size_t length) {
  doc_->check_writable();
  bool erased = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    erased = ref_.erase(index, length);
  }
  doc_->drain();
  return erased;
}

void LowArray::clear() {
  doc_->check_writable();
  const std::size_t total = length();
  if (total != 0) {
    (void)erase(0, total);
  }
}

nb::str LowArray::to_json() const {
  std::string text;
  {
    const Work work(doc_->mutex_);
    text = ref_.to_json();
  }
  return nb::str(text.data(), text.size());
}

nb::bytes LowArray::sticky_index(std::size_t index, std::int32_t assoc) const {
  std::optional<ycpp::RelativePosition> position;
  {
    const Work work(doc_->mutex_);
    position = ref_.sticky_index(index, assoc);
  }
  if (!position.has_value()) {
    throw nb::value_error("malformed data");
  }
  const std::vector<byte> bytes = ycpp::encode_relative_position(*position);
  return nb::bytes(bytes.data(), bytes.size());
}

LowMap LowArray::child_map(std::size_t index) const {
  const Work work(doc_->mutex_);
  return LowMap(doc_, ref_.child_map(index));
}

LowText LowArray::child_text(std::size_t index) const {
  const Work work(doc_->mutex_);
  return LowText(doc_, ref_.child_text(index));
}

LowArray LowArray::child_array(std::size_t index) const {
  const Work work(doc_->mutex_);
  return LowArray(doc_, ref_.child_array(index));
}

LowMap LowArray::insert_map(std::size_t index) {
  doc_->check_writable();
  MapRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    child = ref_.insert_map(index);
  }
  doc_->drain();
  return LowMap(doc_, child);
}

LowText LowArray::insert_text(std::size_t index) {
  doc_->check_writable();
  TextRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    child = ref_.insert_text(index);
  }
  doc_->drain();
  return LowText(doc_, child);
}

LowText LowMap::child_text(nb::handle key) const {
  const std::string_view name = to_key(key);
  const Work work(doc_->mutex_);
  return LowText(doc_, ref_.child_text(name));
}

LowArray LowMap::child_array(nb::handle key) const {
  const std::string_view name = to_key(key);
  const Work work(doc_->mutex_);
  return LowArray(doc_, ref_.child_array(name));
}

LowText LowMap::make_text(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  TextRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    child = ref_.text(name);
  }
  doc_->drain();
  return LowText(doc_, child);
}

LowArray LowMap::make_array(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  ArrayRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    child = ref_.array(name);
  }
  doc_->drain();
  return LowArray(doc_, child);
}

LowArray LowArray::insert_array(std::size_t index) {
  doc_->check_writable();
  ArrayRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    child = ref_.insert_array(index);
  }
  doc_->drain();
  return LowArray(doc_, child);
}

std::size_t LowText::length() const {
  const Work work(doc_->mutex_);
  return ref_.length();
}

nb::str LowText::to_string() const {
  std::string text;
  {
    const Work work(doc_->mutex_);
    text = ref_.to_string();
  }
  return nb::str(text.data(), text.size());
}

nb::bytes LowText::sticky_index(std::size_t index, std::int32_t assoc) const {
  std::optional<ycpp::RelativePosition> position;
  {
    const Work work(doc_->mutex_);
    position = ref_.sticky_index(index, assoc);
  }
  if (!position.has_value()) {
    throw nb::value_error("malformed data");
  }
  const std::vector<byte> bytes = ycpp::encode_relative_position(*position);
  return nb::bytes(bytes.data(), bytes.size());
}

nb::list LowText::to_delta() const {
  std::vector<Any> delta;
  {
    const Work work(doc_->mutex_);
    delta = ref_.to_delta();
  }
  nb::list items;
  for (const Any& item : delta) {
    items.append(delta_op(item));
  }
  return items;
}

void LowText::insert(std::size_t index, nb::handle value, nb::handle attributes) {
  doc_->check_writable();
  const std::string_view text = utf8(value);
  // No attributes means "inherit the run's formatting", like Yjs; a dict, even {}, replaces them.
  // The conversion has to happen before Work, which drops the GIL on free-threaded builds.
  const bool inherit = attributes.is_none();
  const AnyMap explicit_attributes = inherit ? AnyMap{} : to_attributes(attributes);
  std::expected<void, Error> result;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    result = inherit ? ref_.insert(index, text)
                     : ref_.insert(index, text, explicit_attributes);
  }
  doc_->drain();
  check_text(result);
}

void LowText::insert_embed(std::size_t index, nb::handle value, nb::handle attributes) {
  doc_->check_writable();
  const Any embed = to_any(value);
  // YText.insertEmbed passes `attributes || {}`, so an embed never inherits the run's formatting.
  // Converted before Work, which drops the GIL on free-threaded builds.
  const AnyMap embed_attributes = to_attributes(attributes);
  std::expected<void, Error> result;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    result = ref_.insert_embed(index, embed, embed_attributes);
  }
  doc_->drain();
  check_text(result);
}

void LowText::erase(std::size_t index, std::size_t length) {
  doc_->check_writable();
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    ref_.erase(index, length);
  }
  doc_->drain();
}

void LowText::format(std::size_t index, std::size_t length, nb::handle attributes) {
  doc_->check_writable();
  const AnyMap attrs = to_attributes(attributes);
  std::expected<void, Error> result;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    result = ref_.format(index, length, attrs);
  }
  doc_->drain();
  check_text(result);
}

Any exact_number(nb::handle value) {
  if (!PyBool_Check(value.ptr()) && PyLong_Check(value.ptr())) {
    const long long number = PyLong_AsLongLong(value.ptr());
    if (number == -1 && PyErr_Occurred()) {
      throw nb::python_error();
    }
    return Any(static_cast<std::int64_t>(number));
  }
  return to_any(value);
}

// Text deltas carry integer counts (`retain`, `delete`); turning them into doubles, as to_any does
// for map values, makes the engine reject the delta as malformed.
Any delta_item(nb::handle item) {
  if (!PyDict_Check(item.ptr())) {
    return to_any(item);
  }
  AnyMap map;
  PyObject* key = nullptr;
  PyObject* value = nullptr;
  Py_ssize_t position = 0;
  while (PyDict_Next(item.ptr(), &position, &key, &value)) {
    map.entries.emplace_back(std::pmr::string(to_key(nb::borrow<nb::object>(key))),
                             exact_number(nb::borrow<nb::object>(value)));
  }
  return Any(std::move(map));
}

void LowText::apply_delta(nb::handle delta, bool sanitize) {
  doc_->check_writable();
  std::vector<Any> operations;
  if (!PyList_Check(delta.ptr())) {
    throw nb::type_error("Delta must be a list");
  }
  const Py_ssize_t size = PySequence_Size(delta.ptr());
  for (Py_ssize_t index = 0; index < size; ++index) {
    nb::object item = nb::steal<nb::object>(PySequence_GetItem(delta.ptr(), index));
    operations.push_back(delta_item(item));
  }
  std::expected<void, Error> result;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    result = ref_.apply_delta(operations, sanitize);
  }
  doc_->drain();
  check_text(result);
}

std::size_t LowText::cleanup_formatting() {
  doc_->check_writable();
  std::size_t removed = 0;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    removed = ref_.cleanup_formatting();
  }
  doc_->drain();
  return removed;
}

}  // namespace

NB_MODULE(_ycpp, module) {
  using namespace nb::literals;

  module.def("sticky_assoc", &sticky_assoc, "data"_a);
  module.def("sticky_json", &sticky_json, "data"_a);
  module.def("sticky_from_json", &sticky_from_json, "json"_a);

  nb::class_<LowDoc>(module, "Doc")
      .def(nb::init<std::uint64_t, bool>(), "client_id"_a, "gc"_a = true)
      .def("client_id", &LowDoc::client_id)
      .def("state", &LowDoc::state)
      .def("update", &LowDoc::update, "state"_a.none() = nb::none())
      .def("apply_update", &LowDoc::apply_update, "update"_a)
      .def("get_map", &LowDoc::get_map, "name"_a)
      .def("get_text", &LowDoc::get_text, "name"_a)
      .def("get_array", &LowDoc::get_array, "name"_a)
      .def("observe", &LowDoc::observe, "callback"_a)
      .def("observe_map", &LowDoc::observe_map, "map"_a, "callback"_a)
      .def("observe_text", &LowDoc::observe_text, "text"_a, "callback"_a)
      .def("observe_array", &LowDoc::observe_array, "array"_a, "callback"_a)
      .def("observe_deep_map", &LowDoc::observe_deep_map, "map"_a, "callback"_a)
      .def("observe_deep_text", &LowDoc::observe_deep_text, "text"_a, "callback"_a)
      .def("observe_deep_array", &LowDoc::observe_deep_array, "array"_a, "callback"_a)
      .def("sticky_offset", &LowDoc::sticky_offset, "data"_a)
      .def("unobserve", &LowDoc::unobserve, "observer"_a);

  nb::class_<LowMap>(module, "MapRef")
      .def("connected", &LowMap::connected)
      .def("same_as", &LowMap::same_as, "other"_a)
      .def("__len__", &LowMap::size)
      .def("size", &LowMap::size)
      .def("contains", &LowMap::contains, "key"_a)
      .def("get", &LowMap::get, "key"_a)
      .def("lookup", &LowMap::lookup, "key"_a)
      .def("set", &LowMap::set, "key"_a, "value"_a.none())
      .def("erase", &LowMap::erase, "key"_a)
      .def("clear", &LowMap::clear)
      .def("child", &LowMap::child, "key"_a)
      .def("make_child", &LowMap::make_child, "key"_a)
      .def("child_text", &LowMap::child_text, "key"_a)
      .def("child_array", &LowMap::child_array, "key"_a)
      .def("make_text", &LowMap::make_text, "key"_a)
      .def("make_array", &LowMap::make_array, "key"_a)
      .def("keys", &LowMap::keys)
      .def("as_dict", &LowMap::as_dict)
      .def("to_json", &LowMap::to_json);

  nb::class_<LowArray>(module, "ArrayRef")
      .def("connected", &LowArray::connected)
      .def("same_as", &LowArray::same_as, "other"_a)
      .def("__len__", &LowArray::length)
      .def("length", &LowArray::length)
      .def("get", &LowArray::get, "index"_a)
      .def("lookup", &LowArray::lookup, "index"_a)
      .def("insert_one", &LowArray::insert_one, "index"_a, "value"_a.none())
      .def("append_one", &LowArray::append_one, "value"_a.none())
      .def("slice", &LowArray::slice, "start"_a, "stop"_a)
      .def("child_map", &LowArray::child_map, "index"_a)
      .def("child_text", &LowArray::child_text, "index"_a)
      .def("child_array", &LowArray::child_array, "index"_a)
      .def("insert_map", &LowArray::insert_map, "index"_a)
      .def("insert_text", &LowArray::insert_text, "index"_a)
      .def("insert_array", &LowArray::insert_array, "index"_a)
      .def("insert", &LowArray::insert, "index"_a, "values"_a)
      .def("erase", &LowArray::erase, "index"_a, "length"_a)
      .def("clear", &LowArray::clear)
      .def("sticky_index", &LowArray::sticky_index, "index"_a, "assoc"_a = -1)
      .def("to_json", &LowArray::to_json);

  nb::class_<LowText>(module, "TextRef")
      .def("connected", &LowText::connected)
      .def("same_as", &LowText::same_as, "other"_a)
      .def("__len__", &LowText::length)
      .def("length", &LowText::length)
      .def("__str__", &LowText::to_string)
      .def("to_string", &LowText::to_string)
      .def("to_delta", &LowText::to_delta)
      .def("insert", &LowText::insert, "index"_a, "value"_a, "attributes"_a.none() = nb::none())
      .def("insert_embed", &LowText::insert_embed, "index"_a, "value"_a,
           "attributes"_a.none() = nb::none())
      .def("erase", &LowText::erase, "index"_a, "length"_a)
      .def("format", &LowText::format, "index"_a, "length"_a, "attributes"_a.none() = nb::none())
      .def("apply_delta", &LowText::apply_delta, "delta"_a, "sanitize"_a = true)
      .def("cleanup_formatting", &LowText::cleanup_formatting)
      .def("sticky_index", &LowText::sticky_index, "index"_a, "assoc"_a = -1);
}
