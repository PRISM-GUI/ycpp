// nanobind core of the ycpp Python package: a thin, thread-safe facade over ycpp::Doc and
// ycpp::MapRef. All the pycrdt-shaped API lives in the Python layer (ycpp/_*.py).
#include <chrono>
#include <exception>
#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>

#include <ycpp/any.hpp>
#include <ycpp/array.hpp>
#include <ycpp/content.hpp>
#include <ycpp/doc.hpp>
#include <ycpp/encoding.hpp>
#include <ycpp/map.hpp>
#include <ycpp/snapshot.hpp>
#include <ycpp/state_vector.hpp>
#include <ycpp/text.hpp>
#include <ycpp/undo_manager.hpp>
#include <ycpp/xml.hpp>

#include <atomic>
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
#include <thread>
#include <unordered_map>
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
using ycpp::ID;
using ycpp::MapAction;
using ycpp::MapChange;
using ycpp::MapRef;
using ycpp::PathStep;
using ycpp::StateVector;
using ycpp::SubdocsEvent;
using ycpp::TextRef;
using ycpp::XmlElementRef;
using ycpp::XmlEvent;
using ycpp::XmlFragmentRef;
using ycpp::XmlKind;
using ycpp::XmlNodeRef;
using ycpp::XmlTextRef;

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

// Declared here because the xml low classes below take attribute dicts; defined with the rest.
AnyMap to_attributes(nb::handle attributes);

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
class LowXmlFragment;
class LowXmlElement;
class LowXmlText;
class LowIdSet;
class LowSnapshot;
class LowStackItem;
class LowUndoManager;

// What a queued event, or an observer, belongs to.
enum class Kind { document, map, text, array, subdocs, xml_fragment, xml_element, xml_text };

struct Ctx {
  LowDoc* owner = nullptr;
  int id = 0;
};

// An error raised by a Python callable that ycpp calls back (the undo manager's timestamp) must not
// unwind through ycpp: the call can come from a transaction guard's destructor, and an exception
// leaving a destructor terminates the process (it did on macOS and Windows). The callback keeps the
// error here, and the Work section around the call raises it once it is safe.
inline thread_local std::exception_ptr deferred_error;

// With another exception already on its way out, that one wins and the kept error is dropped:
// left behind, it would surface from some later, unrelated call.
inline void raise_deferred_error() {
  std::exception_ptr error = std::exchange(deferred_error, nullptr);
  if (error && std::uncaught_exceptions() == 0) std::rethrow_exception(error);
}

#if defined(NB_FREE_THREADED)
using DocMutex = nb::ft_mutex;
using DocLock = nb::ft_lock_guard;

// The document a timestamp callable is running under, on this thread. That callable runs inside the
// transaction cleanup with the document locked, so a call back into the same document would deadlock
// on the non-recursive mutex; Work refuses it instead, before touching anything.
inline thread_local const DocMutex* timestamp_document = nullptr;

struct TimestampScope {
  explicit TimestampScope(const DocMutex* mutex) : previous_(timestamp_document) {
    timestamp_document = mutex;
  }
  ~TimestampScope() { timestamp_document = previous_; }
  TimestampScope(const TimestampScope&) = delete;
  TimestampScope& operator=(const TimestampScope&) = delete;

private:
  const DocMutex* previous_;
};

inline DocMutex& checked(DocMutex& mutex) {
  if (timestamp_document == &mutex) {
    throw std::runtime_error(
        "a timestamp callable cannot use the document it is called from: it runs with the document "
        "lock held");
  }
  return mutex;
}

// The mutex is held for every call into the Doc, and it is taken with the GIL already released:
// no thread ever waits for a Doc while blocking Python, and no Python object is touched inside the
// critical section. Unlocking happens before the GIL is reacquired (member order).
class Work {
public:
  explicit Work(DocMutex& mutex) : release_(), lock_(checked(mutex)) {}
  // Thrown from the body, the members still unwind: the lock goes, then the GIL comes back.
  ~Work() noexcept(false) { raise_deferred_error(); }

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
  ~Work() noexcept(false) { raise_deferred_error(); }
  Work(const Work&) = delete;
  Work& operator=(const Work&) = delete;
};
#endif

// Whatever an exit guard needs to run, run when the scope is left, exception or not.
template <typename Exit>
struct ScopeExit {
  Exit exit;
  ~ScopeExit() { exit(); }
};

template <typename Exit>
ScopeExit<Exit> on_scope_exit(Exit exit) {
  return ScopeExit<Exit>{std::move(exit)};
}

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
  void set_doc(nb::handle key, LowDoc& value);
  bool erase(nb::handle key);
  void clear();
  LowMap child(nb::handle key) const;
  LowMap make_child(nb::handle key);
  LowText child_text(nb::handle key) const;
  LowArray child_array(nb::handle key) const;
  LowText make_text(nb::handle key);
  LowArray make_array(nb::handle key);
  LowXmlFragment make_xml_fragment(nb::handle key);
  LowXmlFragment child_xml_fragment(nb::handle key) const;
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
  // to_delta with every embedded shared type as a live handle, resolved in one walk.
  nb::list delta() const;
  void insert(std::size_t index, nb::handle value, nb::handle attributes);
  void insert_embed(std::size_t index, nb::handle value, nb::handle attributes);
  LowMap insert_map(std::size_t index);
  LowText insert_text(std::size_t index);
  LowArray insert_array(std::size_t index);
  // The shared type embedded at `index`: a Map, Text or Array handle, None for a plain value.
  nb::object embed(std::size_t index) const;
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
  LowXmlFragment insert_xml_fragment(std::size_t index);
  LowXmlFragment child_xml_fragment(std::size_t index) const;
  void insert(std::size_t index, nb::handle values);
  void insert_one(std::size_t index, nb::handle value);
  void insert_doc(std::size_t index, LowDoc& value);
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

// A shared type as an xml node: the fragment half of an element, a root fragment, or a text.
class LowXmlFragment {
public:
  LowXmlFragment() = default;
  LowXmlFragment(LowDoc* doc, XmlFragmentRef ref) : doc_(doc), ref_(std::move(ref)) {}

  LowDoc& doc() const { return *doc_; }
  const XmlFragmentRef& ref() const { return ref_; }
  bool connected() const { return ref_.connected(); }
  bool same_as(const LowXmlFragment& other) const { return ref_.same_as(other.ref_); }

  nb::str kind() const;
  nb::str get_string() const;
  nb::object parent() const;
  nb::str key() const;
  std::size_t length() const;
  nb::object get(std::size_t index) const;
  nb::object insert_str(std::size_t index, nb::handle text);
  nb::object insert_element(std::size_t index, nb::handle tag);
  void remove_range(std::ptrdiff_t start, std::ptrdiff_t stop);

private:
  LowDoc* doc_ = nullptr;
  XmlFragmentRef ref_;
};

class LowXmlElement {
public:
  LowXmlElement() = default;
  LowXmlElement(LowDoc* doc, XmlElementRef ref) : doc_(doc), ref_(std::move(ref)) {}

  LowDoc& doc() const { return *doc_; }
  const XmlElementRef& ref() const { return ref_; }
  bool connected() const { return ref_.connected(); }
  bool same_as(const LowXmlElement& other) const { return ref_.same_as(other.ref_); }

  nb::str kind() const;
  nb::str get_string() const;
  nb::object parent() const;
  nb::str key() const;
  std::size_t length() const;
  nb::object get(std::size_t index) const;
  nb::object insert_str(std::size_t index, nb::handle text);
  nb::object insert_element(std::size_t index, nb::handle tag);
  void remove_range(std::ptrdiff_t start, std::ptrdiff_t stop);
  nb::str tag() const;
  nb::object attribute(nb::handle key) const;
  void insert_attribute(nb::handle key, nb::handle value);
  bool remove_attribute(nb::handle key);
  nb::list attributes() const;

private:
  LowDoc* doc_ = nullptr;
  XmlElementRef ref_;
};

class LowXmlText {
public:
  LowXmlText() = default;
  LowXmlText(LowDoc* doc, XmlTextRef ref) : doc_(doc), ref_(std::move(ref)) {}

  LowDoc& doc() const { return *doc_; }
  const XmlTextRef& ref() const { return ref_; }
  bool connected() const { return ref_.connected(); }
  bool same_as(const LowXmlText& other) const { return ref_.same_as(other.ref_); }

  nb::str kind() const;
  nb::str get_string() const;
  nb::object parent() const;
  nb::str key() const;
  std::size_t length() const;
  void insert(std::size_t index, nb::handle value, nb::handle attributes);
  nb::object insert_embed(std::size_t index, nb::handle value, nb::handle attributes);
  nb::object insert_type(std::size_t index, nb::handle kind, nb::handle name);
  void format(std::ptrdiff_t start, std::ptrdiff_t stop, nb::handle attributes);
  nb::list diff() const;
  void remove_range(std::ptrdiff_t start, std::ptrdiff_t stop);
  nb::object attribute(nb::handle key) const;
  void insert_attribute(nb::handle key, nb::handle value);
  bool remove_attribute(nb::handle key);
  nb::list attributes() const;

private:
  LowDoc* doc_ = nullptr;
  XmlTextRef ref_;
};

// The low wrapper for a node, whatever kind it is.
nb::object xml_wrapper(LowDoc* doc, const XmlNodeRef& node);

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
  // The origin of the transaction that queued it: the observer runs after that transaction ended,
  // so the document no longer carries it when the callback asks.
  std::int64_t origin = 0;
  bool origin_absent = true;
  std::vector<byte> update;
  std::vector<QueuedChange> changes;
  std::vector<Any> delta;
  bool children_changed = false;
  std::vector<std::string> attributes_changed;
  // The nodes an xml delta inserts, in the order its placeholders appear.
  std::vector<XmlNodeRef> nodes;
  std::vector<std::string> added;
  std::vector<std::string> removed;
  std::vector<std::string> loaded;
  // One changed type as a deep observer sees it: a target handle, the path from the observed type
  // to it, and the keys or delta of that change.
  struct Nested {
    Kind kind = Kind::map;
    bool children_changed = false;
    std::optional<LowMap> map;
    std::optional<LowText> text;
    std::optional<LowArray> array;
    std::optional<LowXmlFragment> xml_fragment;
    std::optional<LowXmlElement> xml_element;
    std::optional<LowXmlText> xml_text;
    std::vector<std::variant<std::string, std::size_t>> path;
    std::vector<QueuedChange> changes;
    std::vector<Any> delta;
    std::vector<XmlNodeRef> nodes;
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
  XmlFragmentRef xml_fragment;
  XmlElementRef xml_element;
  XmlTextRef xml_text;
  std::unique_ptr<Ctx> context;
};

// One document has one lock and one event queue, however many Python handles reach it: a subdocument
// is wrapped again on every lookup, and an observer registered through one handle has to hear about
// an edit made through another.
struct DocRuntime {
  DocMutex mutex;
  std::deque<QueuedEvent> queue;
  std::vector<byte> pending_before;
  std::size_t doc_observers = 0;
  // Set while a Python observer callback of this document runs on the current thread: pycrdt
  // forbids writing from one. One thread delivers at a time, so an id is enough.
  std::atomic<std::thread::id> callback_thread{};
  // The thread currently delivering this document's queued events, empty when there is none.
  std::thread::id draining{};
  // The origin of the event being delivered, read by the Python transaction an observer exposes.
  std::int64_t event_origin = 0;
  bool event_origin_absent = true;
};

class LowDoc;

namespace {

std::mutex runtime_registry_mutex;
std::unordered_map<const Doc*, std::weak_ptr<DocRuntime>> runtime_registry;

std::shared_ptr<DocRuntime> runtime_for(const Doc* doc) {
  const std::lock_guard<std::mutex> lock(runtime_registry_mutex);
  std::weak_ptr<DocRuntime>& slot = runtime_registry[doc];
  std::shared_ptr<DocRuntime> runtime = slot.lock();
  if (runtime == nullptr) {
    runtime = std::make_shared<DocRuntime>();
    slot = runtime;
  }
  return runtime;
}

void forget_runtime(const Doc* doc, const std::shared_ptr<DocRuntime>& runtime) {
  const std::lock_guard<std::mutex> lock(runtime_registry_mutex);
  const auto found = runtime_registry.find(doc);
  // Only the last handle of a document drops its entry, so an address a new document reuses never
  // finds a block left behind by the old one.
  if (found != runtime_registry.end() && runtime.use_count() <= 1) {
    runtime_registry.erase(found);
  }
}

// Observer ids are unique across every handle of every document, so the handle that delivers a
// queued event can tell whose observer it belongs to.
std::mutex owner_registry_mutex;
std::unordered_map<int, LowDoc*> owner_registry;
std::atomic<int> next_observer_id{0};

void register_owner(int id, LowDoc* owner) {
  const std::lock_guard<std::mutex> lock(owner_registry_mutex);
  owner_registry[id] = owner;
}

void forget_owner(int id) {
  const std::lock_guard<std::mutex> lock(owner_registry_mutex);
  owner_registry.erase(id);
}

LowDoc* owner_of(int id) {
  const std::lock_guard<std::mutex> lock(owner_registry_mutex);
  const auto found = owner_registry.find(id);
  return found == owner_registry.end() ? nullptr : found->second;
}

}

class LowDoc {
  friend class LowMap;
  friend class LowArray;
  friend class LowText;
  friend class LowXmlFragment;
  friend class LowXmlElement;
  friend class LowXmlText;
  friend class LowUndoManager;

public:
  LowDoc(std::uint64_t client_id, bool gc)
      : doc_(std::make_shared<Doc>(client_id, gc)), runtime_(runtime_for(doc_.get())),
        mutex_(runtime_->mutex), queue_(runtime_->queue),
        pending_before_(runtime_->pending_before), callback_thread_(runtime_->callback_thread),
        draining_(runtime_->draining) {}
  // A document a parent document owns (a subdocument): the wrapper shares that lifetime, and the
  // lock and the queue of every other handle on that document.
  explicit LowDoc(std::shared_ptr<Doc> doc)
      : doc_(std::move(doc)), runtime_(runtime_for(doc_.get())), mutex_(runtime_->mutex),
        queue_(runtime_->queue), pending_before_(runtime_->pending_before),
        callback_thread_(runtime_->callback_thread), draining_(runtime_->draining) {}

  LowDoc(const LowDoc&) = delete;
  LowDoc& operator=(const LowDoc&) = delete;

  ~LowDoc() {
    // Disconnecting is a mutation of the C++ document, so it happens under the same lock every other
    // call takes: a thread inside apply_update must never see an observer array change under it.
    const DocLock guard(mutex_);
    for (const std::unique_ptr<ObserverEntry>& entry : observers_) {
      if (entry->kind == Kind::document && runtime_->doc_observers > 0) {
        --runtime_->doc_observers;
      }
      forget_owner(entry->id);
      entry->connection.disconnect();
    }
    // A block that never ended would keep the document's transaction open for ever: no later write
    // would commit. Drop the guards here, under the lock their finish_local needs.
    guards_.clear();
    forget_runtime(doc_.get(), runtime_);
  }

  std::uint64_t client_id() const { return doc_->client_id(); }

  // Every root type the document knows, whether written here or first seen in an update.
  nb::list root_names() {
    std::vector<std::string> names;
    {
      Work work(mutex_);
      names = doc_->root_names();
    }
    nb::list out;
    for (const std::string& name : names) {
      out.append(nb::str(name.data(), name.size()));
    }
    return out;
  }

  // The same roots with their type tags, so a handle can wrap a root it did not create.
  nb::list root_types() {
    std::vector<std::pair<std::string, std::uint32_t>> roots;
    {
      Work work(mutex_);
      roots = doc_->root_types();
    }
    nb::list out;
    for (const auto& [name, kind] : roots) {
      out.append(nb::make_tuple(nb::str(name.data(), name.size()), kind));
    }
    return out;
  }

  // The document itself, so a parent can store this one as a subdocument.
  const std::shared_ptr<Doc>& shared() const { return doc_; }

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
      encoded = doc_->encode_state_as_update();
    } else {
      const Buffer buffer(state);
      Work work(mutex_);
      const std::span<const byte> bytes = buffer.bytes();
      Decoder decoder(bytes);
      std::expected<StateVector, Error> vector = StateVector::decode(decoder);
      if (!vector.has_value()) {
        throw nb::value_error("Cannot decode state");
      }
      if (!decoder.done()) {
        throw nb::value_error("Cannot decode state");
      }
      encoded = doc_->encode_state_as_update(*vector);
    }
    drain();
    return nb::bytes(encoded.data(), encoded.size());
  }

  void apply_update(nb::handle update) {
    check_writable();
    const Buffer buffer(update);
    std::optional<Error> failure;
    {
      Work work(mutex_);
      capture_before();
      const std::span<const byte> bytes = buffer.bytes();
      const std::expected<void, Error> applied = doc_->apply_update(bytes);
      if (!applied.has_value()) {
        failure = applied.error();
      }
    }
    drain();
    if (failure.has_value()) {
      throw nb::value_error("Cannot decode update");
    }
  }

  LowMap get_map(nb::handle name) {
    const std::string_view root = to_key(name);
    MapRef ref;
    {
      Work work(mutex_);
      ref = doc_->map(root);
    }
    return LowMap(this, ref);
  }

  int observe(nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::document);
    entry->connection = doc_->on_update(&LowDoc::on_doc_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  LowText get_text(nb::handle name) {
    const std::string_view root = to_key(name);
    TextRef ref;
    {
      Work work(mutex_);
      ref = doc_->text(root);
    }
    return LowText(this, ref);
  }

  LowArray get_array(nb::handle name) {
    const std::string_view root = to_key(name);
    ArrayRef ref;
    {
      Work work(mutex_);
      ref = doc_->array(root);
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

  int observe_subdocs(nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::subdocs);
    entry->connection = doc_->observe_subdocs(&LowDoc::on_subdocs_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  LowXmlFragment get_or_insert_xml_fragment(nb::handle name) {
    const std::string_view root = to_key(name);
    XmlFragmentRef ref;
    {
      Work work(mutex_);
      ref = doc_->xml_fragment(root);
    }
    return LowXmlFragment(this, ref);
  }

  int observe_xml(LowXmlFragment fragment, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::xml_fragment);
    entry->xml_fragment = fragment.ref();
    if (!entry->xml_fragment.connected()) {
      return 0;
    }
    entry->connection = entry->xml_fragment.observe(&LowDoc::on_xml_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_xml(LowXmlElement element, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::xml_element);
    entry->xml_element = element.ref();
    if (!entry->xml_element.connected()) {
      return 0;
    }
    entry->connection = entry->xml_element.observe(&LowDoc::on_xml_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_xml(LowXmlText text, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::xml_text);
    entry->xml_text = text.ref();
    if (!entry->xml_text.connected()) {
      return 0;
    }
    entry->connection = entry->xml_text.observe(&LowDoc::on_xml_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_deep_xml(LowXmlFragment fragment, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::xml_fragment);
    entry->deep = true;
    entry->xml_fragment = fragment.ref();
    if (!entry->xml_fragment.connected()) {
      return 0;
    }
    entry->connection =
        entry->xml_fragment.observe_deep(&LowDoc::on_deep_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_deep_xml(LowXmlElement element, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::xml_element);
    entry->deep = true;
    entry->xml_element = element.ref();
    if (!entry->xml_element.connected()) {
      return 0;
    }
    entry->connection =
        entry->xml_element.observe_deep(&LowDoc::on_deep_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  int observe_deep_xml(LowXmlText text, nb::object callback) {
    DocLock guard(mutex_);
    std::unique_ptr<ObserverEntry> entry = make_entry(callback, Kind::xml_text);
    entry->deep = true;
    entry->xml_text = text.ref();
    if (!entry->xml_text.connected()) {
      return 0;
    }
    entry->connection = entry->xml_text.observe_deep(&LowDoc::on_deep_update, entry->context.get());
    observers_.push_back(std::move(entry));
    return observers_.back()->id;
  }

  nb::str guid() const { return nb::str(doc_->guid().data(), doc_->guid().size()); }

  void set_guid(nb::handle guid) {
    if (!PyUnicode_Check(guid.ptr())) {
      throw nb::value_error("guid must be a string");
    }
    doc_->set_guid(utf8(guid));
  }

  bool should_load() const { return doc_->should_load(); }
  void set_should_load(bool value) { doc_->set_should_load(value); }

  // The origin every local transaction carries while a Python transaction block is open; None
  // clears it. Yjs reads it off the one transaction wrapping the block, this document has one
  // transaction per write.
  void set_local_origin(nb::handle origin);

  // A Python transaction block opens one native transaction that every call inside the block joins,
  // so the block becomes one update and one event batch, as Yjs transact. The token names that
  // guard, so end_transaction commits exactly the block it belongs to.
  std::uint64_t begin_transaction();

  // Commits the native transaction `token` names, if it is still open, then delivers its queued
  // events. A token that never opened or already closed commits nothing.
  void end_transaction(std::uint64_t token);

  // The document's snapshot, copied out of the document's own buffers so it outlives it.
  LowSnapshot snapshot_copy();

  // The origin of the transaction that queued the most recent event, as the observsers of that
  // event must see it: the Python token a transaction carried, or None for a write with no origin.
  nb::object event_origin() const;

  // A new document restored to the snapshot, with this document's client id, gc setting and guid.
  std::unique_ptr<LowDoc> restore_snapshot(LowSnapshot& snapshot);
  bool auto_load() const { return doc_->auto_load(); }
  void set_auto_load(bool value) { doc_->set_auto_load(value); }
  bool is_destroyed() const { return doc_->is_destroyed(); }

  void load() {
    {
      Work work(mutex_);
      doc_->load();
    }
    drain();
  }

  void destroy() {
    {
      Work work(mutex_);
      doc_->destroy();
    }
    drain();
  }

  // A pycrdt observer runs inside a read-only transaction: the document may not be written until
  // the callback has returned, on the thread running it. A callback another thread is running does
  // not make this thread's writes read-only.
  void check_writable() const {
    if (callback_thread_.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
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
          ycpp::decode_relative_position(buffer.bytes(), doc_->memory());
      if (position.has_value()) {
        const std::optional<ycpp::AbsolutePosition> absolute = doc_->absolute_position(*position);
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
        if ((*entry)->kind == Kind::document && runtime_->doc_observers > 0) {
          --runtime_->doc_observers;
        }
        forget_owner((*entry)->id);
        (*entry)->connection.disconnect();
        observers_.erase(entry);
        return;
      }
    }
  }

  // Marks the current thread as running an observer callback of this document, and clears the mark
  // on the way out, including when payload construction or the callback throws.
  struct CallbackScope {
    explicit CallbackScope(std::atomic<std::thread::id>& thread) : thread_(thread) {
      thread_.store(std::this_thread::get_id());
    }
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;
    ~CallbackScope() { thread_.store(std::thread::id{}); }

  private:
    std::atomic<std::thread::id>& thread_;
  };

  void drain() {
    if (!begin_delivery()) {
      // Another thread, or an enclosing drain on this one, owns the queue: it delivers the events
      // just queued, in enqueue order, so one document never runs two observers at the same time.
      return;
    }
    const auto end_delivery = on_scope_exit([this] {
      DocLock guard(mutex_);
      if (draining_ == std::this_thread::get_id()) {
        draining_ = std::thread::id{};
      }
    });
    for (;;) {
      QueuedEvent event;
      {
        DocLock guard(mutex_);
        if (queue_.empty()) {
          // Released here, in the same critical section as the emptiness check: a writer that
          // queues after this point takes over the delivery itself.
          draining_ = std::thread::id{};
          return;
        }
        event = std::move(queue_.front());
        queue_.pop_front();
      }
      deliver(event);
    }
  }

  // Hands one queued event to its observer, whichever handle on this document registered it: every
  // handle shares the queue, so the one that drains finds events that are not its own.
  void deliver(const QueuedEvent& event) {
    nb::object callback;
    std::vector<byte> before;
    std::vector<byte> after;
    {
      // Another thread can unobserve between looking the entry up and calling it: the lookup and the
      // copy of the callback that keeps it alive both happen under the document lock.
      const DocLock guard(mutex_);
      ObserverEntry* entry = resolve_entry(event.observer);
      if (entry == nullptr) {
        return;
      }
      callback = entry->callback;
      if (event.kind == Kind::document) {
        before = pending_before_;
        after = encode_state();
      }
      runtime_->event_origin = event.origin;
      runtime_->event_origin_absent = event.origin_absent;
    }
    // An observer that leaves through an exception must not leave the document read-only.
    const CallbackScope scope(callback_thread_);
    invoke(event, callback, before, after);
  }

  // Called with the document lock held. Observer ids are unique across every handle, so an event
  // queued by a subdocument handle may name an entry another handle owns: every handle of one
  // document shares the same lock, so its entry list is safe to read here.
  ObserverEntry* resolve_entry(int id) {
    ObserverEntry* entry = find_entry(id);
    if (entry != nullptr) {
      return entry;
    }
    LowDoc* owner = owner_of(id);
    return owner == nullptr ? nullptr : owner->find_entry(id);
  }

  // The thread that delivers a document's callbacks; empty when no thread does.
  bool begin_delivery() {
    DocLock guard(mutex_);
    if (draining_ != std::thread::id{}) {
      return false;
    }
    draining_ = std::this_thread::get_id();
    return true;
  }

  // Mutation helpers, called with the mutex held.
  void capture_before() {
    if (has_doc_observers()) {
      pending_before_ = encode_state();
    }
  }

  // Queues one event, remembering whose transaction it came from: the observer it reaches runs
  // after that transaction has ended, so the origin cannot be read off the document then.
  void enqueue(QueuedEvent event) {
    capture_origin(event);
    queue_.push_back(std::move(event));
  }

  // Called with the document lock held, while the transaction being dispatched is still open.
  void capture_origin(QueuedEvent& event) {
    const Any& origin = doc_->origin();
    event.origin_absent = origin.kind() != AnyKind::integer;
    if (!event.origin_absent) {
      event.origin = origin.as_integer();
    }
  }

  void queue_doc_event(int id, std::span<const byte> update) {
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::document;
    event.update.assign(update.begin(), update.end());
    enqueue(std::move(event));
  }

  void queue_text_event(int id, std::span<const Any> delta) {
    if (delta.empty()) {
      return;
    }
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::text;
    event.delta.assign(delta.begin(), delta.end());
    enqueue(std::move(event));
  }

  void queue_array_event(int id, std::span<const Any> delta) {
    if (delta.empty()) {
      return;
    }
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::array;
    event.delta.assign(delta.begin(), delta.end());
    enqueue(std::move(event));
  }

  static std::size_t delta_count(const Any& value) {
    return value.kind() == AnyKind::integer
               ? static_cast<std::size_t>(value.as_integer())
               : static_cast<std::size_t>(value.as_real());
  }

  // An xml delta names an inserted node with a `{}` placeholder: the walk pairs each one with the
  // child it stands for, so a reader gets a handle that renders.
  static void collect_nodes(const XmlFragmentRef& children, std::span<const Any> delta,
                            std::vector<XmlNodeRef>& out) {
    std::size_t cursor = 0;
    for (const Any& operation : delta) {
      if (operation.kind() != AnyKind::map) {
        continue;
      }
      for (const auto& [key, value] : operation.as_map().entries) {
        if (key == "retain") {
          cursor += delta_count(value);
        } else if (key == "insert" && value.kind() == AnyKind::array) {
          for (const Any& inserted : value.as_array().items) {
            (void)inserted;
            const std::optional<XmlNodeRef> child = children.get(cursor++);
            if (child.has_value()) {
              out.push_back(*child);
            }
          }
        }
      }
    }
  }

  void queue_xml_event(int id, Kind kind, const MapRef& attributes, const XmlFragmentRef& children,
                       const XmlEvent& source) {
    if (!source.child_list_changed && source.attributes_changed.empty() && source.keys.empty() &&
        source.delta.empty()) {
      return;
    }
    QueuedEvent event;
    event.observer = id;
    event.kind = kind;
    event.children_changed = source.child_list_changed;
    for (const std::pmr::string& key : source.attributes_changed) {
      event.attributes_changed.emplace_back(key);
    }
    event.delta.assign(source.delta.begin(), source.delta.end());
    fill_map_changes(attributes, source.keys, event.changes);
    collect_nodes(children, event.delta, event.nodes);
    enqueue(std::move(event));
  }

  static void add_guids(const std::vector<std::shared_ptr<Doc>>& docs,
                        std::vector<std::string>& out) {
    for (const std::shared_ptr<Doc>& doc : docs) {
      if (doc != nullptr) {
        out.emplace_back(doc->guid());
      }
    }
  }

  void queue_subdocs_event(int id, const SubdocsEvent& source) {
    QueuedEvent event;
    event.observer = id;
    event.kind = Kind::subdocs;
    add_guids(source.added, event.added);
    add_guids(source.removed, event.removed);
    add_guids(source.loaded, event.loaded);
    enqueue(std::move(event));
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
    enqueue(std::move(event));
  }

  void queue_deep_event(int id, std::span<const Event> events) {
    QueuedEvent queued;
    queued.observer = id;
    queued.deep = true;
    for (const Event& event : events) {
      QueuedEvent::Nested nested;
      const std::uint32_t type_ref = event.target_type_ref();
      // The container itself, not the nodeName view an xml deep event reports.
      const std::optional<ID> parent = event.container_parent();
      const std::string_view name = event.container_name();
      if (type_ref == ycpp::xml_element_ref) {
        nested.kind = Kind::xml_element;
        nested.xml_element.emplace(this, doc_->xml_element_handle(parent, name));
        nested.children_changed = event.child_list_changed();
        collect_nodes(nested.xml_element->ref().children(), event.delta(), nested.nodes);
      } else if (type_ref == ycpp::xml_fragment_ref) {
        nested.kind = Kind::xml_fragment;
        nested.xml_fragment.emplace(this, doc_->xml_fragment_handle(parent, name));
        nested.children_changed = event.child_list_changed();
        collect_nodes(nested.xml_fragment->ref(), event.delta(), nested.nodes);
      } else if (type_ref == ycpp::xml_text_ref) {
        nested.kind = Kind::xml_text;
        nested.xml_text.emplace(this, doc_->xml_text_handle(parent, name));
        nested.children_changed = event.child_list_changed();
      } else if (event.target_kind() == EventKind::map) {
        nested.kind = Kind::map;
        nested.map.emplace(this, doc_->map_handle(parent, name));
      } else if (event.target_kind() == EventKind::array) {
        nested.kind = Kind::array;
        nested.array.emplace(this, doc_->array_handle(parent, name));
      } else {
        nested.kind = Kind::text;
        nested.text.emplace(this, doc_->text_handle(parent, name));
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
      } else if (nested.kind == Kind::xml_element && nested.xml_element.has_value()) {
        fill_map_changes(nested.xml_element->ref().attributes(), event.keys(), nested.changes);
        nested.delta.assign(event.delta().begin(), event.delta().end());
      } else if (nested.kind == Kind::xml_text && nested.xml_text.has_value()) {
        fill_map_changes(nested.xml_text->ref().attributes(), event.keys(), nested.changes);
        nested.delta.assign(event.delta().begin(), event.delta().end());
      } else {
        nested.delta.assign(event.delta().begin(), event.delta().end());
      }
      queued.nested.push_back(std::move(nested));
    }
    capture_origin(queued);
    queue_.push_back(std::move(queued));
  }

  std::vector<byte> encode_state() const {
    const StateVector vector = doc_->state_vector();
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

  static void on_xml_update(void* raw, const XmlEvent& source) {
    Ctx* context = static_cast<Ctx*>(raw);
    ObserverEntry* entry = context->owner->find_entry(context->id);
    if (entry == nullptr) {
      return;
    }
    switch (entry->kind) {
      case Kind::xml_fragment:
        context->owner->queue_xml_event(context->id, Kind::xml_fragment, MapRef{},
                                        entry->xml_fragment, source);
        break;
      case Kind::xml_element:
        context->owner->queue_xml_event(context->id, Kind::xml_element,
                                        entry->xml_element.attributes(),
                                        entry->xml_element.children(), source);
        break;
      default:
        context->owner->queue_xml_event(context->id, Kind::xml_text,
                                        entry->xml_text.attributes(), XmlFragmentRef{}, source);
        break;
    }
  }

  static void on_subdocs_update(void* raw, const SubdocsEvent& source) {
    Ctx* context = static_cast<Ctx*>(raw);
    context->owner->queue_subdocs_event(context->id, source);
  }

  std::unique_ptr<ObserverEntry> make_entry(nb::object callback, Kind kind) {
    // The id alone is handed to ycpp, so the entry can be dropped while a queued event still names
    // it: the dispatcher simply skips an observer it no longer knows.
    auto entry = std::make_unique<ObserverEntry>();
    entry->id = ++next_observer_id;
    register_owner(entry->id, this);
    if (kind == Kind::document) {
      ++runtime_->doc_observers;
    }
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

  bool has_doc_observers() const { return runtime_->doc_observers > 0; }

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

  nb::object xml_object(const XmlNodeRef& node) {
    return xml_wrapper(this, node);
  }

  // The nodes an xml delta inserts, in the order collect_nodes paired them up.
  nb::list xml_delta_payload(const std::vector<Any>& delta,
                             const std::vector<XmlNodeRef>& nodes) {
    nb::list result;
    std::size_t next = 0;
    for (const Any& item : delta) {
      if (item.kind() != AnyKind::map) {
        result.append(delta_op(item));
        continue;
      }
      nb::dict operation;
      for (const auto& [key, value] : item.as_map().entries) {
        if (key == "insert" && value.kind() == AnyKind::array) {
          nb::list inserts;
          for (const Any& entry : value.as_array().items) {
            (void)entry;
            inserts.append(next < nodes.size() ? xml_object(nodes[next]) : nb::none());
            ++next;
          }
          operation["insert"] = inserts;
        } else {
          const bool count = key == "retain" || key == "delete";
          operation[nb::str(key.data(), key.size())] =
              count ? int_or_float(value) : from_any(value);
        }
      }
      result.append(operation);
    }
    return result;
  }

  nb::dict xml_payload(const QueuedEvent& event) {
    nb::dict payload;
    payload["children_changed"] = nb::bool_(event.children_changed);
    nb::list attributes;
    for (const std::string& key : event.attributes_changed) {
      attributes.append(nb::str(key.data(), key.size()));
    }
    payload["attributes_changed"] = attributes;
    payload["keys"] = map_payload(event.changes);
    payload["delta"] = xml_delta_payload(event.delta, event.nodes);
    return payload;
  }

  static nb::dict subdocs_payload(const QueuedEvent& event) {
    nb::dict payload;
    payload["added"] = string_list(event.added);
    payload["removed"] = string_list(event.removed);
    payload["loaded"] = string_list(event.loaded);
    return payload;
  }

  static nb::list string_list(const std::vector<std::string>& items) {
    nb::list out;
    for (const std::string& item : items) {
      out.append(nb::str(item.data(), item.size()));
    }
    return out;
  }

  nb::list deep_payload(const QueuedEvent& event) {
    nb::list events;
    for (const QueuedEvent::Nested& nested : event.nested) {
      nb::dict payload;
      if (nested.kind == Kind::map) {
        payload["kind"] = nb::str("map");
        payload["target"] = nb::cast(*nested.map);
      } else if (nested.kind == Kind::text) {
        payload["kind"] = nb::str("text");
        payload["target"] = nb::cast(*nested.text);
      } else if (nested.kind == Kind::array) {
        payload["kind"] = nb::str("array");
        payload["target"] = nb::cast(*nested.array);
      } else if (nested.kind == Kind::xml_element) {
        payload["kind"] = nb::str("xml");
        payload["target"] = nb::cast(*nested.xml_element);
      } else if (nested.kind == Kind::xml_text) {
        payload["kind"] = nb::str("xml");
        payload["target"] = nb::cast(*nested.xml_text);
      } else {
        payload["kind"] = nb::str("xml");
        payload["target"] = nb::cast(*nested.xml_fragment);
      }
      if (nested.kind == Kind::xml_element || nested.kind == Kind::xml_text ||
          nested.kind == Kind::xml_fragment) {
        payload["children_changed"] = nb::bool_(nested.children_changed);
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
      } else if (nested.kind == Kind::xml_element || nested.kind == Kind::xml_fragment) {
        payload["keys"] = map_payload(nested.changes);
        payload["delta"] = xml_delta_payload(nested.delta, nested.nodes);
      } else {
        payload["keys"] = map_payload(nested.changes);
        payload["delta"] = delta_payload(nested.delta);
      }
      events.append(payload);
    }
    return events;
  }

  void invoke(const QueuedEvent& event, const nb::object& callback,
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
      } else if (event.kind == Kind::subdocs) {
        nb::object result = callback(observer, subdocs_payload(event));
        (void)result;
      } else if (event.kind == Kind::xml_fragment || event.kind == Kind::xml_element ||
                 event.kind == Kind::xml_text) {
        nb::object result = callback(observer, xml_payload(event));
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

  std::shared_ptr<Doc> doc_;
  std::shared_ptr<DocRuntime> runtime_;
  std::vector<std::unique_ptr<ObserverEntry>> observers_;
  // The native transactions open Python blocks opened on this handle, each under the token
  // begin_transaction returned: end_transaction commits exactly the one it names, so an unbalanced
  // end can never commit another block's guard. A block dropped without its exit is committed by
  // the Transaction's finalizer, or here when the handle dies first.
  std::unordered_map<std::uint64_t, Doc::TransactionGuard> guards_;
  std::uint64_t next_guard_ = 0;
  DocMutex& mutex_;
  std::deque<QueuedEvent>& queue_;
  std::vector<byte>& pending_before_;
  std::atomic<std::thread::id>& callback_thread_;
  std::thread::id& draining_;
};

nb::object xml_wrapper(LowDoc* doc, const XmlNodeRef& node) {
  const XmlElementRef element = ycpp::as_element(node);
  if (element.connected()) {
    return nb::cast(LowXmlElement(doc, element));
  }
  const XmlTextRef text = ycpp::as_text(node);
  if (text.connected()) {
    return nb::cast(LowXmlText(doc, text));
  }
  return nb::cast(LowXmlFragment(doc, ycpp::as_fragment(node)));
}

namespace {

nb::str key_text(const std::string& key) { return nb::str(key.data(), key.size()); }

nb::str kind_text(const char* name) { return nb::str(name); }

// The low handle of a shared type an item holds, told from its type ref.
nb::object type_object(LowDoc& doc, const ID& id, std::uint32_t type_ref) {
  switch (type_ref) {
    case ycpp::map_ref:
      return nb::cast(LowMap(&doc, doc.shared()->map_handle(id, {})));
    case ycpp::text_ref:
      return nb::cast(LowText(&doc, doc.shared()->text_handle(id, {})));
    case ycpp::array_ref:
      return nb::cast(LowArray(&doc, doc.shared()->array_handle(id, {})));
    case ycpp::xml_element_ref:
      return nb::cast(LowXmlElement(&doc, doc.shared()->xml_element_handle(id, {})));
    case ycpp::xml_text_ref:
      return nb::cast(LowXmlText(&doc, doc.shared()->xml_text_handle(id, {})));
    default:
      return nb::cast(LowXmlFragment(&doc, doc.shared()->xml_fragment_handle(id, {})));
  }
}

std::uint32_t type_ref_named(std::string_view kind) {
  if (kind == "map") {
    return ycpp::map_ref;
  }
  if (kind == "array") {
    return ycpp::array_ref;
  }
  if (kind == "xml-fragment") {
    return ycpp::xml_fragment_ref;
  }
  if (kind == "xml-element") {
    return ycpp::xml_element_ref;
  }
  if (kind == "xml-text") {
    return ycpp::xml_text_ref;
  }
  return ycpp::text_ref;
}

void collect_attribute(void* raw, std::string_view key, const Any& value) {
  static_cast<std::vector<std::pair<std::string, Any>>*>(raw)->emplace_back(std::string(key),
                                                                           value);
}

nb::dict attributes_dict(const AnyMap& attributes) {
  nb::dict result;
  for (const auto& [key, value] : attributes.entries) {
    result[nb::str(key.data(), key.size())] = from_any(value);
  }
  return result;
}

std::size_t positive_count(std::ptrdiff_t start, std::ptrdiff_t stop) {
  return stop > start ? static_cast<std::size_t>(stop - start) : 0;
}

}  // namespace

nb::str LowXmlFragment::kind() const { return kind_text("fragment"); }

nb::str LowXmlFragment::get_string() const { return key_text(ref_.to_string()); }

nb::object LowXmlFragment::parent() const {
  const std::optional<XmlNodeRef> node = ref_.node().parent_node();
  return node.has_value() ? xml_wrapper(doc_, *node) : nb::none();
}

nb::str LowXmlFragment::key() const { return key_text(ref_.key()); }

std::size_t LowXmlFragment::length() const {
  const Work work(doc_->mutex_);
  return ref_.length();
}

nb::object LowXmlFragment::get(std::size_t index) const {
  std::optional<XmlNodeRef> node;
  {
    const Work work(doc_->mutex_);
    node = ref_.get(index);
  }
  return node.has_value() ? xml_wrapper(doc_, *node) : nb::none();
}

nb::object LowXmlFragment::insert_str(std::size_t index, nb::handle text) {
  doc_->check_writable();
  const std::string value(utf8(text));
  std::optional<XmlTextRef> inserted;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.insert_text(index);
    if (inserted.has_value()) {
      (void)inserted->text().insert(0, value);
    }
  }
  doc_->drain();
  if (!inserted.has_value()) {
    throw nb::value_error("index out of bounds");
  }
  return nb::cast(LowXmlText(doc_, *inserted));
}

nb::object LowXmlFragment::insert_element(std::size_t index, nb::handle tag) {
  doc_->check_writable();
  const std::string name(utf8(tag));
  std::optional<XmlElementRef> inserted;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.insert_element(index, name);
  }
  doc_->drain();
  if (!inserted.has_value()) {
    throw nb::value_error("index out of bounds");
  }
  return nb::cast(LowXmlElement(doc_, *inserted));
}

void LowXmlFragment::remove_range(std::ptrdiff_t start, std::ptrdiff_t stop) {
  doc_->check_writable();
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    (void)ref_.erase(static_cast<std::size_t>(start < 0 ? 0 : start),
                     positive_count(start, stop));
  }
  doc_->drain();
}

nb::str LowXmlElement::kind() const { return kind_text("element"); }

nb::str LowXmlElement::get_string() const { return key_text(ref_.to_string()); }

nb::object LowXmlElement::parent() const {
  const std::optional<XmlNodeRef> node = ref_.node().parent_node();
  return node.has_value() ? xml_wrapper(doc_, *node) : nb::none();
}

nb::str LowXmlElement::key() const { return key_text(ref_.key()); }

std::size_t LowXmlElement::length() const {
  const Work work(doc_->mutex_);
  return ref_.children().length();
}

nb::object LowXmlElement::get(std::size_t index) const {
  std::optional<XmlNodeRef> node;
  {
    const Work work(doc_->mutex_);
    node = ref_.children().get(index);
  }
  return node.has_value() ? xml_wrapper(doc_, *node) : nb::none();
}

nb::object LowXmlElement::insert_str(std::size_t index, nb::handle text) {
  doc_->check_writable();
  const std::string value(utf8(text));
  std::optional<XmlTextRef> inserted;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.children().insert_text(index);
    if (inserted.has_value()) {
      (void)inserted->text().insert(0, value);
    }
  }
  doc_->drain();
  if (!inserted.has_value()) {
    throw nb::value_error("index out of bounds");
  }
  return nb::cast(LowXmlText(doc_, *inserted));
}

nb::object LowXmlElement::insert_element(std::size_t index, nb::handle tag) {
  doc_->check_writable();
  const std::string name(utf8(tag));
  std::optional<XmlElementRef> inserted;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.children().insert_element(index, name);
  }
  doc_->drain();
  if (!inserted.has_value()) {
    throw nb::value_error("index out of bounds");
  }
  return nb::cast(LowXmlElement(doc_, *inserted));
}

void LowXmlElement::remove_range(std::ptrdiff_t start, std::ptrdiff_t stop) {
  doc_->check_writable();
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    (void)ref_.children().erase(static_cast<std::size_t>(start < 0 ? 0 : start),
                                positive_count(start, stop));
  }
  doc_->drain();
}

nb::str LowXmlElement::tag() const { return key_text(ref_.node_name()); }

nb::object LowXmlElement::attribute(nb::handle key) const {
  const std::string_view name = to_key(key);
  std::optional<Any> value;
  {
    const Work work(doc_->mutex_);
    value = ref_.get_attribute(name);
  }
  return value.has_value() ? from_any(*value) : nb::none();
}

void LowXmlElement::insert_attribute(nb::handle key, nb::handle value) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  const Any converted = to_any(value);
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    (void)ref_.set_attribute(name, converted);
  }
  doc_->drain();
}

bool LowXmlElement::remove_attribute(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  bool removed = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    removed = ref_.remove_attribute(name);
  }
  doc_->drain();
  return removed;
}

nb::list LowXmlElement::attributes() const {
  std::vector<std::pair<std::string, Any>> entries;
  {
    const Work work(doc_->mutex_);
    entries = ref_.get_attributes();
  }
  nb::list result;
  for (const auto& [key, value] : entries) {
    result.append(nb::make_tuple(nb::str(key.data(), key.size()), from_any(value)));
  }
  return result;
}

nb::str LowXmlText::kind() const { return kind_text("text"); }

nb::str LowXmlText::get_string() const { return key_text(ref_.to_string()); }

nb::object LowXmlText::parent() const {
  const std::optional<XmlNodeRef> node = ref_.node().parent_node();
  return node.has_value() ? xml_wrapper(doc_, *node) : nb::none();
}

nb::str LowXmlText::key() const { return key_text(ref_.key()); }

std::size_t LowXmlText::length() const {
  const Work work(doc_->mutex_);
  return ref_.length();
}

void LowXmlText::insert(std::size_t index, nb::handle value, nb::handle attributes) {
  doc_->check_writable();
  const std::string text(utf8(value));
  const AnyMap attrs = to_attributes(attributes);
  std::optional<Error> failure;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    const std::expected<void, Error> inserted = ref_.text().insert(index, text, attrs);
    if (!inserted.has_value()) {
      failure = inserted.error();
    }
  }
  doc_->drain();
  if (failure.has_value()) {
    throw nb::value_error(error_name(*failure));
  }
}

nb::object LowXmlText::insert_embed(std::size_t index, nb::handle value, nb::handle attributes) {
  doc_->check_writable();
  const Any converted = to_any(value);
  const AnyMap attrs = to_attributes(attributes);
  std::optional<Error> failure;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    const std::expected<void, Error> inserted = ref_.text().insert_embed(index, converted, attrs);
    if (!inserted.has_value()) {
      failure = inserted.error();
    }
  }
  doc_->drain();
  if (failure.has_value()) {
    throw nb::value_error(error_name(*failure));
  }
  return nb::none();
}

nb::object LowXmlText::insert_type(std::size_t index, nb::handle kind, nb::handle name) {
  doc_->check_writable();
  const std::uint32_t type_ref = type_ref_named(to_key(kind));
  const std::string node_name = name.is_none() ? std::string() : std::string(utf8(name));
  std::optional<ID> inserted;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.text().insert_type(index, type_ref, node_name);
  }
  doc_->drain();
  if (!inserted.has_value()) {
    throw nb::value_error("index out of bounds");
  }
  return type_object(*doc_, *inserted, type_ref);
}

void LowXmlText::format(std::ptrdiff_t start, std::ptrdiff_t stop, nb::handle attributes) {
  doc_->check_writable();
  const AnyMap attrs = to_attributes(attributes);
  std::optional<Error> failure;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    const std::expected<void, Error> formatted =
        ref_.text().format(static_cast<std::size_t>(start < 0 ? 0 : start),
                           positive_count(start, stop), attrs);
    if (!formatted.has_value()) {
      failure = formatted.error();
    }
  }
  doc_->drain();
  if (failure.has_value()) {
    throw nb::value_error(error_name(*failure));
  }
}

nb::list LowXmlText::diff() const {
  std::vector<ycpp::TextRun> runs;
  {
    const Work work(doc_->mutex_);
    runs = ref_.text().runs();
  }
  nb::list result;
  for (const ycpp::TextRun& run : runs) {
    nb::object value;
    if (run.type.has_value()) {
      std::uint32_t type_ref = 0;
      {
        const Work work(doc_->mutex_);
        type_ref = doc_->shared()->type_ref_of(*run.type);
      }
      value = type_object(*doc_, *run.type, type_ref);
    } else if (run.insert.has_value()) {
      value = from_any(*run.insert);
    } else {
      value = nb::str(run.text.data(), run.text.size());
    }
    nb::object attrs =
        run.attributes.entries.empty() ? nb::object(nb::none())
                                       : nb::object(attributes_dict(run.attributes));
    result.append(nb::make_tuple(value, attrs));
  }
  return result;
}

void LowXmlText::remove_range(std::ptrdiff_t start, std::ptrdiff_t stop) {
  doc_->check_writable();
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    ref_.text().erase(static_cast<std::size_t>(start < 0 ? 0 : start),
                      positive_count(start, stop));
  }
  doc_->drain();
}

nb::object LowXmlText::attribute(nb::handle key) const {
  const std::string_view name = to_key(key);
  std::optional<Any> value;
  {
    const Work work(doc_->mutex_);
    value = ref_.attributes().get(name);
  }
  return value.has_value() ? from_any(*value) : nb::none();
}

void LowXmlText::insert_attribute(nb::handle key, nb::handle value) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  const Any converted = to_any(value);
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    (void)ref_.attributes().set(name, converted);
  }
  doc_->drain();
}

bool LowXmlText::remove_attribute(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  bool removed = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    removed = ref_.attributes().erase(name);
  }
  doc_->drain();
  return removed;
}

nb::list LowXmlText::attributes() const {
  std::vector<std::pair<std::string, Any>> entries;
  {
    const Work work(doc_->mutex_);
    ref_.attributes().for_each(&collect_attribute, &entries);
  }
  nb::list result;
  for (const auto& [key, value] : entries) {
    result.append(nb::make_tuple(nb::str(key.data(), key.size()), from_any(value)));
  }
  return result;
}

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
  int kind = 0;  // 0 missing, 1 value, 2 map, 3 text, 4 array, 5 subdocument
  std::optional<Any> value;
  MapRef map;
  TextRef text;
  ArrayRef array;
  std::shared_ptr<Doc> doc;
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
    case 5:
      payload = nb::cast(new LowDoc(std::move(looked_up.doc)), nb::rv_policy::take_ownership);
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
    looked_up.doc = ref_.child_doc(name);
  }
  if (looked_up.doc != nullptr) {
    looked_up.kind = 5;
    return tag(doc_, looked_up);
  }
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

void LowMap::set_doc(nb::handle key, LowDoc& value) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  bool stored = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    stored = ref_.set_doc(name, value.shared());
  }
  doc_->drain();
  if (!stored) {
    throw nb::value_error("a document that already has a parent cannot be stored");
  }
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
    looked_up.doc = ref_.child_doc(index);
  }
  if (looked_up.doc != nullptr) {
    looked_up.kind = 5;
    return tag(doc_, looked_up);
  }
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
  // Any iterable, copied once: the stable ABI has no PySequence_Fast macros.
  nb::object sequence = nb::steal<nb::object>(PySequence_List(values.ptr()));
  if (!sequence.is_valid()) {
    throw nb::python_error();
  }
  const Py_ssize_t size = PyList_Size(sequence.ptr());
  std::vector<Any> converted;
  converted.reserve(static_cast<std::size_t>(size));
  for (Py_ssize_t position = 0; position < size; ++position) {
    converted.push_back(to_any(nb::handle(PyList_GetItem(sequence.ptr(), position))));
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

void LowArray::insert_doc(std::size_t index, LowDoc& value) {
  doc_->check_writable();
  bool inserted = false;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    inserted = ref_.insert_doc(index, value.shared());
  }
  doc_->drain();
  if (!inserted) {
    // insert_doc refuses a document that already has a parent; the index was already checked above
    // only for the plain value path, so tell the two refusals apart by the index.
    throw nb::value_error(index <= ref_.length()
                              ? "a document that already has a parent cannot be stored"
                              : "index out of bounds");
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

LowXmlFragment LowArray::child_xml_fragment(std::size_t index) const {
  XmlFragmentRef fragment;
  {
    const Work work(doc_->mutex_);
    fragment = ref_.child_xml_fragment(index);
  }
  return LowXmlFragment(doc_, fragment);
}

LowXmlFragment LowArray::insert_xml_fragment(std::size_t index) {
  doc_->check_writable();
  XmlFragmentRef fragment;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    fragment = ref_.insert_xml_fragment(index);
  }
  doc_->drain();
  return LowXmlFragment(doc_, fragment);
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

LowXmlFragment LowMap::make_xml_fragment(nb::handle key) {
  doc_->check_writable();
  const std::string_view name = to_key(key);
  XmlFragmentRef child;
  {
    const Work work(doc_->mutex_);
    doc_->capture_before();
    child = ref_.make_xml_fragment(name);
  }
  doc_->drain();
  return LowXmlFragment(doc_, child);
}

LowXmlFragment LowMap::child_xml_fragment(nb::handle key) const {
  const std::string_view name = to_key(key);
  XmlFragmentRef child;
  {
    const Work work(doc_->mutex_);
    child = ref_.child_xml_fragment(name);
  }
  return LowXmlFragment(doc_, child);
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

nb::list LowText::delta() const {
  std::vector<ycpp::TextRun> runs;
  {
    const Work work(doc_->mutex_);
    runs = ref_.runs();
  }
  nb::list items;
  for (const ycpp::TextRun& run : runs) {
    nb::dict operation;
    if (!run.text.empty()) {
      operation["insert"] = nb::str(run.text.data(), run.text.size());
    } else if (run.type.has_value()) {
      operation["insert"] = type_object(*doc_, *run.type, run.type_ref);
    } else if (run.insert.has_value()) {
      operation["insert"] = from_any(*run.insert);
    } else {
      continue;
    }
    if (!run.attributes.entries.empty()) {
      operation["attributes"] = attributes_dict(run.attributes);
    }
    items.append(operation);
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

LowMap LowText::insert_map(std::size_t index) {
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

LowText LowText::insert_text(std::size_t index) {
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

LowArray LowText::insert_array(std::size_t index) {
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

nb::object LowText::embed(std::size_t index) const {
  MapRef map;
  TextRef text;
  ArrayRef array;
  {
    const Work work(doc_->mutex_);
    map = ref_.child_map(index);
    if (!map.connected()) {
      text = ref_.child_text(index);
    }
    if (!map.connected() && !text.connected()) {
      array = ref_.child_array(index);
    }
  }
  if (map.connected()) {
    return nb::cast(LowMap(doc_, map));
  }
  if (text.connected()) {
    return nb::cast(LowText(doc_, text));
  }
  if (array.connected()) {
    return nb::cast(LowArray(doc_, array));
  }
  return nb::none();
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

// A Python origin as a native one: an integer token, or None for the null origin (a local write with
// no origin, which is what an undo manager tracks by default).
ycpp::Any origin_value(nb::handle origin) {
  if (origin.is_none()) {
    return ycpp::Any{nullptr};
  }
  if (!PyLong_Check(origin.ptr())) {
    throw nb::type_error("origin must be an int or None");
  }
  return ycpp::Any{nb::cast<std::int64_t>(origin)};
}

// A delete set as pycrdt exposes it: the bytes of a stack item's deletions or insertions.
class LowIdSet {
public:
  LowIdSet() = default;
  explicit LowIdSet(ycpp::DeleteSet set) : set_(std::move(set)) {}

  const ycpp::DeleteSet& set() const { return set_; }

  void add(std::uint64_t client, std::uint32_t clock, std::uint32_t length) {
    set_.add(client, clock, length);
  }

  // (client, clock, length) triples, sorted and merged as the encoding sees them.
  nb::list ranges() const {
    nb::list out;
    for (const ycpp::DeleteClient& entry : set_.clients()) {
      for (const ycpp::DeleteRange& range : entry.ranges) {
        out.append(nb::make_tuple(entry.client, range.clock, range.len));
      }
    }
    return out;
  }

  nb::bytes encode() const {
    ycpp::Encoder encoder;
    set_.encode(encoder);
    const std::span<const byte> bytes = encoder.bytes();
    return nb::bytes(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  }

  static LowIdSet decode(nb::handle data) {
    const Buffer buffer(data);
    ycpp::Decoder decoder(buffer.bytes());
    std::expected<ycpp::DeleteSet, Error> decoded = ycpp::DeleteSet::decode(decoder);
    if (!decoded.has_value()) {
      throw nb::value_error(error_name(decoded.error()));
    }
    if (!decoder.done()) {
      throw nb::value_error(error_name(Error::malformed));
    }
    return LowIdSet(std::move(*decoded));
  }

private:
  ycpp::DeleteSet set_;
};

class LowSnapshot {
public:
  LowSnapshot() = default;
  explicit LowSnapshot(ycpp::Snapshot snapshot) : snapshot_(std::move(snapshot)) {}

  const ycpp::Snapshot& snapshot() const { return snapshot_; }

  nb::bytes encode() const {
    const std::vector<byte> bytes = ycpp::encode_snapshot(snapshot_);
    return nb::bytes(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  }

  static LowSnapshot decode(nb::handle data) {
    const Buffer buffer(data);
    std::expected<ycpp::Snapshot, Error> decoded = ycpp::decode_snapshot(buffer.bytes());
    if (!decoded.has_value()) {
      throw nb::value_error(error_name(decoded.error()));
    }
    return LowSnapshot(std::move(*decoded));
  }

private:
  ycpp::Snapshot snapshot_;
};

class LowStackItem {
public:
  LowStackItem(LowIdSet& deletions, LowIdSet& insertions)
      : item_(ycpp::DeleteSet(deletions.set()), ycpp::DeleteSet(insertions.set())) {}
  explicit LowStackItem(ycpp::StackItem item) : item_(std::move(item)) {}

  const ycpp::StackItem& item() const { return item_; }

  LowIdSet deletions() const { return LowIdSet(ycpp::DeleteSet(item_.deletions)); }
  LowIdSet insertions() const { return LowIdSet(ycpp::DeleteSet(item_.insertions)); }

  // A stable identity across the copies a manager makes, for a caller that keeps its own data on a
  // step (the Python binding's metadata object).
  std::uint64_t uid() const { return item_.uid; }

  static LowStackItem merge(const LowStackItem& left, const LowStackItem& right) {
    return LowStackItem(ycpp::StackItem::merge(left.item_, right.item_));
  }

private:
  ycpp::StackItem item_;
};

// The Python timestamp callable, called from inside the document's transaction cleanup with the
// document locked: the GIL is taken only for the call itself, and nothing else in this binding calls
// Python while holding that lock. A callable that reaches back into the same document is refused
// rather than deadlocking (see Work); one that reaches into another document takes that document's
// lock while this one is held, so two documents whose callables do that can deadlock. It should
// read a clock and nothing else.
struct TimestampClock {
  nb::object callable;
#if defined(NB_FREE_THREADED)
  const DocMutex* mutex = nullptr;
#endif

  static std::uint64_t now(void* context) {
    TimestampClock* self = static_cast<TimestampClock*>(context);
#if defined(NB_FREE_THREADED)
    const TimestampScope scope(self->mutex);
#endif
    try {
      const nb::gil_scoped_acquire gil;
      return nb::cast<std::uint64_t>(self->callable());
    } catch (...) {
      deferred_error = std::current_exception();
      return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
    }
  }
};

class LowUndoManager {
public:
  LowUndoManager(nb::handle doc, std::uint64_t capture_timeout_millis, nb::object timestamp,
                 nb::list undo_stack, nb::list redo_stack)
      : owner_(nb::borrow<nb::object>(doc)) {
    LowDoc& low = nb::cast<LowDoc&>(doc);
    doc_ = low.shared();
    mutex_ = &low.mutex_;
    ycpp::UndoOptions options;
    options.capture_timeout = capture_timeout_millis;
    if (!timestamp.is_none()) {
      clock_ = std::make_unique<TimestampClock>(TimestampClock{std::move(timestamp)});
#if defined(NB_FREE_THREADED)
      clock_->mutex = mutex_;
#endif
      options.now = &TimestampClock::now;
      options.now_context = clock_.get();
    }
    {
      const Work work(*mutex_);
      manager_ = std::make_unique<ycpp::UndoManager>(*doc_, options);
    }
    for (nb::handle entry : undo_stack) {
      push_undo(nb::cast<LowStackItem&>(entry));
    }
    for (nb::handle entry : redo_stack) {
      push_redo(nb::cast<LowStackItem&>(entry));
    }
  }

  LowUndoManager(const LowUndoManager&) = delete;
  LowUndoManager& operator=(const LowUndoManager&) = delete;

  // Destroying the manager takes the document lock, like every other touch of the document: it
  // unregisters itself from the doc, which another thread may be walking.
  ~LowUndoManager() {
    const Work work(*mutex_);
    manager_.reset();
  }

  void set_origin(std::int64_t token) {
    const Work work(*mutex_);
    manager_->set_origin(ycpp::Any{token});
  }

  std::int64_t origin() const {
    const DocLock guard(*mutex_);
    return manager_->origin().as_integer();
  }

  void add_scope(nb::handle scope) { apply_scope(scope, false); }
  void expand_scope(nb::handle scope) { apply_scope(scope, true); }

  void add_tracked_origin(nb::handle origin) {
    const Work work(*mutex_);
    manager_->add_tracked_origin(origin_value(origin));
  }

  void remove_tracked_origin(nb::handle origin) {
    const Work work(*mutex_);
    manager_->remove_tracked_origin(origin_value(origin));
  }

  bool can_undo() const {
    const DocLock guard(*mutex_);
    return manager_->can_undo();
  }

  bool can_redo() const {
    const DocLock guard(*mutex_);
    return manager_->can_redo();
  }

  bool undo() { return run(true); }
  bool redo() { return run(false); }

  void clear() {
    low().check_writable();
    {
      const Work work(*mutex_);
      manager_->clear();
    }
    low().drain();
  }

  nb::list undo_stack() const { return stack_list(true); }
  nb::list redo_stack() const { return stack_list(false); }

  void push_undo(LowStackItem& item) { push(item, true); }
  void push_redo(LowStackItem& item) { push(item, false); }

private:
  LowDoc& low() const { return nb::cast<LowDoc&>(owner_); }

  void apply_scope(nb::handle scope, bool expand) {
    const Work work(*mutex_);
    if (nb::isinstance<LowText>(scope)) {
      add(nb::cast<LowText&>(scope).ref(), expand);
    } else if (nb::isinstance<LowArray>(scope)) {
      add(nb::cast<LowArray&>(scope).ref(), expand);
    } else if (nb::isinstance<LowMap>(scope)) {
      add(nb::cast<LowMap&>(scope).ref(), expand);
    } else if (nb::isinstance<LowXmlFragment>(scope)) {
      add(nb::cast<LowXmlFragment&>(scope).ref(), expand);
    } else {
      throw nb::type_error("scope must be a Text, Array, Map or XmlFragment");
    }
  }

  template <typename Ref>
  void add(const Ref& ref, bool expand) {
    if (expand) {
      manager_->expand_scope(ref.scope_parent(), ref.scope_name());
    } else {
      manager_->add_to_scope(ref.scope_parent(), ref.scope_name());
    }
  }

  bool run(bool undoing) {
    low().check_writable();
    bool done = false;
    {
      const Work work(*mutex_);
      done = undoing ? manager_->undo() : manager_->redo();
    }
    low().drain();
    return done;
  }

  void push(LowStackItem& item, bool undoing) {
    ycpp::StackItem copy(item.item());
    const Work work(*mutex_);
    if (undoing) {
      manager_->push_undo(std::move(copy));
    } else {
      manager_->push_redo(std::move(copy));
    }
  }

  nb::list stack_list(bool undoing) const {
    std::vector<ycpp::StackItem> items;
    {
      const Work work(*mutex_);
      const std::span<const ycpp::StackItem> stack =
          undoing ? manager_->undo_stack() : manager_->redo_stack();
      items.assign(stack.begin(), stack.end());
    }
    nb::list out;
    for (const ycpp::StackItem& item : items) {
      out.append(nb::cast(LowStackItem(item)));
    }
    return out;
  }

  nb::object owner_;
  std::shared_ptr<Doc> doc_;
  DocMutex* mutex_ = nullptr;
  std::unique_ptr<TimestampClock> clock_;
  std::unique_ptr<ycpp::UndoManager> manager_;
};

void LowDoc::set_local_origin(nb::handle origin) {
  const ycpp::Any value = origin_value(origin);
  const DocLock guard(mutex_);
  doc_->set_local_origin(value);
}

std::uint64_t LowDoc::begin_transaction() {
  const Work work(mutex_);
  const std::uint64_t token = ++next_guard_;
  guards_.emplace(token, doc_->transact(ycpp::Any{std::nullptr_t{}}));
  return token;
}

void LowDoc::end_transaction(std::uint64_t token) {
  {
    const Work work(mutex_);
    const auto found = guards_.find(token);
    if (found == guards_.end()) {
      return;
    }
    Doc::TransactionGuard guard = std::move(found->second);
    guards_.erase(found);
    guard.commit();
  }
  drain();
}

LowSnapshot LowDoc::snapshot_copy() {
  ycpp::Snapshot made = [this] {
    const Work work(mutex_);
    return doc_->snapshot();
  }();
  drain();
  // The snapshot the document returned lives in the document's arena; the handle outlives it.
  return LowSnapshot(ycpp::Snapshot(ycpp::DeleteSet(made.ds), ycpp::StateVector(made.sv)));
}

nb::object LowDoc::event_origin() const {
  const DocLock guard(mutex_);
  if (runtime_->event_origin_absent) {
    return nb::none();
  }
  return nb::int_(runtime_->event_origin);
}

std::unique_ptr<LowDoc> LowDoc::restore_snapshot(LowSnapshot& snapshot) {
  auto target = std::make_shared<Doc>(doc_->client_id(), doc_->gc());
  target->set_guid(doc_->guid());
  std::optional<Error> failure;
  {
    const Work work(mutex_);
    const std::expected<void, Error> restored =
        ycpp::create_doc_from_snapshot(*doc_, snapshot.snapshot(), *target);
    if (!restored.has_value()) {
      failure = restored.error();
    }
  }
  if (failure.has_value()) {
    throw nb::value_error(error_name(*failure));
  }
  return std::make_unique<LowDoc>(std::move(target));
}

nb::bytes to_bytes(std::vector<byte>&& data) {
  return nb::bytes(reinterpret_cast<const char*>(data.data()), data.size());
}

std::vector<byte> unwrap_update(std::expected<std::vector<byte>, Error>&& result) {
  if (!result.has_value()) {
    throw nb::value_error(error_name(result.error()));
  }
  return std::move(*result);
}

// pycrdt's module-level update helpers: Yjs mergeUpdates, encodeStateVectorFromUpdate and Yrs
// Update::get_update.
nb::bytes merge_updates(nb::list updates) {
  std::pmr::memory_resource* memory = std::pmr::new_delete_resource();
  std::vector<std::unique_ptr<Buffer>> held;
  std::pmr::vector<std::span<const byte>> views(memory);
  held.reserve(updates.size());
  views.reserve(updates.size());
  for (std::size_t index = 0; index < updates.size(); ++index) {
    held.push_back(std::make_unique<Buffer>(updates[index]));
    views.push_back(held.back()->bytes());
  }
  return to_bytes(unwrap_update(ycpp::merge_updates(views)));
}

nb::bytes get_state(nb::handle update) {
  const Buffer buffer(update);
  return to_bytes(unwrap_update(ycpp::encode_state_vector_from_update(buffer.bytes())));
}

nb::bytes get_update(nb::handle update, nb::handle state) {
  const Buffer data(update);
  const Buffer current(state);
  return to_bytes(unwrap_update(ycpp::get_update(data.bytes(), current.bytes())));
}

}  // namespace

NB_MODULE(_ycpp, module) {
  using namespace nb::literals;

  module.def("sticky_assoc", &sticky_assoc, "data"_a);
  module.def("sticky_json", &sticky_json, "data"_a);
  module.def("sticky_from_json", &sticky_from_json, "json"_a);
  module.def("merge_updates", &merge_updates, "updates"_a);
  module.def("get_state", &get_state, "update"_a);
  module.def("get_update", &get_update, "update"_a, "state"_a);

  nb::class_<LowDoc>(module, "Doc")
      .def(nb::init<std::uint64_t, bool>(), "client_id"_a, "gc"_a = true)
      .def("client_id", &LowDoc::client_id)
      .def("root_names", &LowDoc::root_names)
      .def("root_types", &LowDoc::root_types)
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
      .def("observe_subdocs", &LowDoc::observe_subdocs, "callback"_a)
      .def("get_or_insert_xml_fragment", &LowDoc::get_or_insert_xml_fragment, "name"_a)
      .def("observe_xml", nb::overload_cast<LowXmlFragment, nb::object>(&LowDoc::observe_xml),
           "fragment"_a, "callback"_a)
      .def("observe_xml", nb::overload_cast<LowXmlElement, nb::object>(&LowDoc::observe_xml),
           "element"_a, "callback"_a)
      .def("observe_xml", nb::overload_cast<LowXmlText, nb::object>(&LowDoc::observe_xml),
           "text"_a, "callback"_a)
      .def("observe_deep_xml",
           nb::overload_cast<LowXmlFragment, nb::object>(&LowDoc::observe_deep_xml),
           "fragment"_a, "callback"_a)
      .def("observe_deep_xml",
           nb::overload_cast<LowXmlElement, nb::object>(&LowDoc::observe_deep_xml), "element"_a,
           "callback"_a)
      .def("observe_deep_xml", nb::overload_cast<LowXmlText, nb::object>(&LowDoc::observe_deep_xml),
           "text"_a, "callback"_a)
      .def("guid", &LowDoc::guid)
      .def("set_guid", &LowDoc::set_guid, "guid"_a)
      .def("should_load", &LowDoc::should_load)
      .def("set_should_load", &LowDoc::set_should_load, "value"_a)
      .def("auto_load", &LowDoc::auto_load)
      .def("set_auto_load", &LowDoc::set_auto_load, "value"_a)
      .def("is_destroyed", &LowDoc::is_destroyed)
      .def("load", &LowDoc::load)
      .def("destroy", &LowDoc::destroy)
      .def("sticky_offset", &LowDoc::sticky_offset, "data"_a)
      .def("set_local_origin", &LowDoc::set_local_origin, "origin"_a.none())
      .def("begin_transaction", &LowDoc::begin_transaction)
      .def("end_transaction", &LowDoc::end_transaction, "token"_a)
      .def("snapshot", &LowDoc::snapshot_copy)
      .def("event_origin", &LowDoc::event_origin)
      .def_static(
          "from_snapshot",
          [](LowSnapshot& snapshot, LowDoc& doc) {
            return doc.restore_snapshot(snapshot).release();
          },
          nb::rv_policy::take_ownership, "snapshot"_a, "doc"_a)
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
      .def("set_doc", &LowMap::set_doc, "key"_a, "value"_a)
      .def("erase", &LowMap::erase, "key"_a)
      .def("clear", &LowMap::clear)
      .def("child", &LowMap::child, "key"_a)
      .def("make_child", &LowMap::make_child, "key"_a)
      .def("child_text", &LowMap::child_text, "key"_a)
      .def("child_array", &LowMap::child_array, "key"_a)
      .def("make_text", &LowMap::make_text, "key"_a)
      .def("make_array", &LowMap::make_array, "key"_a)
      .def("make_xml_fragment", &LowMap::make_xml_fragment, "key"_a)
      .def("child_xml_fragment", &LowMap::child_xml_fragment, "key"_a)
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
      .def("insert_doc", &LowArray::insert_doc, "index"_a, "value"_a)
      .def("append_one", &LowArray::append_one, "value"_a.none())
      .def("slice", &LowArray::slice, "start"_a, "stop"_a)
      .def("child_map", &LowArray::child_map, "index"_a)
      .def("child_text", &LowArray::child_text, "index"_a)
      .def("child_array", &LowArray::child_array, "index"_a)
      .def("insert_map", &LowArray::insert_map, "index"_a)
      .def("insert_text", &LowArray::insert_text, "index"_a)
      .def("insert_array", &LowArray::insert_array, "index"_a)
      .def("insert_xml_fragment", &LowArray::insert_xml_fragment, "index"_a)
      .def("child_xml_fragment", &LowArray::child_xml_fragment, "index"_a)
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
      .def("delta", &LowText::delta)
      .def("insert", &LowText::insert, "index"_a, "value"_a, "attributes"_a.none() = nb::none())
      .def("insert_embed", &LowText::insert_embed, "index"_a, "value"_a,
           "attributes"_a.none() = nb::none())
      .def("insert_map", &LowText::insert_map, "index"_a)
      .def("insert_text", &LowText::insert_text, "index"_a)
      .def("insert_array", &LowText::insert_array, "index"_a)
      .def("embed", &LowText::embed, "index"_a)
      .def("erase", &LowText::erase, "index"_a, "length"_a)
      .def("format", &LowText::format, "index"_a, "length"_a, "attributes"_a.none() = nb::none())
      .def("apply_delta", &LowText::apply_delta, "delta"_a, "sanitize"_a = true)
      .def("cleanup_formatting", &LowText::cleanup_formatting)
      .def("sticky_index", &LowText::sticky_index, "index"_a, "assoc"_a = -1);

  nb::class_<LowXmlFragment>(module, "XmlFragmentRef")
      .def("connected", &LowXmlFragment::connected)
      .def("same_as", &LowXmlFragment::same_as, "other"_a)
      .def("kind", &LowXmlFragment::kind)
      .def("get_string", &LowXmlFragment::get_string)
      .def("__str__", &LowXmlFragment::get_string)
      .def("parent", &LowXmlFragment::parent)
      .def("key", &LowXmlFragment::key)
      .def("__len__", &LowXmlFragment::length)
      .def("get", &LowXmlFragment::get, "index"_a)
      .def("insert_str", &LowXmlFragment::insert_str, "index"_a, "text"_a)
      .def("insert_element", &LowXmlFragment::insert_element, "index"_a, "tag"_a)
      .def("remove_range", &LowXmlFragment::remove_range, "start"_a, "stop"_a);

  nb::class_<LowXmlElement>(module, "XmlElementRef")
      .def("connected", &LowXmlElement::connected)
      .def("same_as", &LowXmlElement::same_as, "other"_a)
      .def("kind", &LowXmlElement::kind)
      .def("get_string", &LowXmlElement::get_string)
      .def("__str__", &LowXmlElement::get_string)
      .def("parent", &LowXmlElement::parent)
      .def("key", &LowXmlElement::key)
      .def("__len__", &LowXmlElement::length)
      .def("get", &LowXmlElement::get, "index"_a)
      .def("tag", &LowXmlElement::tag)
      .def("attribute", &LowXmlElement::attribute, "key"_a)
      .def("insert_attribute", &LowXmlElement::insert_attribute, "key"_a, "value"_a)
      .def("remove_attribute", &LowXmlElement::remove_attribute, "key"_a)
      .def("attributes", &LowXmlElement::attributes)
      .def("insert_str", &LowXmlElement::insert_str, "index"_a, "text"_a)
      .def("insert_element", &LowXmlElement::insert_element, "index"_a, "tag"_a)
      .def("remove_range", &LowXmlElement::remove_range, "start"_a, "stop"_a);

  nb::class_<LowXmlText>(module, "XmlTextRef")
      .def("connected", &LowXmlText::connected)
      .def("same_as", &LowXmlText::same_as, "other"_a)
      .def("kind", &LowXmlText::kind)
      .def("get_string", &LowXmlText::get_string)
      .def("__str__", &LowXmlText::get_string)
      .def("parent", &LowXmlText::parent)
      .def("key", &LowXmlText::key)
      .def("__len__", &LowXmlText::length)
      .def("len", &LowXmlText::length)
      .def("insert", &LowXmlText::insert, "index"_a, "value"_a, "attributes"_a.none() = nb::none())
      .def("insert_embed", &LowXmlText::insert_embed, "index"_a, "value"_a,
           "attributes"_a.none() = nb::none())
      .def("insert_type", &LowXmlText::insert_type, "index"_a, "kind"_a, "name"_a.none())
      .def("format", &LowXmlText::format, "start"_a, "stop"_a, "attributes"_a.none() = nb::none())
      .def("diff", &LowXmlText::diff)
      .def("remove_range", &LowXmlText::remove_range, "start"_a, "stop"_a)
      .def("attribute", &LowXmlText::attribute, "key"_a)
      .def("insert_attribute", &LowXmlText::insert_attribute, "key"_a, "value"_a)
      .def("remove_attribute", &LowXmlText::remove_attribute, "key"_a)
      .def("attributes", &LowXmlText::attributes);

  nb::class_<LowIdSet>(module, "IdSet")
      .def(nb::init<>())
      .def("add", &LowIdSet::add, "client"_a, "clock"_a, "length"_a)
      .def("ranges", &LowIdSet::ranges)
      .def("encode", &LowIdSet::encode)
      .def_static("decode", &LowIdSet::decode, "data"_a);

  nb::class_<LowSnapshot>(module, "Snapshot")
      .def("encode", &LowSnapshot::encode)
      .def_static("decode", &LowSnapshot::decode, "data"_a);

  nb::class_<LowStackItem>(module, "StackItem")
      .def(nb::init<LowIdSet&, LowIdSet&>(), "deletions"_a, "insertions"_a)
      .def("deletions", &LowStackItem::deletions)
      .def("insertions", &LowStackItem::insertions)
      .def("uid", &LowStackItem::uid)
      .def_static("merge", &LowStackItem::merge, "left"_a, "right"_a);

  nb::class_<LowUndoManager>(module, "UndoManager")
      .def(nb::init<nb::handle, std::uint64_t, nb::object, nb::list, nb::list>(), "doc"_a,
           "capture_timeout_millis"_a = 500, "timestamp"_a.none() = nb::none(),
           "undo_stack"_a = nb::list(), "redo_stack"_a = nb::list())
      .def("set_origin", &LowUndoManager::set_origin, "token"_a)
      .def("origin", &LowUndoManager::origin)
      .def("add_scope", &LowUndoManager::add_scope, "scope"_a)
      .def("expand_scope", &LowUndoManager::expand_scope, "scope"_a)
      .def("add_tracked_origin", &LowUndoManager::add_tracked_origin, "origin"_a.none())
      .def("remove_tracked_origin", &LowUndoManager::remove_tracked_origin, "origin"_a.none())
      .def("can_undo", &LowUndoManager::can_undo)
      .def("can_redo", &LowUndoManager::can_redo)
      .def("undo", &LowUndoManager::undo)
      .def("redo", &LowUndoManager::redo)
      .def("clear", &LowUndoManager::clear)
      .def("undo_stack", &LowUndoManager::undo_stack)
      .def("redo_stack", &LowUndoManager::redo_stack)
      .def("push_undo", &LowUndoManager::push_undo, "item"_a)
      .def("push_redo", &LowUndoManager::push_redo, "item"_a);
}
