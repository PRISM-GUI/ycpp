"""Xml types, shaped like pycrdt's ``_xml.py``.

The fragment, element and text handles are wrappers over the integrated nodes; the low-level calls
they make are what ``python/src/_ycpp.cpp`` has to provide (see ``python/NEEDS.md``).
"""

from __future__ import annotations

from ._event import _Event, Subscription, arg_count
from . import _ycpp


def _diff_value(doc, value):
    """The Python wrapper for a shared type a diff reports; other values stay as they are."""
    from ._array import Array
    from ._map import Map
    from ._text import Text

    if isinstance(value, (_ycpp.XmlFragmentRef, _ycpp.XmlElementRef, _ycpp.XmlTextRef)):
        return _integrated_to_wrapper(doc, value)
    if isinstance(value, _ycpp.MapRef):
        return Map(_doc=doc, _integrated=value)
    if isinstance(value, _ycpp.TextRef):
        return Text(_doc=doc, _integrated=value)
    if isinstance(value, _ycpp.ArrayRef):
        return Array(_doc=doc, _integrated=value)
    return value


def _integrated_to_wrapper(doc, inner):
    """The Python wrapper for an integrated node a binding handed back."""
    kind = inner.kind()
    if kind == "element":
        return XmlElement(_doc=doc, _integrated=inner)
    if kind == "text":
        return XmlText(_doc=doc, _integrated=inner)
    return XmlFragment(_doc=doc, _integrated=inner)


def _check_slice(value, key) -> None:
    if value.step is not None:
        raise RuntimeError("Step not supported")
    if (value.start is not None and value.start < 0) or (
        value.stop is not None and value.stop < 0
    ):
        raise RuntimeError(f"Negative indices not supported: {key}")


def _embedded_kind(value):
    """The shared type an embedded wrapper stands for, or None for a plain value."""
    from ._array import Array
    from ._map import Map
    from ._text import Text

    if isinstance(value, XmlText):
        return "xml-text"
    if isinstance(value, XmlElement):
        return "xml-element"
    if isinstance(value, XmlFragment):
        return "xml-fragment"
    if isinstance(value, Map):
        return "map"
    if isinstance(value, Array):
        return "array"
    if isinstance(value, Text):
        return "text"
    return None


class XmlEvent(_Event):
    """The event an xml node reports: which attributes or children a transaction changed."""

    __slots__ = (
        "children_changed",
        "target",
        "path",
        "delta",
        "keys",
        "_doc",
        "_transaction",
    )

    def __init__(self, target, children_changed, keys, delta, doc, path=None) -> None:
        self.target = target
        self.children_changed = children_changed
        self.keys = keys
        self.delta = delta
        self.path = [] if path is None else path
        self._doc = doc
        self._transaction = None

    def __repr__(self) -> str:
        return (
            f"XmlEvent(children_changed={self.children_changed!r}, "
            f"keys={self.keys!r}, path={self.path!r})"
        )


class _XmlBase:
    def __init__(self, *, _doc=None, _integrated=None, _prelim=None) -> None:
        self._doc = _doc
        self._ref = _integrated
        self._prelim = None if _integrated is not None else _prelim
        self._subscriptions = []

    @property
    def doc(self):
        if self._doc is None:
            raise RuntimeError("Not integrated in a document yet")
        return self._doc

    @property
    def integrated(self):
        if self._ref is None:
            raise RuntimeError("Not integrated in a document yet")
        return self._ref

    @property
    def is_prelim(self) -> bool:
        return self._ref is None

    @property
    def is_integrated(self) -> bool:
        return self._ref is not None

    @property
    def prelim(self):
        return self._prelim

    def _integrate(self, doc, ref) -> None:
        self._doc = doc
        self._ref = ref

    @property
    def parent(self):
        inner = self.integrated.parent()
        return None if inner is None else _integrated_to_wrapper(self.doc, inner)

    def __str__(self) -> str:
        return self.integrated.get_string()

    def __eq__(self, other) -> bool:
        if isinstance(other, _XmlBase):
            return self.integrated.key() == other.integrated.key()
        return NotImplemented

    def __hash__(self) -> int:
        return hash(self.integrated.key())

    def observe(self, callback) -> Subscription:
        observer = self.doc._observe_xml(self.integrated)
        subscription = Subscription(self.doc, observer)
        self.doc._xml_observers[observer] = (self, callback, arg_count(callback))
        self._subscriptions.append(subscription)
        return subscription

    def observe_deep(self, callback) -> Subscription:
        observer = self.doc._observe_deep_xml(self.integrated)
        subscription = Subscription(self.doc, observer)
        self.doc._deep_observers[observer] = (callback, arg_count(callback))
        self._subscriptions.append(subscription)
        return subscription

    def unobserve(self, subscription) -> None:
        self._subscriptions.remove(subscription)
        subscription.drop()

    def to_py(self):
        raise ValueError("XmlFragment has no Python equivalent")


class XmlFragment(_XmlBase):
    """A shared xml fragment: the root the other xml nodes live in."""

    def __init__(self, init=(), *, _doc=None, _integrated=None) -> None:
        super().__init__(_doc=_doc, _integrated=_integrated, _prelim=list(init))

    def _get_or_insert(self, doc, name):
        self._doc = doc
        self._ref = doc._doc.get_or_insert_xml_fragment(name)

    def _init(self) -> None:
        prelim, self._prelim = self._prelim, None
        if not prelim:
            return
        # One transaction for the whole tree: appending an element with children is one change.
        with self.doc.transaction():
            for child in prelim:
                self.children.append(child)

    @property
    def children(self) -> XmlChildrenView:
        return XmlChildrenView(self)

    def __len__(self) -> int:
        if self._ref is None:
            return len(self._prelim)
        return len(self._ref)

    def __repr__(self) -> str:
        return f"XmlFragment({str(self)!r})"


class XmlElement(XmlFragment):
    """A shared xml element: a tag name, attributes and children."""

    def __init__(
        self, tag=None, attributes=None, contents=None, *, _doc=None, _integrated=None
    ) -> None:
        _XmlBase.__init__(self, _doc=_doc, _integrated=_integrated, _prelim=None)
        if _integrated is not None:
            return
        if tag is None:
            raise ValueError("XmlElement requires a tag name")
        self._tag = tag
        self._attributes = {} if attributes is None else dict(attributes)
        self._prelim = list(contents or ())

    def _get_or_insert(self, doc, name):
        raise ValueError(
            "Cannot get an XmlElement from a doc, get an XmlFragment instead"
        )

    def _init(self) -> None:
        # One transaction for attributes and children alike: appending the element is one change.
        with self.doc.transaction():
            for key, value in self._attributes.items():
                self.attributes[key] = value
            for child in self._prelim or ():
                self.children.append(child)
        self._prelim = None

    @property
    def tag(self) -> str:
        if self._ref is None:
            return self._tag
        return self._ref.tag()

    @property
    def attributes(self) -> XmlAttributesView:
        return XmlAttributesView(self)

    def to_py(self):
        raise ValueError("XmlElement has no Python equivalent")

    def __repr__(self) -> str:
        return f"XmlElement({self.tag!r})"


class XmlText(_XmlBase):
    """A shared xml text: a text node that renders its formatting as nested elements."""

    def __init__(self, init="", *, _doc=None, _integrated=None) -> None:
        super().__init__(_doc=_doc, _integrated=_integrated, _prelim=init)

    def _get_or_insert(self, doc, name):
        raise ValueError("Cannot get an XmlText from a doc, get an XmlFragment instead")

    def _init(self) -> None:
        if self._prelim:
            self.insert(0, self._prelim)
        self._prelim = None

    def to_py(self):
        if self._ref is None:
            return self._prelim
        return str(self)

    def __str__(self) -> str:
        if self._ref is None:
            return self._prelim or ""
        return self._ref.get_string()

    def __len__(self) -> int:
        if self._ref is None:
            return len(self._prelim)
        return self._ref.len()

    def __iadd__(self, value):
        self.insert(len(self), value)
        return self

    def insert(self, index: int, value: str, attrs=None) -> None:
        self.integrated.insert(index, value, {} if attrs is None else attrs)

    def insert_embed(self, index: int, value, attrs=None) -> None:
        kind = _embedded_kind(value)
        if kind is None:
            self.integrated.insert_embed(index, value, {} if attrs is None else attrs)
            return
        name = value.tag if isinstance(value, XmlElement) else None
        value._integrate(self.doc, self.integrated.insert_type(index, kind, name))
        if isinstance(value, _XmlBase):
            value._init()

    @property
    def attributes(self) -> XmlAttributesView:
        return XmlAttributesView(self)

    def format(self, start: int, stop: int, attrs) -> None:
        if len(self) > 0:
            self.integrated.format(start, stop, attrs)

    def diff(self):
        return [
            (_diff_value(self.doc, value), attrs)
            for value, attrs in self.integrated.diff()
        ]

    def __delitem__(self, index) -> None:
        if isinstance(index, slice):
            _check_slice(index, index)
            start = 0 if index.start is None else index.start
            stop = len(self) if index.stop is None else index.stop
            self.integrated.remove_range(start, stop)
            return
        if not isinstance(index, int):
            raise TypeError(f"Invalid index type: {type(index)}")
        position = index + len(self) if index < 0 else index
        self.integrated.remove_range(position, position + 1)

    def clear(self) -> None:
        self.integrated.remove_range(0, len(self))

    def __repr__(self) -> str:
        return f"XmlText({self.to_py()!r})"


def _is_fragment(value) -> bool:
    """A plain fragment: an element is a fragment too, but only fragments may be stored."""
    return isinstance(value, XmlFragment) and not isinstance(value, XmlElement)


class XmlAttributesView:
    """The attributes of an element, as a mutable mapping."""

    def __init__(self, element: XmlElement) -> None:
        self._element = element

    @property
    def _ref(self):
        return self._element.integrated

    def get(self, key, default=None):
        value = self._ref.attribute(key)
        return default if value is None else value

    def __getitem__(self, key):
        value = self._ref.attribute(key)
        if value is None:
            raise KeyError(key)
        return value

    def __setitem__(self, key, value) -> None:
        self._ref.insert_attribute(key, value)

    def __delitem__(self, key) -> None:
        if not self._ref.remove_attribute(key):
            raise KeyError(key)

    def __contains__(self, key) -> bool:
        return self._ref.attribute(key) is not None

    def __len__(self) -> int:
        return len(self._ref.attributes())

    def __iter__(self):
        return iter(self._ref.attributes())

    def __repr__(self) -> str:
        return f"XmlAttributesView({list(self)!r})"


class XmlChildrenView:
    """The children of a fragment or element, as a mutable sequence of nodes."""

    def __init__(self, parent: XmlFragment) -> None:
        self._parent = parent

    @property
    def _ref(self):
        return self._parent.integrated

    def __len__(self) -> int:
        return len(self._ref)

    def __getitem__(self, index):
        if isinstance(index, slice):
            _check_slice(index, index)
            start = 0 if index.start is None else index.start
            stop = len(self) if index.stop is None else index.stop
            return [
                _integrated_to_wrapper(self._parent.doc, self._ref.get(position))
                for position in range(start, stop)
            ]
        if not isinstance(index, int):
            raise TypeError(f"Invalid index type: {type(index)}")
        position = index + len(self) if index < 0 else index
        if position < 0 or position >= len(self):
            raise IndexError("Index out of range")
        return _integrated_to_wrapper(self._parent.doc, self._ref.get(position))

    def __setitem__(self, index, value) -> None:
        self._ref.remove_range(index, index + 1)
        self.insert(index, value)

    def __delitem__(self, index) -> None:
        if isinstance(index, slice):
            _check_slice(index, index)
            start = 0 if index.start is None else index.start
            stop = len(self) if index.stop is None else index.stop
            self._ref.remove_range(start, stop)
            return
        if not isinstance(index, int):
            raise TypeError(f"Invalid index type: {type(index)}")
        position = index + len(self) if index < 0 else index
        self._ref.remove_range(position, position + 1)

    def __iter__(self):
        # Membership is snapshotted when iter() is called: an edit during iteration is not seen.
        return iter([self[index] for index in range(len(self))])

    def insert(self, index: int, element) -> None:
        if index > len(self):
            raise IndexError("Index out of range")
        if isinstance(element, str):
            element = XmlText(element)
        # One transaction for the node and the content it brings: appending an element with text is
        # one change, as it is in Yjs.
        with self._parent.doc.transaction():
            if isinstance(element, XmlText):
                if element.is_integrated:
                    raise ValueError("Cannot insert an integrated XmlText")
                element._integrate(
                    self._parent.doc, self._ref.insert_str(index, str(element))
                )
                return
            if isinstance(element, XmlElement):
                if element.is_integrated:
                    raise ValueError("Cannot insert an integrated XmlElement")
                element._integrate(
                    self._parent.doc, self._ref.insert_element(index, element.tag)
                )
                element._init()
                return
        raise TypeError(f"Cannot add value to XML: {element!r}")

    def append(self, element) -> None:
        self.insert(len(self), element)

    def __repr__(self) -> str:
        return f"XmlChildrenView({list(self)!r})"
