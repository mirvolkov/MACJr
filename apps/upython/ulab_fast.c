/*
 * Fast paths for ulab (numpy) with esp-dsp, Espressif's DSP library, which
 * the firmware carries and exports (components/exec/exports.c). ulab.patch
 * puts hooks into ulab that call these; each takes what it can (float32
 * arrays laid out densely, row after row) and returns false otherwise, and
 * ulab goes on with its own loop: views with steps, transposes, integer
 * arrays.
 *
 * esp-dsp's ESP32-S3 functions (_aes3) check the sizes and the alignment
 * themselves: multiples of 4 and 16-byte aligned data go through the S3's
 * 128-bit loads (EE.LDF.128, straight into FPU registers); anything else
 * through their ESP32 version, plain FPU code for any size. ulab's arrays
 * are 16-byte aligned (MicroPython's heap blocks); a slice that starts
 * further in may not be. Both are float32 only: Python's float here.
 */
#include <limits.h>

#include "py/obj.h"
#include "py/runtime.h"
#include "ulab.h"
#include "ndarray.h"

#if MICROPY_FLOAT_IMPL != MICROPY_FLOAT_IMPL_FLOAT
#error "ulab_fast.c: esp-dsp works on float32, and mp_float_t isn't"
#endif

/* esp-dsp (dspm_mult.h, dsps_dotprod.h); 0 is ESP_OK */
int dspm_mult_f32_aes3(const float *A, const float *B, float *C, int m, int n, int k);
int dsps_dotprod_f32_aes3(const float *src1, const float *src2, float *dest, int len);

/* A float array of 1 or 2 dimensions whose elements follow each other in
 * memory, rows one after the other: a plain C array. */
static bool dense_float(const ndarray_obj_t *a) {
    if (a->dtype != NDARRAY_FLOAT || a->ndim < 1 || a->ndim > 2) {
        return false;
    }
    if (a->strides[ULAB_MAX_DIMS - 1] != (int32_t)sizeof(float)) {
        return false;
    }
    return a->ndim == 1 || a->strides[ULAB_MAX_DIMS - 2] == (int32_t)(sizeof(float) * a->shape[ULAB_MAX_DIMS - 1]);
}

/* np.dot: out[m][k] = a[m][n] * b[n][k]. A 1-D a is one row (m = 1), a
 * 1-D b one column (k = 1); both 1-D is the dot product of two vectors.
 * ulab has checked the shapes and made `out`. */
bool ulab_dot_fast(struct _ndarray_obj_t *a, struct _ndarray_obj_t *b, float *out, size_t m, size_t n, size_t k) {
    if (!dense_float(a) || !dense_float(b) || m == 0 || n == 0 || k == 0) {
        return false;
    }
    if (m > INT_MAX / n || n > INT_MAX / k || m > INT_MAX / k) {
        return false;
    }
    const float *A = (const float *)a->array;
    const float *B = (const float *)b->array;
    if (m == 1 && k == 1) {
        dsps_dotprod_f32_aes3(A, B, out, (int)n);
    } else {
        dspm_mult_f32_aes3(A, B, out, (int)m, (int)n, (int)k);
    }
    return true;
}
