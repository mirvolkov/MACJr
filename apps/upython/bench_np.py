# numpy (ulab) speed: each operation is repeated until it has run for at
# least 200 ms, and the time of one call is printed. For comparing builds
# (float32 vs float64, plain C vs esp-dsp): same sizes, same order. Runs
# on a PC with real numpy too. Fits the 40x15 screen; waits for a key.
import gc
import numpy as np
try:
    from time import ticks_ms, ticks_diff
except ImportError:
    from time import perf_counter
    def ticks_ms():
        return int(perf_counter() * 1000)
    def ticks_diff(a, b):
        return a - b

DOUBLE = 1.0 + 2.0 ** -30 != 1.0
MIN_MS = 200

a = np.linspace(0, 1, 10000)
b = np.linspace(1, 2, 10000)
c = np.linspace(2, 3, 10000)
r = np.linspace(1, 0, 10000)  # descending: sort has work to do
M32 = np.linspace(0, 1, 32 * 32).reshape((32, 32))
M64 = np.linspace(0, 1, 64 * 64).reshape((64, 64))
I16 = np.eye(16) * 2 + np.ones((16, 16)) * 0.01
s1k = np.linspace(0, 1, 1024)
k32 = np.linspace(0, 1, 32)

TESTS = (
    ('a*b+c 10k', lambda: a * b + c),
    ('sin 10k', lambda: np.sin(a)),
    ('sum 10k', lambda: np.sum(a)),
    ('std 10k', lambda: np.std(a)),
    ('sort 10k', lambda: np.sort(r)),
    ('dot 10k', lambda: np.dot(a, b)),
    ('dot 32x32', lambda: np.dot(M32, M32)),
    ('dot 64x64', lambda: np.dot(M64, M64)),
    ('inv 16x16', lambda: np.linalg.inv(I16)),
    ('fft 1024', lambda: np.fft.fft(s1k)),
    ('convolve 1k*32', lambda: np.convolve(s1k, k32)),
)

def per_call(f):
    """ms for one call of f, as a float"""
    n = 1
    while True:
        gc.collect()
        t = ticks_ms()
        for _ in range(n):
            f()
        d = ticks_diff(ticks_ms(), t)
        if d >= MIN_MS:
            return d / n
        n *= 2 if d < MIN_MS // 4 else 1 + MIN_MS // max(d, 1)

print('numpy bench, float%d    ms/call' % (64 if DOUBLE else 32))
total = 0.0
for name, f in TESTS:
    ms = per_call(f)
    total += ms
    print('%-16s %14.3f' % (name, ms))
print('%-16s %14.3f' % ('sum', total))
input('Enter')
