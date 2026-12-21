# pickle check: round trips for each protocol, shared and self-referencing
# objects, your own classes, several pickles in one file, and pickles
# that CPython 3 wrote (protocols 2-5) loaded here. Runs the same on a PC
# with CPython's pickle. Fits the 40x15 screen: prints only failures and a
# summary.
import pickle

fails = 0
checks = 0


def check(what, ok):
    global fails, checks
    checks += 1
    if not ok:
        fails += 1
        print("FAIL", what[:34])


class Point:
    def __init__(self, x, y):
        self.x, self.y = x, y

    def __eq__(self, o):
        return isinstance(o, Point) and (self.x, self.y) == (o.x, o.y)


class Saved:
    def __init__(self, v):
        self.v = v
        self.cache = "drop"

    def __getstate__(self):
        return {"v": self.v}

    def __setstate__(self, st):
        self.v = st["v"]
        self.cache = None


VALUES = [None, True, False, 0, 255, 65536, -1, -129, 2**31, -2**31 - 1,
          2**70, -(10**40), 1.5, -0.25, "", "Привіт ▲", "x" * 300, b"",
          b"\x00\xff", bytearray(b"ab"), (), (1,), (1, 2, 3), (1, 2, 3, 4),
          [1, [2, [3]]], list(range(1500)), {"a": 1, 2: "b", (1, 2): [3]},
          {1, 2, 3}, Point(1, "two")]

for proto in (2, 3, 4, 5):
    for v in VALUES:
        r = pickle.loads(pickle.dumps(v, proto))
        check("p%d %r" % (proto, v), type(r) is type(v) and r == v)
    a = [1]
    a.append(a)
    r = pickle.loads(pickle.dumps(a, proto))
    check("p%d self list" % proto, r[1] is r)
    s = [1]
    r = pickle.loads(pickle.dumps({"p": s, "q": s}, proto))
    check("p%d shared" % proto, r["p"] is r["q"])
    p = Point(0, 0)
    p.me = p
    r = pickle.loads(pickle.dumps(p, proto))
    check("p%d self obj" % proto, r.me is r)
    r = pickle.loads(pickle.dumps(Saved(7), proto))
    check("p%d getstate" % proto, r.v == 7 and r.cache is None)
    check("p%d class" % proto, pickle.loads(pickle.dumps(Point, proto)) is Point)

# several pickles one after another in a file
with open("pickle_test.pkl", "wb") as f:
    pickle.dump(1, f)
    pickle.dump("two", f)
    pickle.dump([3], f)
with open("pickle_test.pkl", "rb") as f:
    got = (pickle.load(f), pickle.load(f), pickle.load(f))
check("file of 3", got == (1, "two", [3]))
try:
    import os
    os.remove("pickle_test.pkl")
except (ImportError, AttributeError, OSError):
    pass

# a function is refused unless find_class() allows it (ours only)
if hasattr(pickle, "_SAFE"):
    try:
        pickle.loads(b"\x80\x04\x8c\x08builtins\x8c\x03len\x93.")
        check("len refused", False)
    except pickle.UnpicklingError:
        check("len refused", True)

# from CPython 3: SAMPLE pickled with protocols 2 to 5
SAMPLE = {"name": "MK-52", "keys": [1, 255, 65536, -7, 2**70], "f": -0.25,
          "b": b"\x00\xff", "t": (1, "two"), "s": {3}, "ba": bytearray(b"z"),
          "p": Point(3, "four"), "none": None, "yes": True}
CPYTHON = {
    2: b'\x80\x02}q\x00(X\x04\x00\x00\x00nameq\x01X\x05\x00\x00\x00MK-52q\x02X\x04\x00\x00\x00keysq\x03]q\x04(K\x01K\xffJ\x00\x00\x01\x00J\xf9\xff\xff\xff\x8a\t\x00\x00\x00\x00\x00\x00\x00\x00@eX\x01\x00\x00\x00fq\x05G\xbf\xd0\x00\x00\x00\x00\x00\x00X\x01\x00\x00\x00bq\x06c_codecs\nencode\nq\x07X\x03\x00\x00\x00\x00\xc3\xbfq\x08X\x06\x00\x00\x00latin1q\t\x86q\nRq\x0bX\x01\x00\x00\x00tq\x0cK\x01X\x03\x00\x00\x00twoq\r\x86q\x0eX\x01\x00\x00\x00sq\x0fc__builtin__\nset\nq\x10]q\x11K\x03a\x85q\x12Rq\x13X\x02\x00\x00\x00baq\x14c__builtin__\nbytearray\nq\x15h\x07X\x01\x00\x00\x00zq\x16h\t\x86q\x17Rq\x18\x85q\x19Rq\x1aX\x01\x00\x00\x00pq\x1bc__main__\nPoint\nq\x1c)\x81q\x1d}q\x1e(X\x01\x00\x00\x00xq\x1fK\x03X\x01\x00\x00\x00yq X\x04\x00\x00\x00fourq!ubX\x04\x00\x00\x00noneq"NX\x03\x00\x00\x00yesq#\x88u.',
    3: b'\x80\x03}q\x00(X\x04\x00\x00\x00nameq\x01X\x05\x00\x00\x00MK-52q\x02X\x04\x00\x00\x00keysq\x03]q\x04(K\x01K\xffJ\x00\x00\x01\x00J\xf9\xff\xff\xff\x8a\t\x00\x00\x00\x00\x00\x00\x00\x00@eX\x01\x00\x00\x00fq\x05G\xbf\xd0\x00\x00\x00\x00\x00\x00X\x01\x00\x00\x00bq\x06C\x02\x00\xffq\x07X\x01\x00\x00\x00tq\x08K\x01X\x03\x00\x00\x00twoq\t\x86q\nX\x01\x00\x00\x00sq\x0bcbuiltins\nset\nq\x0c]q\rK\x03a\x85q\x0eRq\x0fX\x02\x00\x00\x00baq\x10cbuiltins\nbytearray\nq\x11C\x01zq\x12\x85q\x13Rq\x14X\x01\x00\x00\x00pq\x15c__main__\nPoint\nq\x16)\x81q\x17}q\x18(X\x01\x00\x00\x00xq\x19K\x03X\x01\x00\x00\x00yq\x1aX\x04\x00\x00\x00fourq\x1bubX\x04\x00\x00\x00noneq\x1cNX\x03\x00\x00\x00yesq\x1d\x88u.',
    4: b'\x80\x04\x95\xcd\x00\x00\x00\x00\x00\x00\x00}\x94(\x8c\x04name\x94\x8c\x05MK-52\x94\x8c\x04keys\x94]\x94(K\x01K\xffJ\x00\x00\x01\x00J\xf9\xff\xff\xff\x8a\t\x00\x00\x00\x00\x00\x00\x00\x00@e\x8c\x01f\x94G\xbf\xd0\x00\x00\x00\x00\x00\x00\x8c\x01b\x94C\x02\x00\xff\x94\x8c\x01t\x94K\x01\x8c\x03two\x94\x86\x94\x8c\x01s\x94\x8f\x94(K\x03\x90\x8c\x02ba\x94\x8c\x08builtins\x94\x8c\tbytearray\x94\x93\x94C\x01z\x94\x85\x94R\x94\x8c\x01p\x94\x8c\x08__main__\x94\x8c\x05Point\x94\x93\x94)\x81\x94}\x94(\x8c\x01x\x94K\x03\x8c\x01y\x94\x8c\x04four\x94ub\x8c\x04none\x94N\x8c\x03yes\x94\x88u.',
    5: b'\x80\x05\x95\xb7\x00\x00\x00\x00\x00\x00\x00}\x94(\x8c\x04name\x94\x8c\x05MK-52\x94\x8c\x04keys\x94]\x94(K\x01K\xffJ\x00\x00\x01\x00J\xf9\xff\xff\xff\x8a\t\x00\x00\x00\x00\x00\x00\x00\x00@e\x8c\x01f\x94G\xbf\xd0\x00\x00\x00\x00\x00\x00\x8c\x01b\x94C\x02\x00\xff\x94\x8c\x01t\x94K\x01\x8c\x03two\x94\x86\x94\x8c\x01s\x94\x8f\x94(K\x03\x90\x8c\x02ba\x94\x96\x01\x00\x00\x00\x00\x00\x00\x00z\x94\x8c\x01p\x94\x8c\x08__main__\x94\x8c\x05Point\x94\x93\x94)\x81\x94}\x94(\x8c\x01x\x94K\x03\x8c\x01y\x94\x8c\x04four\x94ub\x8c\x04none\x94N\x8c\x03yes\x94\x88u.',
}
for proto in sorted(CPYTHON):
    r = pickle.loads(CPYTHON[proto])
    check("cpython p%d" % proto, r == SAMPLE and type(r["ba"]) is bytearray)

print("pickle: %d/%d ok" % (checks - fails, checks))
