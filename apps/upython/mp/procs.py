# multiprocessing: Process, Pipe, Queue, Lock, exit codes, terminate.
import time
from multiprocessing import Empty, Lock, Pipe, Process, Queue, current_process

ok_count = 0
fail_count = 0


def check(name, ok):
    global ok_count, fail_count
    if ok:
        ok_count += 1
    else:
        fail_count += 1
    print(("ok   " if ok else "FAIL ") + name)


def done(p, limit=20):
    """join() with a limit: a child still running then is reported and
    killed, so one stuck test can't stop the rest."""
    p.join(limit)
    if p.is_alive():
        print("  %s stuck: killing it" % p.name)
        p.terminate()
        p.join()


def get(q, limit=20):
    try:
        return q.get(timeout=limit)
    except Empty:
        print("  nothing came in %d s" % limit)
        return None


def square(q, n):
    q.put((n, n * n, current_process().name))


def echo(conn):
    while True:
        m = conn.recv()
        if m is None:
            break
        conn.send(m * 2)
    conn.close()


def spin():
    while True:
        pass


def count(lock, q, n):
    for i in range(n):
        with lock:
            q.put(i)


def fail():
    raise ValueError("boom (expected)")


def leave(code):
    raise SystemExit(code)


if __name__ == "__main__":
    t0 = time.ticks_ms()

    q = Queue()
    p = Process(target=square, args=(q, 7))
    p.start()
    n, sq, name = get(q) or (0, 0, "")
    done(p)
    check("queue: 7*7=%d" % sq, sq == 49 and p.exitcode == 0)
    check("name " + name, name == p.name)

    a, b = Pipe()
    p = Process(target=echo, args=(b,))
    p.start()
    a.send(21)
    x = a.recv() if a.poll(20) else None
    a.send([1, (2, 3)])
    y = a.recv() if a.poll(20) else None
    a.send(None)
    done(p)
    check("pipe: %s" % x, x == 42 and y == [1, (2, 3), 1, (2, 3)])

    p = Process(target=spin)
    p.start()
    time.sleep_ms(300)
    check("is_alive", p.is_alive())
    p.terminate()
    done(p)
    check("terminate: %s" % p.exitcode, p.exitcode == -9)

    p = Process(target=fail)
    p.start()
    done(p)
    check("exception: exit 1", p.exitcode == 1)

    p = Process(target=leave, args=(3,))
    p.start()
    done(p)
    check("sys.exit(3)", p.exitcode == 3)

    lock = Lock()
    q = Queue()
    ps = [Process(target=count, args=(lock, q, 20)) for _ in range(2)]
    for p in ps:
        p.start()
    got = [get(q) for _ in range(40)]
    for p in ps:
        done(p)
    check("2 writers, 40 items", sorted(got) == sorted(list(range(20)) * 2))

    try:
        q.get(timeout=0.2)
        check("get timeout", False)
    except Empty:
        check("get timeout", True)

    print("%d ok, %d failed, %d ms" % (ok_count, fail_count, time.ticks_diff(time.ticks_ms(), t0)))
