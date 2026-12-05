# numpy (ulab) check: arrays, broadcasting, reductions, slicing, linalg,
# fft, polynomials, scipy, plus a few timings. Runs the same on a PC with
# real numpy (scipy part skipped if it is missing), which is how the
# expected values were checked. Fits the 40x15 screen; waits for a key.
import math
import numpy as np
try:
    from time import ticks_ms, ticks_diff
except ImportError:
    from time import perf_counter
    def ticks_ms():
        return int(perf_counter() * 1000)
    def ticks_diff(a, b):
        return a - b

ok = 0
bad = []

# Python's float here is float32 (about 7 digits), a PC's is float64: the
# tolerances follow it
DOUBLE = 1.0 + 2.0 ** -30 != 1.0
EPS = 1e-9 if DOUBLE else 1e-5
EPS_FIT = 1e-6 if DOUBLE else 1e-3  # polyfit, bisect: more steps, more error

def check(name, cond, got=''):
    global ok
    if cond:
        ok += 1
    else:
        bad.append(name)
        print('BAD %s %s' % (name, got))

def close(a, b, eps=None):
    eps = EPS if eps is None else eps
    return abs(a - b) <= eps * (1 + abs(b))

def allclose(a, b, eps=None):
    a = a.flatten()
    b = np.array(b).flatten()
    return len(a) == len(b) and all(close(float(x), float(y), eps) for x, y in zip(a, b))

# creation, shape, dtype
a = np.arange(6)
check('arange', a.tolist() == [0, 1, 2, 3, 4, 5], a)
m = a.reshape((2, 3))
check('shape', m.shape == (2, 3), m.shape)
check('zeros', np.zeros((2, 2)).tolist() == [[0, 0], [0, 0]])
check('eye', np.eye(3)[1].tolist() == [0, 1, 0])
l = np.linspace(0, 1, 5)
check('linspace', allclose(l, [0, .25, .5, .75, 1]), l)
u8 = np.array([250, 10], dtype=np.uint8)
check('uint8', (u8 + np.array([10, 10], dtype=np.uint8)).tolist() == [4, 20])

# arithmetic and broadcasting
f = np.array([[1.0, 2.0, 3.0], [4.0, 5.0, 6.0]])
check('bcast', (f * np.array([1, 10, 100])).tolist() == [[1, 20, 300], [4, 50, 600]])
check('scalar', (f / 2 + 1)[1].tolist() == [3.0, 3.5, 4.0])
check('ufunc', allclose(np.sin(np.array([0, math.pi / 2])), [0, 1]))
check('sqrt', allclose(np.sqrt(f), [math.sqrt(x) for x in range(1, 7)]))

# reductions
check('sum', np.sum(f) == 21)
check('sumax', np.sum(f, axis=0).tolist() == [5, 7, 9])
check('mean', close(np.mean(f), 3.5))
check('std', close(np.std(f), math.sqrt(35 / 12)), np.std(f))
check('minmax', np.min(f) == 1 and np.max(f) == 6)
check('argmax', np.argmax(np.array([3, 9, 2])) == 1)

# slicing, views, boolean masks
check('slice', f[:, 1].tolist() == [2, 5])
check('step', a[::2].tolist() == [0, 2, 4])
v = a[1:4]
v[0] = 99
check('view', a[1] == 99)
check('mask', a[a > 3].tolist() == [99, 4, 5], a[a > 3])
check('T', f.transpose().shape == (3, 2))

# sorting
s = np.array([3.0, 1.0, 2.0])
check('sort', np.sort(s).tolist() == [1, 2, 3])
check('argsort', np.argsort(s, axis=0).tolist() == [1, 2, 0])

# linear algebra
A = np.array([[4.0, 1.0], [2.0, 3.0]])
check('dot', np.dot(A, np.array([1.0, 1.0])).tolist() == [5, 5])
check('det', close(np.linalg.det(A), 10))
check('inv', allclose(np.dot(A, np.linalg.inv(A)), [[1, 0], [0, 1]]))
S = np.array([[2.0, 1.0], [1.0, 2.0]])
w, _ = np.linalg.eig(S)
check('eig', allclose(np.sort(w), [1, 3]), w)

# np.dot against plain Python, through every path: esp-dsp's S3 one (sizes
# multiple of 4), its FPU one (any size), the vector dot product, and
# ulab's own loop for what isn't dense (a column slice, a transpose)
def pydot(a, b):
    a = a.tolist()
    b = b.tolist()
    a2 = isinstance(a[0], list)
    b2 = isinstance(b[0], list)
    A = a if a2 else [a]
    B = b if b2 else [[x] for x in b]
    C = [[sum(A[i][s] * B[s][j] for s in range(len(B))) for j in range(len(B[0]))] for i in range(len(A))]
    if a2 and b2:
        return C
    if a2 or b2:
        return [x for row in C for x in row]
    return C[0][0]

def mat(r, c, k=1.0):
    return np.array([[k * (i * c + j + 1) / (r * c) - 0.3 for j in range(c)] for i in range(r)])

def dotcheck(name, a, b):
    got = np.dot(a, b)
    ref = pydot(a, b)
    if isinstance(ref, list):
        check(name, allclose(got, ref), got)
    else:
        check(name, close(float(got), ref), got)

M8 = mat(8, 8)
dotcheck('dot 4x8 8x4', mat(4, 8), mat(8, 4, 2.0))
dotcheck('dot 3x5 5x7', mat(3, 5), mat(5, 7, -1.5))
dotcheck('dot 2-D 1-D', mat(6, 4), np.linspace(1, 2, 4))
dotcheck('dot 1-D 2-D', np.linspace(1, 2, 5), mat(5, 3))
dotcheck('dot vec 16', np.linspace(-1, 1, 16), np.linspace(2, 3, 16))
dotcheck('dot vec 10', np.linspace(-1, 1, 10), np.linspace(2, 3, 10))
dotcheck('dot rows', M8[1:5, :], M8)    # dense, starts one row in
dotcheck('dot cols', M8[:, 1:5], mat(4, 2))  # not dense: ulab's loop
dotcheck('dot T', M8.transpose(), M8)
dotcheck('dot vec step', M8[0, ::2], np.linspace(0, 1, 4))

# fft: one cosine period over 8 samples has bins 1 and 7 at 4
x = np.array([math.cos(2 * math.pi * k / 8) for k in range(8)])
F = abs(np.fft.fft(x))
check('fft', allclose(F, [0, 4, 0, 0, 0, 0, 0, 4]), F)

# polynomials: fit y = 2x^2 - 3x + 1 exactly
px = np.array([0.0, 1.0, 2.0, 3.0])
p = np.polyfit(px, 2 * px * px - 3 * px + 1, 2)
check('polyfit', allclose(p, [2, -3, 1], EPS_FIT), p)
check('polyval', close(float(np.polyval(p, 4.0)), 21, EPS_FIT))
check('interp', close(float(np.interp(np.array([1.5]), px, px * 2)[0]), 3))

# math module special functions (enabled with ulab)
check('erf', close(math.erf(1), 0.8427007929497149))
check('gamma', close(math.gamma(5), 24))

# scipy (on a PC only if installed)
try:
    import scipy  # its special and optimize are attributes (ulab, scipy 1.9+)
    check('sp.erf', close(float(scipy.special.erf(np.array([1.0]))[0]), 0.8427007929497149))
    r = scipy.optimize.bisect(lambda t: t * t - 2, 0, 2)
    check('bisect', close(r, math.sqrt(2), EPS_FIT), r)
except ImportError:
    print('no scipy: skipped')

print('numpy: %d ok, %d bad (float%d)' % (ok, len(bad), 64 if DOUBLE else 32))

# timings: element-wise on 10000 floats, 32x32 matrix product, 256-pt fft
big = np.linspace(0, 1, 10000)
t = ticks_ms()
y = np.sin(big) * 2.0 + big
ms_ew = ticks_diff(ticks_ms(), t)
M = np.ones((32, 32))
t = ticks_ms()
P = np.dot(M, M)
ms_mm = ticks_diff(ticks_ms(), t)
check('matmul', P[0, 0] == 32)
sig = np.linspace(0, 1, 256)
t = ticks_ms()
np.fft.fft(sig)
ms_fft = ticks_diff(ticks_ms(), t)
print('sin*2+x 10k: %d ms' % ms_ew)
print('dot 32x32:   %d ms' % ms_mm)
print('fft 256:     %d ms' % ms_fft)
input('Enter')
