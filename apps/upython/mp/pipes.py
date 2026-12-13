# Pipes and processes at the os level (no multiprocessing):
# os.pipe, os.dup, os.spawn(fds=, bg=), os.waitpid, select, EPIPE.
import os
import select

ok_count = 0
fail_count = 0


def check(name, ok):
    global ok_count, fail_count
    if ok:
        ok_count += 1
    else:
        fail_count += 1
    print(("ok   " if ok else "FAIL ") + name)


print("pid", os.getpid(), "ppid", os.getppid())

# one process, both ends
r, w = os.pipe()
os.write(w, b"hello")
check("loopback", os.read(r, 100) == b"hello")
check("select: empty", select.select([r], [], [], 0)[0] == [])
check("select: writable", select.select([], [w], [], 0)[1] == [w])
os.write(w, b"x")
check("select: ready", select.select([r], [], [], 0)[0] == [r])
os.read(r, 1)

# non-blocking read of an empty pipe
os.set_blocking(r, False)
try:
    os.read(r, 1)
    check("EAGAIN", False)
except OSError as e:
    check("EAGAIN", e.args[0] == 11)
os.set_blocking(r, True)

# a child writes three lines into our pipe; we keep only the read end,
# so its end is the last write end: b'' once it has ended
cw = os.dup(w)
child = os.getcwd() + "/child.py"
pid = os.spawn("/bin/upython.elf", ["upython", child, str(cw)], fds=[cw], bg=True)
os.close(w)
got = b""
while True:
    chunk = os.read(r, 64)
    if not chunk:
        break
    got += chunk
os.close(r)
check("child wrote %d B" % len(got), got == b"line 0\nline 1\nline 2\n")
check("waitpid", os.waitpid(pid) == (pid, 0))

# no reader left: EPIPE
r, w = os.pipe()
os.close(r)
try:
    os.write(w, b"x")
    check("EPIPE", False)
except OSError as e:
    check("EPIPE", e.args[0] == 32)
os.close(w)

print("%d ok, %d failed" % (ok_count, fail_count))
