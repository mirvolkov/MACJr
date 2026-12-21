"""pickle: Python objects to bytes and back, in CPython's binary format.

    import pickle
    data = pickle.dumps({"hi": [1, 2.5, b"x"]})   # bytes
    obj = pickle.loads(data)
    with open("save.pkl", "wb") as f:
        pickle.dump(obj, f)

Files are interchangeable with CPython's pickle: this module writes
protocols 2 to 5 (4 by default, as CPython 3.8-3.13 do) and reads 1 to 5.

What it handles: None, bool, int (any size), float, str, bytes, bytearray,
tuple, list, dict, set, objects that appear more than once or contain
themselves, and instances of your own classes (their __dict__, or what
__getstate__/__setstate__ or __reduce__ say). Classes and functions travel
by name, so they must be defined at the top level of a module or the script.

Limits on the board: floats are single precision here, so a CPython float
loses digits when it is loaded; a frozenset loads as a set (this build has no
frozenset); protocol 5's out-of-band buffers and persistent IDs are not
supported.

Loading never calls an arbitrary function. It accepts only a short list of
built-in types and helpers, plus classes (not functions) found by name;
subclass Unpickler and override find_class() to allow more. Still, only
load data you trust: a class's own __init__, __setstate__ or __reduce__
target can do anything.
"""
import struct
import sys

HIGHEST_PROTOCOL = 5
DEFAULT_PROTOCOL = 4


class PickleError(Exception):
    pass


class PicklingError(PickleError):
    pass


class UnpicklingError(PickleError):
    pass


# Opcodes (CPython's Lib/pickle.py names), as byte values.
MARK = 0x28          # (
STOP = 0x2E          # .
POP = 0x30           # 0
POP_MARK = 0x31      # 1
DUP = 0x32           # 2
FLOAT = 0x46         # F
INT = 0x49           # I
BININT = 0x4A        # J
BININT1 = 0x4B       # K
LONG = 0x4C          # L
BININT2 = 0x4D       # M
NONE = 0x4E          # N
REDUCE = 0x52        # R
BINSTRING = 0x54     # T
SHORT_BINSTRING = 0x55  # U
BINUNICODE = 0x58    # X
APPEND = 0x61        # a
BUILD = 0x62         # b
GLOBAL = 0x63        # c
DICT = 0x64          # d
EMPTY_DICT = 0x7D    # }
APPENDS = 0x65       # e
GET = 0x67           # g
BINGET = 0x68        # h
INST = 0x69          # i
LONG_BINGET = 0x6A   # j
LIST = 0x6C          # l
EMPTY_LIST = 0x5D    # ]
OBJ = 0x6F           # o
PUT = 0x70           # p
BINPUT = 0x71        # q
LONG_BINPUT = 0x72   # r
SETITEM = 0x73       # s
TUPLE = 0x74         # t
EMPTY_TUPLE = 0x29   # )
SETITEMS = 0x75      # u
BINFLOAT = 0x47      # G
PROTO = 0x80
NEWOBJ = 0x81
TUPLE1 = 0x85
TUPLE2 = 0x86
TUPLE3 = 0x87
NEWTRUE = 0x88
NEWFALSE = 0x89
LONG1 = 0x8A
LONG4 = 0x8B
BINBYTES = 0x42      # B
SHORT_BINBYTES = 0x43  # C
SHORT_BINUNICODE = 0x8C
BINUNICODE8 = 0x8D
BINBYTES8 = 0x8E
EMPTY_SET = 0x8F
ADDITEMS = 0x90
FROZENSET = 0x91
NEWOBJ_EX = 0x92
STACK_GLOBAL = 0x93
MEMOIZE = 0x94
FRAME = 0x95
BYTEARRAY8 = 0x96

_BATCH = 1000  # items per APPENDS/SETITEMS/ADDITEMS, as CPython


def _encode_long(x):
    """x as little-endian two's complement in the fewest bytes (b'' for 0)."""
    if x == 0:
        return b""
    n, lim = 1, 128
    while not -lim <= x < lim:
        n += 1
        lim <<= 8
    if x < 0:
        x += 1 << (8 * n)
    out = bytearray(n)
    for i in range(n):
        out[i] = x & 0xFF
        x >>= 8
    return bytes(out)


def _decode_long(data):
    x = 0
    for i in range(len(data) - 1, -1, -1):
        x = (x << 8) | data[i]
    if data and data[-1] & 0x80:
        x -= 1 << (8 * len(data))
    return x


def _object_attr(name):
    return getattr(object, name, None)


def _own(cls, name):
    """cls's `name` method, unless it is just object's default (CPython)."""
    m = getattr(cls, name, None)
    return m if m is not None and m is not _object_attr(name) else None


def _whichmodule(obj, name):
    """Name of the module that has `obj` as `name` (MicroPython classes have
    no __module__, so look for it)."""
    mod = getattr(obj, "__module__", None)
    if mod:
        return mod
    import builtins
    import __main__

    if getattr(builtins, name, None) is obj:
        return "builtins"
    if getattr(__main__, name, None) is obj:
        return "__main__"
    for modname, module in list(sys.modules.items()):
        if module is not None and getattr(module, name, None) is obj:
            return modname
    raise PicklingError("can't pickle %r: not found in any module" % (obj,))


class Pickler:
    def __init__(self, file, protocol=None):
        if protocol is None:
            protocol = DEFAULT_PROTOCOL
        if protocol < 0:
            protocol = HIGHEST_PROTOCOL
        if protocol < 2 or protocol > HIGHEST_PROTOCOL:
            raise ValueError("pickle protocol must be 2..%d" % HIGHEST_PROTOCOL)
        self.proto = protocol
        self._file = file
        self._out = []
        self.memo = {}  # id(obj) -> (index, obj); obj kept alive

    def dump(self, obj):
        self._out = [bytes((PROTO, self.proto))]
        self.save(obj)
        self._out.append(b".")
        self._file.write(b"".join(self._out))
        self._out = []

    # -- output helpers
    def _w(self, data):
        self._out.append(data)

    def _op(self, code, data=b""):
        self._out.append(bytes((code,)) + data)

    def memoize(self, obj):
        idx = len(self.memo)
        if self.proto >= 4:
            self._op(MEMOIZE)
        elif idx < 256:
            self._op(BINPUT, bytes((idx,)))
        else:
            self._op(LONG_BINPUT, struct.pack("<I", idx))
        self.memo[id(obj)] = (idx, obj)

    def _get(self, idx):
        if idx < 256:
            self._op(BINGET, bytes((idx,)))
        else:
            self._op(LONG_BINGET, struct.pack("<I", idx))

    # -- dispatch
    def save(self, obj):
        t = type(obj)
        if obj is None:
            return self._op(NONE)
        if t is bool:
            return self._op(NEWTRUE if obj else NEWFALSE)
        if t is int:
            return self.save_int(obj)
        if t is float:
            return self._op(BINFLOAT, struct.pack(">d", obj))
        m = self.memo.get(id(obj))
        if m is not None:
            return self._get(m[0])
        f = self._dispatch.get(t)
        if f is not None:
            return f(self, obj)
        if isinstance(obj, type) or t.__name__ == "function":
            return self.save_global(obj)
        return self.save_object(obj)

    def save_int(self, obj):
        if 0 <= obj <= 0xFF:
            self._op(BININT1, bytes((obj,)))
        elif 0 <= obj <= 0xFFFF:
            self._op(BININT2, struct.pack("<H", obj))
        elif -0x80000000 <= obj <= 0x7FFFFFFF:
            self._op(BININT, struct.pack("<i", obj))
        else:
            data = _encode_long(obj)
            if len(data) < 256:
                self._op(LONG1, bytes((len(data),)) + data)
            else:
                self._op(LONG4, struct.pack("<i", len(data)) + data)

    def save_str(self, obj):
        data = obj.encode("utf-8")
        n = len(data)
        if n < 256 and self.proto >= 4:
            self._op(SHORT_BINUNICODE, bytes((n,)))
        elif n > 0xFFFFFFFF and self.proto >= 4:
            self._op(BINUNICODE8, struct.pack("<Q", n))
        else:
            self._op(BINUNICODE, struct.pack("<I", n))
        self._w(data)
        self.memoize(obj)

    def save_bytes(self, obj):
        if self.proto < 3:  # as CPython: codecs.encode(text, 'latin1')
            if not obj:
                return self.save_reduce(bytes, (), obj=obj)
            self._op(GLOBAL, b"_codecs\nencode\n")
            self.save(("".join([chr(b) for b in obj]), "latin1"))
            self._op(REDUCE)
            return self.memoize(obj)
        n = len(obj)
        if n < 256:
            self._op(SHORT_BINBYTES, bytes((n,)))
        elif n > 0xFFFFFFFF and self.proto >= 4:
            self._op(BINBYTES8, struct.pack("<Q", n))
        else:
            self._op(BINBYTES, struct.pack("<I", n))
        self._w(bytes(obj))
        self.memoize(obj)

    def save_bytearray(self, obj):
        if self.proto < 5:
            return self.save_reduce(bytearray, (bytes(obj),), obj=obj)
        self._op(BYTEARRAY8, struct.pack("<Q", len(obj)))
        self._w(bytes(obj))
        self.memoize(obj)

    def save_tuple(self, obj):
        n = len(obj)
        if n == 0:
            return self._op(EMPTY_TUPLE)
        if n <= 3:
            for x in obj:
                self.save(x)
            m = self.memo.get(id(obj))
            if m is not None:  # it contains itself: drop the items, fetch it
                self._w(bytes((POP,)) * n)
                return self._get(m[0])
            self._op((TUPLE1, TUPLE2, TUPLE3)[n - 1])
        else:
            self._op(MARK)
            for x in obj:
                self.save(x)
            m = self.memo.get(id(obj))
            if m is not None:
                self._op(POP_MARK)
                return self._get(m[0])
            self._op(TUPLE)
        self.memoize(obj)

    def save_list(self, obj):
        self._op(EMPTY_LIST)
        self.memoize(obj)
        self._batch_appends(iter(obj))

    def _batch_appends(self, items):
        while True:
            batch = []
            for x in items:
                batch.append(x)
                if len(batch) == _BATCH:
                    break
            if not batch:
                return
            if len(batch) == 1:
                self.save(batch[0])
                self._op(APPEND)
            else:
                self._op(MARK)
                for x in batch:
                    self.save(x)
                self._op(APPENDS)
            if len(batch) < _BATCH:
                return

    def save_dict(self, obj):
        self._op(EMPTY_DICT)
        self.memoize(obj)
        self._batch_setitems(iter(obj.items()))

    def _batch_setitems(self, items):
        while True:
            batch = []
            for kv in items:
                batch.append(kv)
                if len(batch) == _BATCH:
                    break
            if not batch:
                return
            if len(batch) == 1:
                self.save(batch[0][0])
                self.save(batch[0][1])
                self._op(SETITEM)
            else:
                self._op(MARK)
                for k, v in batch:
                    self.save(k)
                    self.save(v)
                self._op(SETITEMS)
            if len(batch) < _BATCH:
                return

    def save_set(self, obj):
        if self.proto < 4:
            return self.save_reduce(set, (list(obj),), obj=obj)
        self._op(EMPTY_SET)
        self.memoize(obj)
        items = list(obj)
        for i in range(0, len(items), _BATCH):
            self._op(MARK)
            for x in items[i:i + _BATCH]:
                self.save(x)
            self._op(ADDITEMS)

    def save_global(self, obj, name=None):
        if name is None:
            name = getattr(obj, "__qualname__", None) or obj.__name__
        module = _whichmodule(obj, name)
        if self.proto >= 4:
            self.save(module)
            self.save(name)
            self._op(STACK_GLOBAL)
        else:
            if self.proto == 2 and module == "builtins":
                module = "__builtin__"  # what CPython writes for Python 2
            self._op(GLOBAL, (module + "\n" + name + "\n").encode("utf-8"))
        self.memoize(obj)

    def save_object(self, obj):
        cls = type(obj)
        reduce = _own(cls, "__reduce_ex__")
        rv = None
        if reduce is not None:
            rv = obj.__reduce_ex__(self.proto)
        elif _own(cls, "__reduce__") is not None:
            rv = obj.__reduce__()
        if rv is not None:
            if isinstance(rv, str):
                return self.save_global(obj, rv)
            return self.save_reduce(*rv, obj=obj)
        # The default: cls.__new__(cls, *args), then its state.
        getnewargs = _own(cls, "__getnewargs__")
        args = obj.__getnewargs__() if getnewargs is not None else ()
        if _own(cls, "__getstate__") is not None:
            state = obj.__getstate__()
        else:
            state = getattr(obj, "__dict__", None) or None
        self.save_global(cls)
        self.save(tuple(args))
        self._op(NEWOBJ)
        self.memoize(obj)
        if state is not None:
            self.save(state)
            self._op(BUILD)

    def save_reduce(self, func, args, state=None, listitems=None, dictitems=None, obj=None):
        self.save(func)
        self.save(tuple(args))
        self._op(REDUCE)
        if obj is not None:
            m = self.memo.get(id(obj))
            if m is not None:  # an item referred back to obj while saving args
                self._op(POP)
                return self._get(m[0])
            self.memoize(obj)
        if listitems is not None:
            self._batch_appends(listitems)
        if dictitems is not None:
            self._batch_setitems(dictitems)
        if state is not None:
            self.save(state)
            self._op(BUILD)

    _dispatch = {
        str: save_str,
        bytes: save_bytes,
        bytearray: save_bytearray,
        tuple: save_tuple,
        list: save_list,
        dict: save_dict,
        set: save_set,
    }


# -- loading

def _codecs_encode(text, encoding="utf-8"):
    """codecs.encode() as protocol 2 uses it to store bytes."""
    if encoding in ("latin1", "latin-1", "iso-8859-1"):
        return bytes([ord(c) for c in text])
    return text.encode(encoding)


def _reconstructor(cls, base, state):
    """copyreg._reconstructor, used by protocols 0 and 1."""
    if base is object:
        return _new(cls, ())
    obj = _new(cls, (state,))
    if base.__init__ is not object.__init__:
        base.__init__(obj, state)
    return obj


def _new(cls, args, kwargs=None):
    """cls.__new__(cls, *args): MicroPython's classes have no __new__ of their
    own, so use object's (or call a built-in type)."""
    new = getattr(cls, "__new__", None)
    if new is not None:
        return new(cls, *args, **(kwargs or {}))
    if not args and not kwargs:
        try:
            return object.__new__(cls)
        except TypeError:  # a built-in type
            pass
    return cls(*args, **(kwargs or {}))


def _frozenset(items=()):
    try:
        return frozenset(items)
    except NameError:  # not in this MicroPython
        return set(items)


def _builtin(name):
    import builtins

    return getattr(builtins, name, None)


# (module, name) -> what find_class returns; None = the builtin of that name.
_SAFE = {
    ("builtins", "set"): None,
    ("builtins", "bytearray"): None,
    ("builtins", "bytes"): None,
    ("builtins", "list"): None,
    ("builtins", "dict"): None,
    ("builtins", "tuple"): None,
    ("builtins", "int"): None,
    ("builtins", "float"): None,
    ("builtins", "str"): None,
    ("builtins", "bool"): None,
    ("builtins", "complex"): None,
    ("builtins", "object"): None,
    ("builtins", "frozenset"): _frozenset,
    ("_codecs", "encode"): _codecs_encode,
    ("codecs", "encode"): _codecs_encode,
    ("copyreg", "_reconstructor"): _reconstructor,
    ("copy_reg", "_reconstructor"): _reconstructor,
    ("pickle", "_codecs_encode"): _codecs_encode,
}

_MARK = object()  # the stack's mark


class Unpickler:
    def __init__(self, file):
        self._file = file
        self.memo = {}

    def find_class(self, module, name):
        if module == "__builtin__":
            module = "builtins"
        key = (module, name)
        if key in _SAFE:
            obj = _SAFE[key]
            if obj is None:
                obj = _builtin(name)
            if obj is not None:
                return obj
        obj = __import__(module)
        for part in module.split(".")[1:]:
            obj = getattr(obj, part)
        for part in name.split("."):
            obj = getattr(obj, part, None)
            if obj is None:
                raise UnpicklingError("no %s.%s" % (module, name))
        if not isinstance(obj, type):
            raise UnpicklingError("refusing %s.%s: not a class (override find_class)" % (module, name))
        return obj

    def load(self):
        f = self._file
        start = f.tell() if hasattr(f, "tell") else None
        data = f.read()
        obj, used = self._load(data)
        if start is not None and used < len(data) and hasattr(f, "seek"):
            f.seek(start + used)  # leave the rest for the next load()
        return obj

    def _load(self, data):
        self._d = data
        self._i = 0
        self._stack = []
        self.memo = {}
        stack = self._stack
        ops = self._ops
        n = len(data)
        try:
            while True:
                if self._i >= n:
                    raise EOFError
                code = data[self._i]
                self._i += 1
                if code == STOP:
                    return stack.pop(), self._i
                f = ops.get(code)
                if f is None:
                    raise UnpicklingError("unsupported opcode 0x%02x" % code)
                f(self)
        except IndexError:
            raise UnpicklingError("truncated or corrupt pickle")

    # -- input helpers
    def _read(self, k):
        i = self._i
        if i + k > len(self._d):
            raise UnpicklingError("truncated pickle")
        self._i = i + k
        return self._d[i:i + k]

    def _byte(self):
        b = self._d[self._i]
        self._i += 1
        return b

    def _u32(self):
        return struct.unpack("<I", self._read(4))[0]

    def _u64(self):
        return struct.unpack("<Q", self._read(8))[0]

    def _line(self):
        d, i = self._d, self._i
        j = d.find(b"\n", i)
        if j < 0:
            raise UnpicklingError("truncated pickle")
        self._i = j + 1
        return d[i:j]

    def _pop_mark(self):
        s = self._stack
        k = len(s) - 1
        while s[k] is not _MARK:
            k -= 1
        items = s[k + 1:]
        while len(s) > k:
            s.pop()
        return items

    def _push(self, x):
        self._stack.append(x)

    # -- opcodes
    def _proto(self):
        p = self._byte()
        if p > HIGHEST_PROTOCOL:
            raise UnpicklingError("unsupported pickle protocol %d" % p)

    def _frame(self):
        self._read(8)  # the frame's length: we hold the whole pickle anyway

    def _none(self):
        self._push(None)

    def _true(self):
        self._push(True)

    def _false(self):
        self._push(False)

    def _int(self):
        s = self._line()
        if s == b"00":
            self._push(False)
        elif s == b"01":
            self._push(True)
        else:
            self._push(int(s))

    def _binint(self):
        self._push(struct.unpack("<i", self._read(4))[0])

    def _binint1(self):
        self._push(self._byte())

    def _binint2(self):
        self._push(struct.unpack("<H", self._read(2))[0])

    def _long(self):
        s = self._line()
        if s.endswith(b"L"):
            s = s[:-1]
        self._push(int(s))

    def _long1(self):
        self._push(_decode_long(self._read(self._byte())))

    def _long4(self):
        n = struct.unpack("<i", self._read(4))[0]
        if n < 0:
            raise UnpicklingError("negative LONG4 size")
        self._push(_decode_long(self._read(n)))

    def _float(self):
        self._push(float(self._line()))

    def _binfloat(self):
        self._push(struct.unpack(">d", self._read(8))[0])

    def _str(self, data):
        self._push(str(data, "utf-8"))

    def _binunicode(self):
        self._str(self._read(self._u32()))

    def _binunicode8(self):
        self._str(self._read(self._u64()))

    def _short_binunicode(self):
        self._str(self._read(self._byte()))

    def _binstring(self):  # Python 2 str: kept as bytes
        n = struct.unpack("<i", self._read(4))[0]
        self._push(bytes(self._read(n)))

    def _short_binstring(self):
        self._push(bytes(self._read(self._byte())))

    def _binbytes(self):
        self._push(bytes(self._read(self._u32())))

    def _short_binbytes(self):
        self._push(bytes(self._read(self._byte())))

    def _binbytes8(self):
        self._push(bytes(self._read(self._u64())))

    def _bytearray8(self):
        self._push(bytearray(self._read(self._u64())))

    def _empty_tuple(self):
        self._push(())

    def _tuple(self):
        self._push(tuple(self._pop_mark()))

    def _tuple1(self):
        self._stack[-1] = (self._stack[-1],)

    def _tuple2(self):
        s = self._stack
        b = s.pop()
        s[-1] = (s[-1], b)

    def _tuple3(self):
        s = self._stack
        c = s.pop()
        b = s.pop()
        s[-1] = (s[-1], b, c)

    def _empty_list(self):
        self._push([])

    def _list(self):
        self._push(self._pop_mark())

    def _append(self):
        x = self._stack.pop()
        self._stack[-1].append(x)

    def _appends(self):
        items = self._pop_mark()
        self._stack[-1].extend(items)

    def _empty_dict(self):
        self._push({})

    def _dict(self):
        items = self._pop_mark()
        self._push({items[i]: items[i + 1] for i in range(0, len(items), 2)})

    def _setitem(self):
        s = self._stack
        v = s.pop()
        k = s.pop()
        s[-1][k] = v

    def _setitems(self):
        items = self._pop_mark()
        d = self._stack[-1]
        for i in range(0, len(items), 2):
            d[items[i]] = items[i + 1]

    def _empty_set(self):
        self._push(set())

    def _additems(self):
        items = self._pop_mark()
        s = self._stack[-1]
        for x in items:
            s.add(x)

    def _frozenset_op(self):
        self._push(_frozenset(self._pop_mark()))

    def _pop(self):
        if self._stack and self._stack[-1] is not _MARK:
            self._stack.pop()
        else:
            self._pop_mark()

    def _pop_mark_op(self):
        self._pop_mark()

    def _dup(self):
        self._push(self._stack[-1])

    def _mark(self):
        self._push(_MARK)

    def _get_op(self):
        self._push(self.memo[int(self._line())])

    def _binget(self):
        self._push(self.memo[self._byte()])

    def _long_binget(self):
        self._push(self.memo[self._u32()])

    def _put(self):
        self.memo[int(self._line())] = self._stack[-1]

    def _binput(self):
        self.memo[self._byte()] = self._stack[-1]

    def _long_binput(self):
        self.memo[self._u32()] = self._stack[-1]

    def _memoize(self):
        self.memo[len(self.memo)] = self._stack[-1]

    def _global(self):
        module = str(self._line(), "utf-8")
        name = str(self._line(), "utf-8")
        self._push(self.find_class(module, name))

    def _stack_global(self):
        s = self._stack
        name = s.pop()
        module = s.pop()
        self._push(self.find_class(module, name))

    def _reduce(self):
        s = self._stack
        args = s.pop()
        func = s.pop()
        self._push(func(*args))

    def _newobj(self):
        s = self._stack
        args = s.pop()
        cls = s.pop()
        self._push(_new(cls, args))

    def _newobj_ex(self):
        s = self._stack
        kwargs = s.pop()
        args = s.pop()
        cls = s.pop()
        self._push(_new(cls, args, kwargs))

    def _inst(self):  # protocol 0
        module = str(self._line(), "utf-8")
        name = str(self._line(), "utf-8")
        cls = self.find_class(module, name)
        self._push(cls(*self._pop_mark()))

    def _obj(self):  # protocol 1
        args = self._pop_mark()
        cls = args.pop(0)
        self._push(cls(*args))

    def _build(self):
        s = self._stack
        state = s.pop()
        inst = s[-1]
        setstate = getattr(inst, "__setstate__", None)
        if setstate is not None and _own(type(inst), "__setstate__") is not None:
            setstate(state)
            return
        slots = None
        if isinstance(state, tuple) and len(state) == 2:
            state, slots = state
        for st in (state, slots):
            if st:
                for k, v in st.items():
                    setattr(inst, k, v)

    _ops = {
        PROTO: _proto, FRAME: _frame, NONE: _none, NEWTRUE: _true, NEWFALSE: _false,
        INT: _int, BININT: _binint, BININT1: _binint1, BININT2: _binint2,
        LONG: _long, LONG1: _long1, LONG4: _long4, FLOAT: _float, BINFLOAT: _binfloat,
        BINUNICODE: _binunicode, BINUNICODE8: _binunicode8, SHORT_BINUNICODE: _short_binunicode,
        BINSTRING: _binstring, SHORT_BINSTRING: _short_binstring,
        BINBYTES: _binbytes, SHORT_BINBYTES: _short_binbytes, BINBYTES8: _binbytes8,
        BYTEARRAY8: _bytearray8,
        EMPTY_TUPLE: _empty_tuple, TUPLE: _tuple, TUPLE1: _tuple1, TUPLE2: _tuple2, TUPLE3: _tuple3,
        EMPTY_LIST: _empty_list, LIST: _list, APPEND: _append, APPENDS: _appends,
        EMPTY_DICT: _empty_dict, DICT: _dict, SETITEM: _setitem, SETITEMS: _setitems,
        EMPTY_SET: _empty_set, ADDITEMS: _additems, FROZENSET: _frozenset_op,
        POP: _pop, POP_MARK: _pop_mark_op, DUP: _dup, MARK: _mark,
        GET: _get_op, BINGET: _binget, LONG_BINGET: _long_binget,
        PUT: _put, BINPUT: _binput, LONG_BINPUT: _long_binput, MEMOIZE: _memoize,
        GLOBAL: _global, STACK_GLOBAL: _stack_global, REDUCE: _reduce,
        NEWOBJ: _newobj, NEWOBJ_EX: _newobj_ex, INST: _inst, OBJ: _obj, BUILD: _build,
    }


class _Bytes:
    """Collects what Pickler writes, for dumps()."""

    def __init__(self):
        self.parts = []

    def write(self, data):
        self.parts.append(data)


def dump(obj, file, protocol=None):
    Pickler(file, protocol).dump(obj)


def dumps(obj, protocol=None):
    out = _Bytes()
    Pickler(out, protocol).dump(obj)
    return b"".join(out.parts)


def load(file):
    return Unpickler(file).load()


def loads(data):
    if isinstance(data, str):
        raise TypeError("loads() wants bytes, not str")
    obj, _ = Unpickler(None)._load(bytes(data))
    return obj
