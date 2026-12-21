"""multiprocessing for MACJr: CPython's API, on the board's processes.

    from multiprocessing import Process, Pipe, Queue, Lock, Pool

    def work(q, n):
        q.put(n * n)

    if __name__ == "__main__":
        q = Queue()
        p = Process(target=work, args=(q, 7))
        p.start()
        print(q.get())      # 49
        p.join()

How it works: a child is another UPYTHON.ELF ("spawn" start method: the
board can't fork), started in the background (the keys stay with the
parent) as `upython --mp <heap KB> <job>`. The job (JSON) names the
function to run (its module and name), the parent's script and working
directory, and the arguments. The child runs the parent's script as module
__mp_main__ -- so code that must run only in the parent goes under
`if __name__ == "__main__":`, as in CPython -- then the function.

Data goes through pipes (/dev/pipe): a message is an 8-hex-digit length
and JSON, sent with one write(), so a message is never mixed with
another's. What can be sent: None, bool, int, float, str, list, tuple,
dict (str keys), bytes; and as Process arguments also Connection, Queue,
Lock and Semaphore (the child gets ends of the same pipes).

Differences from CPython:
  - target and Pool functions must be module-level functions (no lambdas,
    no methods); arguments and results must be what JSON can carry
  - at most 4 processes in all (the parent counts), so 3 children at most
  - Queue.put() waits while the pipe is full (2 KB): there is no feeder
    thread. Take from a queue before joining the process that fills it
  - terminate() and kill() are the same (there are no signals); exitcode
    of a killed child is -9
  - no Value, Array, Manager, Event, Condition (no shared memory)
  - children are always daemons: they end when their parent ends
"""

import json
import os
import select
import sys
import time

EXECUTABLE = "/bin/upython.elf"
_heap_kb = 384  # a child's Python heap (set_child_heap())


class ProcessError(Exception):
    pass


class TimeoutError(ProcessError):
    pass


class Empty(Exception):
    pass


class Full(Exception):
    pass


def cpu_count():
    return 2


def set_child_heap(kb):
    """The Python heap of the children started from now on, in KB."""
    global _heap_kb
    _heap_kb = int(kb)


def set_executable(path):
    global EXECUTABLE
    EXECUTABLE = path


# ---- time ------------------------------------------------------------------


def _deadline(timeout):
    return None if timeout is None else time.ticks_add(time.ticks_ms(), int(timeout * 1000))


def _left(deadline):
    """Seconds left until `deadline` (None: no limit), never below 0."""
    if deadline is None:
        return None
    return max(0, time.ticks_diff(deadline, time.ticks_ms())) / 1000


def _readable(fd, timeout):
    return bool(select.select([fd], [], [], timeout)[0])


# ---- what goes through the pipes ---------------------------------------------


def _enc(o, give):
    """`o` made JSON-ready. Pipe-based objects become descriptors for a
    child (their numbers added to `give`); `give` None: they can't go."""
    if hasattr(o, "_mp_reduce"):
        if give is None:
            raise TypeError("can't send %s through a pipe" % type(o).__name__)
        return o._mp_reduce(give)
    if isinstance(o, tuple):
        return {"__mp__": "tuple", "v": [_enc(x, give) for x in o]}
    if isinstance(o, list):
        return [_enc(x, give) for x in o]
    if isinstance(o, dict):
        return {k: _enc(v, give) for k, v in o.items()}
    if isinstance(o, (bytes, bytearray)):
        return {"__mp__": "bytes", "v": list(o)}
    return o


def _dec(o):
    if isinstance(o, list):
        return [_dec(x) for x in o]
    if isinstance(o, dict):
        kind = o.get("__mp__")
        if kind is None:
            return {k: _dec(v) for k, v in o.items()}
        if kind == "tuple":
            return tuple(_dec(x) for x in o["v"])
        if kind == "bytes":
            return bytes(o["v"])
        if kind == "conn":
            return Connection(o["r"], o["w"])
        if kind == "sem":
            return Semaphore(_fds=(o["r"], o["w"]))
        if kind == "queue":
            return Queue(_state=(o["r"], o["w"], _dec(o["lock"])))
        raise ValueError("unknown " + kind)
    return o


def _dup(fd, give):
    if fd < 0:
        return -1
    d = os.dup(fd)
    give.append(d)
    return d


# ---- Connection, Pipe ----------------------------------------------------------


class Connection:
    """One end of a Pipe(): send()/recv() objects, send_bytes()/recv_bytes()."""

    def __init__(self, r=-1, w=-1):
        self._r = r
        self._w = w

    @property
    def readable(self):
        return self._r >= 0

    @property
    def writable(self):
        return self._w >= 0

    @property
    def closed(self):
        return self._r < 0 and self._w < 0

    def fileno(self):
        return self._r if self._r >= 0 else self._w

    def send_bytes(self, buf):
        if self._w < 0:
            raise OSError("connection is read-only")
        data = ("%08x" % len(buf)).encode() + bytes(buf)
        while data:  # a blocking pipe writes it all at once
            n = os.write(self._w, data)
            data = data[n:]

    def _read_exact(self, n):
        buf = b""
        while len(buf) < n:
            chunk = os.read(self._r, n - len(buf))
            if not chunk:
                raise EOFError
            buf += chunk
        return buf

    def recv_bytes(self):
        if self._r < 0:
            raise OSError("connection is write-only")
        n = int(self._read_exact(8).decode(), 16)
        return self._read_exact(n)

    def send(self, obj):
        self.send_bytes(json.dumps(_enc(obj, None)).encode())

    def recv(self):
        return _dec(json.loads(self.recv_bytes()))

    def poll(self, timeout=0.0):
        """True if recv() has something (or the other end has closed)."""
        return _readable(self._r, timeout)

    def close(self):
        for fd in (self._r, self._w):
            if fd >= 0:
                os.close(fd)
        self._r = self._w = -1

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def _mp_reduce(self, give):
        return {"__mp__": "conn", "r": _dup(self._r, give), "w": _dup(self._w, give)}


def Pipe(duplex=True):
    """(conn1, conn2). duplex: both ways; else conn1 receives, conn2 sends."""
    r1, w1 = os.pipe()
    if not duplex:
        return Connection(r=r1), Connection(w=w1)
    r2, w2 = os.pipe()
    return Connection(r1, w2), Connection(r2, w1)


# ---- Semaphore, Lock -----------------------------------------------------------


class Semaphore:
    """A pipe holding one byte per free slot: acquire() takes a byte,
    release() puts one back."""

    def __init__(self, value=1, _fds=None):
        if _fds:
            self._r, self._w = _fds
        else:
            self._r, self._w = os.pipe()
            if value:
                os.write(self._w, b"x" * value)

    def acquire(self, block=True, timeout=None):
        if block and (timeout is None or timeout < 0):
            if not os.read(self._r, 1):
                raise EOFError
            return True
        deadline = _deadline(timeout if block else 0)
        while True:
            if _readable(self._r, _left(deadline)):
                os.set_blocking(self._r, False)
                try:
                    if os.read(self._r, 1):
                        return True
                except OSError:
                    pass  # another process took it first
                finally:
                    os.set_blocking(self._r, True)
            if _left(deadline) == 0:
                return False

    def release(self):
        os.write(self._w, b"x")

    def close(self):
        """Give its pipe back (the board has 8 in all)."""
        for fd in (self._r, self._w):
            if fd >= 0:
                os.close(fd)
        self._r = self._w = -1

    def __enter__(self):
        self.acquire()
        return self

    def __exit__(self, *exc):
        self.release()

    def _mp_reduce(self, give):
        return {"__mp__": "sem", "r": _dup(self._r, give), "w": _dup(self._w, give)}


class Lock(Semaphore):
    def __init__(self, _fds=None):
        Semaphore.__init__(self, 1, _fds)


BoundedSemaphore = Semaphore


# ---- Queue -----------------------------------------------------------------------


class Queue:
    """A pipe of messages; get() takes turns (a Lock), put() needn't: one
    message is one write()."""

    def __init__(self, maxsize=0, _state=None):
        if _state:
            self._r, self._w, self._rlock = _state
        else:
            self._r, self._w = os.pipe()
            try:
                self._rlock = Lock()
            except BaseException:
                os.close(self._r)
                os.close(self._w)
                raise
        self._conn = Connection(self._r, self._w)

    def put(self, obj, block=True, timeout=None):
        self._conn.send(obj)

    def put_nowait(self, obj):
        self.put(obj, False)

    def get(self, block=True, timeout=None):
        deadline = _deadline(timeout if block else 0)
        if not self._rlock.acquire(True, _left(deadline) if deadline is not None else None):
            raise Empty
        try:
            if deadline is not None and not self._conn.poll(_left(deadline)):
                raise Empty
            return self._conn.recv()
        finally:
            self._rlock.release()

    def get_nowait(self):
        return self.get(False)

    def empty(self):
        return not self._conn.poll(0)

    def close(self):
        """Give its pipes back: the queue's and its lock's."""
        self._conn.close()
        if self._rlock:
            self._rlock.close()

    def join_thread(self):
        pass

    def cancel_join_thread(self):
        pass

    def _mp_reduce(self, give):
        return {"__mp__": "queue", "r": _dup(self._r, give), "w": _dup(self._w, give),
                "lock": self._rlock._mp_reduce(give)}

    def _end(self, read):
        """What a child that only reads (get) or only writes (put) needs:
        the pipe ends are few on the board (48 in all, every process's
        together), so a Pool worker takes 4 instead of 8."""
        return _QueueEnd(self, read)


class _QueueEnd:
    def __init__(self, q, read):
        self._q, self._read = q, read

    def _mp_reduce(self, give):
        q = self._q
        if self._read:  # get(): the read end and the turn-taking lock
            return {"__mp__": "queue", "r": _dup(q._r, give), "w": -1, "lock": q._rlock._mp_reduce(give)}
        return {"__mp__": "queue", "r": -1, "w": _dup(q._w, give), "lock": None}


SimpleQueue = Queue


# ---- naming the function a child runs ---------------------------------------------

_MAIN_NAMES = ("__main__", "__mp_main__")
_main_path = None  # the parent's script: the child runs it as __mp_main__
_main_ns = None


def _script():
    if sys.argv and sys.argv[0].endswith(".py"):
        p = sys.argv[0]
        if not p.startswith("/"):  # the working directory is the script's
            p = os.getcwd() + "/" + p.split("/")[-1]
        return p
    return None


_main_path = _script()


def _ref(f):
    """[module, name] of a module-level function."""
    try:
        name = f.__name__
        g = f.__globals__
    except AttributeError:
        raise TypeError("not a Python function: %r" % (f,))
    if g.get(name) is not f:
        raise ValueError("%s: only module-level functions can run in a process" % name)
    mod = g.get("__name__", "__main__")
    if mod in _MAIN_NAMES and not _main_path:
        raise ValueError("%s: defined in the REPL; put it in a script or a module" % name)
    return [mod, name]


def _main_globals():
    global _main_ns
    if _main_ns is None:
        g = {"__name__": "__mp_main__", "__file__": _main_path}
        with open(_main_path) as f:
            src = f.read()
        exec(src, g)
        _main_ns = g
    return _main_ns


def _resolve(ref):
    mod, name = ref
    if mod in _MAIN_NAMES:
        return _main_globals()[name]
    m = __import__(mod)
    for part in mod.split(".")[1:]:
        m = getattr(m, part)
    return getattr(m, name)


# ---- Process -------------------------------------------------------------------------

_children = []
_count = 0


class _Info:
    def __init__(self, name, pid):
        self.name = name
        self.pid = pid
        self.ident = pid
        self.daemon = False

    def __repr__(self):
        return "<%s(%s)>" % (self.name, self.pid)


_current = _Info("MainProcess", os.getpid())


def current_process():
    return _current


def parent_process():
    ppid = os.getppid()
    return _Info("Parent", ppid) if _current.name != "MainProcess" else None


class Process:
    def __init__(self, group=None, target=None, name=None, args=(), kwargs=None, *, daemon=None, heap=None):
        global _count
        _count += 1
        self._target = target
        self._args = tuple(args)
        self._kwargs = dict(kwargs or {})
        self.name = name or "Process-%d" % _count
        self.daemon = True
        self._heap = heap or _heap_kb
        self._pid = None
        self._exitcode = None

    def run(self):
        if self._target:
            self._target(*self._args, **self._kwargs)

    def start(self):
        if self._pid is not None:
            raise AssertionError("cannot start a process twice")
        if self._target is None:
            raise ValueError("Process needs a target (a subclass's run() can't be sent)")
        give = []
        try:
            job = {
                "main": _main_path,
                "cwd": os.getcwd(),
                "target": _ref(self._target),
                "args": _enc(list(self._args), give),
                "kwargs": _enc(self._kwargs, give),
                "name": self.name,
            }
            argv = ["upython", "--mp", str(self._heap), json.dumps(job)]
            self._pid = os.spawn(EXECUTABLE, argv, fds=give, bg=True)
        except BaseException:
            for fd in give:  # still ours: the spawn didn't take them
                os.close(fd)
            raise
        _children.append(self)

    def _reaped(self, status):
        self._exitcode = -9 if status == 137 else status
        if self in _children:
            _children.remove(self)

    def join(self, timeout=None):
        if self._pid is None:
            raise AssertionError("can only join a started process")
        if self._exitcode is not None:
            return
        if timeout is None:
            self._reaped(os.waitpid(self._pid)[1])
            return
        deadline = _deadline(timeout)
        while not self._poll():
            if _left(deadline) == 0:
                return
            time.sleep_ms(10)

    def _poll(self):
        if self._exitcode is None and self._pid is not None:
            pid, status = os.waitpid(self._pid, os.WNOHANG)
            if pid:
                self._reaped(status)
        return self._exitcode is not None

    def is_alive(self):
        return self._pid is not None and not self._poll()

    def terminate(self):
        if self._pid is not None and self._exitcode is None:
            try:
                os.kill(self._pid)
            except OSError:
                pass

    kill = terminate

    def close(self):
        pass

    @property
    def pid(self):
        return self._pid

    ident = pid

    @property
    def exitcode(self):
        self._poll()
        return self._exitcode

    def __repr__(self):
        state = "initial" if self._pid is None else "started" if self._exitcode is None else "stopped"
        return "<Process name=%r pid=%s %s>" % (self.name, self._pid, state)


def active_children():
    for p in list(_children):
        p._poll()
    return list(_children)


# ---- the child's side ------------------------------------------------------------------


def _child_main():
    """Run the job in sys.argv[-1] (main.c calls it in a --mp child): the
    exit code."""
    global _main_path, _current
    job = json.loads(sys.argv[-1])
    os.chdir(job["cwd"])
    _main_path = job["main"]
    _current = _Info(job["name"], os.getpid())
    try:
        target = _resolve(job["target"])
        target(*_dec(job["args"]), **_dec(job["kwargs"]))
    except SystemExit as e:
        code = e.args[0] if e.args else 0
        if code is None:
            return 0
        if isinstance(code, int):
            return code
        print(code)
        return 1
    except BaseException:
        print("Process %s:" % _current.name)
        raise
    return 0


# ---- Pool ----------------------------------------------------------------------------------


def _worker(tasks, results, init):
    if init:
        _resolve(init[0])(*init[1])
    funcs = {}
    while True:
        task = tasks.get()
        if task is None:
            return
        i, ref, args = task
        key = ref[0] + "." + ref[1]
        if key not in funcs:
            funcs[key] = _resolve(ref)
        try:
            results.put([i, True, funcs[key](*args)])
        except Exception as e:
            results.put([i, False, [type(e).__name__, str(e)]])


def _raise(err):
    name, msg = err
    try:
        import builtins
        cls = getattr(builtins, name)
        if not (isinstance(cls, type) and issubclass(cls, Exception)):
            cls = None
    except (ImportError, AttributeError):
        cls = None
    raise (cls or ProcessError)(msg if cls else "%s: %s" % (name, msg))


class Pool:
    """Worker processes taking calls from a task queue. map(), starmap(),
    imap(), apply(). At most 3 workers (with the parent, 4 processes)."""

    def __init__(self, processes=None, initializer=None, initargs=()):
        n = processes or cpu_count()
        init = [_ref(initializer), list(initargs)] if initializer else None
        self._tasks = Queue()
        try:
            self._results = Queue()
        except BaseException:
            self._tasks.close()
            raise
        self._workers = []
        self._closed = False
        try:
            for _ in range(n):
                p = Process(target=_worker, args=(self._tasks._end(True), self._results._end(False), init))
                p.start()
                self._workers.append(p)
        except BaseException:
            self.terminate()
            raise
        self._ahead = 2 * n  # calls sent but not answered yet, at most

    def _run(self, func, arglists):
        """Yield (index, result) as they come; the calls go out at most
        _ahead at a time, so neither pipe fills up for good."""
        if self._closed:
            raise ValueError("Pool not running")
        ref = _ref(func)
        sent = done = 0
        it = iter(arglists)
        more = True
        while more or done < sent:
            while more and sent - done < self._ahead:
                try:
                    args = next(it)
                except StopIteration:
                    more = False
                    break
                self._tasks.put([sent, ref, list(args)])
                sent += 1
            if done < sent:
                i, ok, value = self._results.get()
                done += 1
                if not ok:
                    _raise(value)
                yield i, value

    def starmap(self, func, iterable, chunksize=None):
        out = {}
        for i, v in self._run(func, iterable):
            out[i] = v
        return [out[i] for i in range(len(out))]

    def map(self, func, iterable, chunksize=None):
        return self.starmap(func, ((x,) for x in iterable))

    def imap(self, func, iterable, chunksize=None):
        """Results in order, as they are ready."""
        pending = {}
        want = 0
        for i, v in self._run(func, ((x,) for x in iterable)):
            pending[i] = v
            while want in pending:
                yield pending.pop(want)
                want += 1

    def imap_unordered(self, func, iterable, chunksize=None):
        for _, v in self._run(func, ((x,) for x in iterable)):
            yield v

    def apply(self, func, args=(), kwds=None):
        if kwds:
            raise TypeError("Pool.apply: no keyword arguments here")
        return self.starmap(func, [args])[0]

    def close(self):
        if not self._closed:
            self._closed = True
            for _ in self._workers:
                self._tasks.put(None)

    def terminate(self):
        self._closed = True
        for p in self._workers:
            p.terminate()
        self.join()

    def join(self):
        for p in self._workers:
            p.join()
        if self._closed:  # the workers are gone: give the 4 pipes back
            self._tasks.close()
            self._results.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.terminate()
