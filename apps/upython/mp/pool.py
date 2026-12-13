# multiprocessing.Pool: the same work in this process and in a pool of
# two workers. The board runs every process on CPU1, so a pool gives
# concurrency, not speed: expect the pool to be slower (its workers
# start an interpreter each and share CPU1 with this one).
import time
from multiprocessing import Pool


def work(n):
    s = 0
    for i in range(n):
        s += i * i % 7
    return s


def ms(t):
    return time.ticks_diff(time.ticks_ms(), t)


if __name__ == "__main__":
    jobs = [20000] * 6

    t = time.ticks_ms()
    serial = [work(n) for n in jobs]
    print("here:   %5d ms" % ms(t))

    t = time.ticks_ms()
    pool = Pool(2)
    print("start:  %5d ms" % ms(t))
    t = time.ticks_ms()
    par = pool.map(work, jobs)
    print("pool:   %5d ms" % ms(t))
    pool.close()
    pool.join()

    print("same results:", par == serial)
    try:
        with Pool(2) as p2:
            p2.map(work, ["x"])
        print("FAIL no error")
    except TypeError as e:
        print("worker error came back:")
        print(" ", e)
