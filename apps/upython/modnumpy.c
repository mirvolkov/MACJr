/*
 * numpy and scipy as top-level modules, as on a PC: `import numpy as np`.
 * They are ulab's (vendor/ulab), which registers them as ulab.numpy and
 * ulab.scipy; these are the same module objects under the plain names.
 */
#include "py/obj.h"

extern const mp_obj_module_t ulab_numpy_module;
extern const mp_obj_module_t ulab_scipy_module;

MP_REGISTER_MODULE(MP_QSTR_numpy, ulab_numpy_module);
MP_REGISTER_MODULE(MP_QSTR_scipy, ulab_scipy_module);
