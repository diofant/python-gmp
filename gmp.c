#include "utils.h"
#include "extra.h"

#ifdef Py_GIL_DISABLED
#  include <stdatomic.h>
#endif

typedef struct {
    PyObject_HEAD
    Py_hash_t hash;
    int64_t value;
} MPZ_Object;

extern PyTypeObject MPZ_Type;

#define MPZ_CheckExact(u) Py_IS_TYPE((u), &MPZ_Type)
#define MPZ_Check(u) PyObject_TypeCheck((u), &MPZ_Type)

#define MPZ_BITS (CHAR_BIT * (Py_ssize_t)sizeof(int64_t))
#define MPZ_SMALL_BITCOUNT_MAX (MPZ_BITS - 2)
#define MPZ_SMALL_MIN (-((INT64_C(1) << MPZ_SMALL_BITCOUNT_MAX) - INT64_C(1)))
#define MPZ_SMALL_MAX ((INT64_C(1) << MPZ_SMALL_BITCOUNT_MAX) - INT64_C(1))

#define MPZ_IS_TAGGED(x) (((int64_t)(x) >> MPZ_SMALL_BITCOUNT_MAX) == INT64_C(1))
#define MPZ_TAG_POINTER(x) \
    ((int64_t)((intptr_t)(x) >> 2) | (INT64_C(1) << MPZ_SMALL_BITCOUNT_MAX))
#define MPZ_UNTAG_POINTER(x) ((zz_t *)((intptr_t)(x) << 2))

typedef enum {
    MPZ_FAST_NONE,
    MPZ_FAST_ADD,
    MPZ_FAST_SUB,
    MPZ_FAST_MUL,
    MPZ_FAST_FLOORDIV,
    MPZ_FAST_MOD,
    MPZ_FAST_AND,
    MPZ_FAST_OR,
    MPZ_FAST_XOR,
    MPZ_FAST_LSHIFT,
    MPZ_FAST_RSHIFT,
    MPZ_FAST_NEG,
    MPZ_FAST_ABS,
    MPZ_FAST_INVERT,
} mpz_fast_op;

static PyObject *MPZ_small_unary(PyObject *self, mpz_fast_op op);

static zz_t *
MPZ_promote(MPZ_Object *u)
{
    if (MPZ_IS_TAGGED(u->value)) {
        return MPZ_UNTAG_POINTER(u->value);
    }

    zz_t *z = malloc(sizeof(zz_t));

    /* LCOV_EXCL_START */
    if (!z || zz_init(z)) {
        free(z);
        PyErr_NoMemory();
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    /* LCOV_EXCL_START */
    if (zz_set(u->value, z)) {
        zz_clear(z);
        free(z);
        PyErr_NoMemory();
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    u->value = MPZ_TAG_POINTER(z);
    u->hash = -1;
    return z;
}

static void
MPZ_demote(MPZ_Object *u)
{
    if (!MPZ_IS_TAGGED(u->value)) {
        return;
    }

    zz_t *z = MPZ_UNTAG_POINTER(u->value);
    int64_t value = 0;

    if (zz_get(z, &value) == ZZ_OK
        && MPZ_SMALL_MIN <= value && value <= MPZ_SMALL_MAX)
    {
        u->value = value;
        zz_clear(z);
        free(z);
    }
}

#define MPZ_Z(u) MPZ_promote((u))

#ifdef ON_CPYTHON
#  define MAX_FREELIST_SIZE 100
#  define MAX_FREELIST_SIZEOF 256

typedef struct {
    MPZ_Object *freelist[MAX_FREELIST_SIZE + 1];
    size_t freelist_size;
    MPZ_Object *large_freelist[MAX_FREELIST_SIZE + 1];
    size_t large_freelist_size;
} gmp_global;

_Thread_local gmp_global global = {
    .freelist_size = 0,
    .large_freelist_size = 0,
};
#endif

uint8_t bits_per_digit;
Py_hash_t pyhash_modulus;

Py_LOCAL(MPZ_Object *)
MPZ_new(void)
{
    MPZ_Object *res;
#ifdef ON_CPYTHON
    bool reuse_large = false;
#endif

#ifdef ON_CPYTHON
    if (global.freelist_size) {
        res = global.freelist[--global.freelist_size];
        Py_INCREF((PyObject *)res);
    }
    else if (global.large_freelist_size) {
        res = global.large_freelist[--global.large_freelist_size];
        reuse_large = true;
        zz_t *z = MPZ_UNTAG_POINTER(res->value);
        zz_err ret = zz_set_i64(0, z);
        /* LCOV_EXCL_START */
        if (ret) {
            zz_clear(z);
            free(z);
            PyObject_Free(res);
            if (ret == ZZ_MEM) {
                PyErr_NoMemory();
            }
            else {
                PyErr_SetString(PyExc_SystemError,
                                "could not reset cached large integer");
            }
            return NULL;
        }
        /* LCOV_EXCL_STOP */
        Py_INCREF((PyObject *)res);
    }
    else {
#endif
        res = PyObject_New(MPZ_Object, &MPZ_Type);
        if (!res) {
            return NULL; /* LCOV_EXCL_LINE */
        }
#ifdef ON_CPYTHON
    }
#endif
#ifdef ON_CPYTHON
    if (!reuse_large) {
        res->value = 0;
    }
#else
    res->value = 0;
#endif
    res->hash = -1;
    return res;
}

static void
MPZ_set_small(MPZ_Object *u, int64_t value)
{
    if (MPZ_IS_TAGGED(u->value)) {
        zz_t *z = MPZ_UNTAG_POINTER(u->value);
        u->value = value;
        zz_clear(z);
        free(z);
    }
    else {
        u->value = value;
    }
    u->hash = -1;
}

static const char *MPZ_TAG = "mpz(";

Py_LOCAL(PyObject *)
MPZ_to_str(MPZ_Object *u, int base, bool tag)
{
    size_t len = 0;
    if ((base < 2 || base > 36)) {
        PyErr_SetString(PyExc_ValueError,
                        "mpz base must be >= 2 and <= 36");
        return NULL;
    }
    if (!MPZ_IS_TAGGED(u->value) && base == 10) {
        if (tag) {
            return PyUnicode_FromFormat("mpz(%lld)", (long long)u->value);
        }
        return PyUnicode_FromFormat("%lld", (long long)u->value);
    }
    bool negative = zz_isneg(MPZ_Z(u));

    if (zz_sizeinbase(MPZ_Z(u), base, &len)) {
        PyErr_SetString(PyExc_ValueError,
                        "mpz base must be >= 2 and <= 36");
        return NULL;
    }
    if (tag) {
        len += strlen(MPZ_TAG) + 1;
    }
    len += negative;
    len++; /* '\0' */

    char *buf = malloc(len), *p = buf;

    if (!buf) {
        return PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
    if (tag) {
        strcpy(p, MPZ_TAG);
        p += strlen(MPZ_TAG);
    }

    zz_err ret = zz_get_str(MPZ_Z(u), base, p);

    if (ret) {
        /* LCOV_EXCL_START */
        free(buf);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    p += strlen(p);
    if (tag) {
        *(p++) = ')';
        *p = '\0';
    }

    PyObject *res = PyUnicode_FromString(buf);

    free(buf);
    return res;
}

Py_LOCAL(MPZ_Object *)
MPZ_from_str(PyObject *obj, int base)
{
    const char *str = PyUnicode_AsUTF8AndSize(obj, NULL);

    if (!str) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    MPZ_Object *res = MPZ_new();

    if (!res) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    zz_err ret = zz_set_str(str, base, MPZ_Z(res));

    if (ret == ZZ_MEM) {
        /* LCOV_EXCL_START */
        Py_DECREF(res);
        return (MPZ_Object *)PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    else if (ret == ZZ_BUF) {
        /* LCOV_EXCL_START */
        Py_DECREF(res);
        PyErr_SetString(PyExc_OverflowError,
                        "too many digits in integer");
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    else if (ret == ZZ_VAL) {
        Py_DECREF(res);
        if (!base || (2 <= base && base <= 36)) {
            PyErr_Format(PyExc_ValueError,
                         "invalid literal for mpz() with base %d: %.200R",
                         base, obj);
        }
        else {
            PyErr_SetString(PyExc_ValueError,
                            "mpz base must be >= 2 and <= 36, or 0");
        }
        return NULL;
    }
    MPZ_demote(res);
    return res;
}

Py_LOCAL_INLINE(int64_t) PyLong_AsInt64AndOverflow(PyObject *obj, int *error);

Py_LOCAL(MPZ_Object *)
MPZ_from_int(PyObject *obj)
{
    int error;
    int64_t value = PyLong_AsInt64AndOverflow(obj, &error);

    if (!error) {
        if (value == -1 && PyErr_Occurred()) {
            return NULL;
        }

        MPZ_Object *res = MPZ_new();

        if (res) {
            if (MPZ_SMALL_MIN <= value && value <= MPZ_SMALL_MAX) {
                MPZ_set_small(res, value);
            }
            else if (zz_set(value, MPZ_Z(res))) {
                PyErr_NoMemory(); /* LCOV_EXCL_LINE */
            }
        }
        return res;
    }

#if PY_VERSION_HEX > 0x030E00B0
    Py_ssize_t expected = PyLong_AsNativeBytes(obj, NULL, 0,
                                               Py_ASNATIVEBYTES_LITTLE_ENDIAN);

    if (expected < 0) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    Py_ssize_t len = (8*expected + bits_per_digit - 1)/bits_per_digit;
    unsigned char *buf = malloc((size_t)len*8);

    if (!buf) {
        return (MPZ_Object *)PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }

    expected = PyLong_AsNativeBytes(obj, buf, len*8,
                                    Py_ASNATIVEBYTES_LITTLE_ENDIAN);
    if (expected < 0) {
free:
        /* LCOV_EXCL_START */
        free(buf);
        return NULL;
        /* LCOV_EXCL_STOP */
    }

    MPZ_Object *res = MPZ_new();

    if (!res) {
        goto free; /* LCOV_EXCL_LINE */
    }

    zz_err ret = zz_set_bytes(buf, (size_t)len*8, true, MPZ_Z(res));

    free(buf);
    if (ret) {
        /* LCOV_EXCL_START */
        if (ret == ZZ_MEM) {
            return (MPZ_Object *)PyErr_NoMemory();
        }
        PyErr_SetString(PyExc_OverflowError,
                        "too many digits in integer");
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    MPZ_demote(res);
    return res;
#else
    PyObject *str = PyNumber_ToBase(obj, 16);

    if (!str) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    MPZ_Object *res = MPZ_from_str(str, 16);

    Py_DECREF(str);
    return res;
#endif /* PY_VERSION_HEX > 0x030E00B0 */
}

Py_LOCAL(void) revstr(unsigned char *s, Py_ssize_t l, Py_ssize_t r);

Py_LOCAL(PyObject *)
MPZ_to_int(MPZ_Object *u)
{
    int64_t value;

    if (!MPZ_IS_TAGGED(u->value)) {
        return PyLong_FromInt64(u->value);
    }
    zz_t *z = MPZ_UNTAG_POINTER(u->value);
    if (zz_get(z, &value) == ZZ_OK) {
        return PyLong_FromInt64(value);
    }

#if PY_VERSION_HEX > 0x030E00B0
    size_t size = (size_t)z->size + 1;
    unsigned char *buf = malloc(8*size);

    if (!buf) {
        return PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
    zz_get_bytes(z, 8*size, true, &buf);

    PyObject *res = PyLong_FromNativeBytes(buf, (zz_bitlen(z) + 8)/8,
                                           Py_ASNATIVEBYTES_LITTLE_ENDIAN);

    free(buf);
    return res;
#else
    size_t len;

    (void)zz_sizeinbase(z, 32, &len);
    len += zz_isneg(z);

    char *buf = malloc(len + 1);

    if (zz_get_str(z, 32, buf)) {
        /* LCOV_EXCL_START */
        free(buf);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }

    PyObject *res = PyLong_FromString(buf, NULL, 32);

    free(buf);
    return res;
#endif /* PY_VERSION_HEX > 0x030E00B0 */
}

Py_LOCAL(void)
revstr(unsigned char *s, Py_ssize_t l, Py_ssize_t r)
{
    while (l < r) {
        unsigned char tmp = s[l];

        s[l] = s[r];
        s[r] = tmp;
        l++;
        r--;
    }
}

Py_LOCAL(PyObject *)
MPZ_to_bytes(MPZ_Object *u, Py_ssize_t len, int is_big, int is_signed)
{
    PyObject *bytes = PyBytes_FromStringAndSize(NULL, len);

    if (!bytes) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    unsigned char *buf = (unsigned char *)PyBytes_AsString(bytes);
    zz_err ret = zz_get_bytes(MPZ_Z(u), (size_t)len, is_signed, &buf);

    if (ret == ZZ_OK) {
        if (is_big && len) {
            revstr(buf, 0, len - 1);
        }
        return bytes;
    }
    if (ret == ZZ_BUF) {
        if (zz_isneg(MPZ_Z(u)) && !is_signed) {
            PyErr_SetString(PyExc_OverflowError,
                            "can't convert negative mpz to unsigned");
        }
        else {
#if (PY_VERSION_HEX < 0x030D08F0 || (PY_VERSION_HEX >= 0x030E0000 \
                                     && PY_VERSION_HEX < 0x030E00C3))
            if (!len && zz_cmp(MPZ_Z(u), -1) == ZZ_EQ) {
                return bytes;
            }
#endif
            PyErr_SetString(PyExc_OverflowError, "int too big to convert");
        }
        Py_DECREF(bytes);
        return NULL;
    }
    /* LCOV_EXCL_START */
    Py_DECREF(bytes);
    return PyErr_NoMemory();
    /* LCOV_EXCL_STOP */
}

Py_LOCAL(MPZ_Object *)
MPZ_from_bytes(PyObject *obj, int is_big, int is_signed)
{
    PyObject *bytes = PyObject_Bytes(obj);
    unsigned char *buf;
    Py_ssize_t len;

    if (bytes == NULL) {
        return NULL;
    }
    if (PyBytes_AsStringAndSize(bytes, (char **)&buf, &len) == -1) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    if (!len) {
        is_big = 0;
    }
    if (is_big) {
        unsigned char *tmp = malloc((size_t)len);

        if (!tmp) {
            /* LCOV_EXCL_START */
            Py_DECREF(bytes);
            return (MPZ_Object *)PyErr_NoMemory();
            /* LCOV_EXCL_STOP */
        }
        memcpy(tmp, buf, (size_t)len);
        revstr(tmp, 0, len - 1);
        buf = tmp;
    }

    MPZ_Object *res = MPZ_new();

    if (!res) {
        /* LCOV_EXCL_START */
        Py_DECREF(bytes);
        if (is_big) {
            free(buf);
        }
        return NULL;
        /* LCOV_EXCL_STOP */
    }

    zz_err ret = zz_set_bytes(buf, (size_t)len, is_signed, MPZ_Z(res));

    Py_DECREF(bytes);
    if (is_big) {
        free(buf);
    }
    if (ret) {
        /* LCOV_EXCL_START */
        Py_DECREF((PyObject *)res);
        if (ret == ZZ_MEM) {
            return (MPZ_Object *)PyErr_NoMemory();
        }
        PyErr_SetString(PyExc_OverflowError,
                        "too many digits in integer");
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    MPZ_demote(res);
    return res;
}

Py_LOCAL(PyObject *)
new_impl(PyObject *arg, PyObject *base_arg)
{
    int base = 10;

    if (Py_IsNone(base_arg)) {
        if (PyLong_Check(arg)) {
            return (PyObject *)MPZ_from_int(arg);
        }
        if (MPZ_CheckExact(arg)) {
            return Py_NewRef(arg);
        }
        if (PyNumber_Check(arg)) {
            PyObject *integer = PyNumber_Long(arg);
            PyObject *mpz = NULL;

            if (integer) {
                mpz = (PyObject *)MPZ_from_int(integer);
                Py_DECREF(integer);
            }
            return mpz;
        }
        goto str;
    }
    else {
        base = PyLong_AsInt(base_arg);
        if (base == -1 && PyErr_Occurred()) {
            return NULL;
        }
    }
str:
    if (PyUnicode_Check(arg)) {
        if (PyUnicode_IS_ASCII(arg)) {
            return (PyObject *)MPZ_from_str(arg, base);
        }

        PyObject *builtins = PyEval_GetFrameBuiltins();

        if (!builtins) {
            return NULL; /* LCOV_EXCL_LINE */
        }

        PyObject *int_func = PyDict_GetItemString(builtins, "int");

        Py_DECREF(builtins);
        if (!int_func) {
            return NULL; /* LCOV_EXCL_LINE */
        }


        PyObject *integer;

        if (Py_IsNone(base_arg)) {
            integer = PyObject_CallOneArg(int_func, arg);
        }
        else {
            integer = PyObject_CallFunction(int_func, "OO", arg, base_arg);
        }
        if (integer) {
            PyObject *res = (PyObject *)MPZ_from_int(integer);

            if (!res) {
                return NULL; /* LCOV_EXCL_LINE */
            }
            Py_DECREF(integer);
            return res;
        }
        return NULL; /* LCOV_EXCL_LINE */
    }
    else if (PyByteArray_Check(arg) || PyBytes_Check(arg)) {
        const char *string;

        if (PyByteArray_Check(arg)) {
            string = PyByteArray_AsString(arg);
        }
        else {
            string = PyBytes_AsString(arg);
        }

        PyObject *str = PyUnicode_FromString(string);

        if (!str) {
            return NULL; /* LCOV_EXCL_LINE */
        }

        PyObject *res = (PyObject *)MPZ_from_str(str, base);

        Py_DECREF(str);
        return res;
    }
    if (Py_IsNone(base_arg)) {
        PyErr_SetString(PyExc_TypeError,
                        "argument must be a number or a string");
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "can't convert non-string with explicit base");
    }
    return NULL;
}

Py_LOCAL(PyObject *)
new(PyTypeObject *type, PyObject *args, PyObject *keywds)
{
    static char *kwlist[] = {"", "base", NULL};
    Py_ssize_t argc = PyTuple_Size(args);
    PyObject *arg, *base = Py_None;

    if (type != &MPZ_Type) {
        MPZ_Object *tmp = (MPZ_Object *)new(&MPZ_Type, args, keywds);

        if (!tmp) {
            return NULL; /* LCOV_EXCL_LINE */
        }

        MPZ_Object *newobj = (MPZ_Object *)PyType_GenericNew(type, NULL, NULL);

        if (!newobj) {
            /* LCOV_EXCL_START */
            Py_DECREF(tmp);
            return NULL;
            /* LCOV_EXCL_STOP */
        }
        if (zz_pos(MPZ_Z(tmp), MPZ_Z(newobj))) {
            /* LCOV_EXCL_START */
            Py_DECREF(tmp);
            return PyErr_NoMemory();
            /* LCOV_EXCL_STOP */
        }
        MPZ_demote(newobj);
        Py_DECREF(tmp);
        return (PyObject *)newobj;
    }
    if (argc == 0) {
        return (PyObject *)MPZ_new();
    }
    if (argc == 1 && !keywds) {
        arg = PyTuple_GetItem(args, 0);
        return new_impl(arg, Py_None);
    }
    if (!PyArg_ParseTupleAndKeywords(args, keywds, "O|O",
                                     kwlist, &arg, &base))
    {
        return NULL;
    }
    return new_impl(arg, base);
}

Py_LOCAL(void)
dealloc(PyObject *self)
{
    MPZ_Object *u = (MPZ_Object *)self;
    MPZ_demote(u);

#ifdef ON_CPYTHON
    if (MPZ_CheckExact(self) && MPZ_IS_TAGGED(u->value)
        && global.large_freelist_size < MAX_FREELIST_SIZE)
    {
        zz_t *z = MPZ_UNTAG_POINTER(u->value);
        size_t max_alloc =
            (MAX_FREELIST_SIZEOF - sizeof(MPZ_Object) - sizeof(zz_t))
            / sizeof(zz_digit_t);
        if (z->alloc >= 0 && (size_t)z->alloc <= max_alloc) {
            global.large_freelist[global.large_freelist_size++] = u;
            return;
        }
    }
    if (global.freelist_size < MAX_FREELIST_SIZE
        && !MPZ_IS_TAGGED(u->value)
        && MPZ_CheckExact(self))
    {
        global.freelist[global.freelist_size++] = u;
    }
    else {
#endif
        freefunc tp_free;

        if (MPZ_CheckExact(self)) {
            tp_free = PyObject_Free;
        }
        else {
            tp_free = PyType_GetSlot(Py_TYPE(self), Py_tp_free);
        }
        if (MPZ_IS_TAGGED(u->value)) {
            zz_t *z = MPZ_UNTAG_POINTER(u->value);
            zz_clear(z);
            free(z);
        }
        tp_free(self);
#ifdef ON_CPYTHON
    }
#endif
}

Py_LOCAL(PyObject *)
vectorcall(PyObject *Py_UNUSED(type), PyObject *const *args, size_t nargsf,
           PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    static const char *const keywords[] = {"", "base"};
    const static gmp_pyargs fnargs = {
        .keywords = keywords,
        .maxpos = 2,
        .minargs = 0,
        .maxargs = 2,
        .fname = "mpz",
    };
    Py_ssize_t argidx[2] = {-1, -1};

    if (gmp_parse_pyargs(&fnargs, argidx, args, nargs, kwnames) == -1) {
        return NULL;
    }
    if (argidx[1] >= 0) {
        return new_impl(args[argidx[0]], args[argidx[1]]);
    }
    else if (argidx[0] >= 0) {
        return new_impl(args[argidx[0]], Py_None);
    }
    else {
        return (PyObject *)MPZ_new();
    }
}

Py_LOCAL(PyObject *)
repr(PyObject *self)
{
    return MPZ_to_str((MPZ_Object *)self, 10, true);
}

Py_LOCAL(PyObject *)
str(PyObject *self)
{
    return MPZ_to_str((MPZ_Object *)self, 10, false);
}

Py_LOCAL(PyObject *)
to_float(PyObject *self)
{
    double d;
    MPZ_Object *u = (MPZ_Object *)self;
    zz_err ret = zz_get(MPZ_Z(u), &d);

    if (ret == ZZ_BUF) {
        PyErr_SetString(PyExc_OverflowError,
                        "integer too large to convert to float");
        return NULL;
    }
    return PyFloat_FromDouble(d);
}

Py_LOCAL_INLINE(int64_t)
PyLong_AsInt64AndOverflow(PyObject *obj, int *error)
{
#if SIZEOF_LONG == 8
    long value = PyLong_AsLongAndOverflow(obj, error);
#else
    long long value = PyLong_AsLongLongAndOverflow(obj, error);
#endif
    Py_BUILD_ASSERT(sizeof(value) == sizeof(int64_t));
    if (!error && (INT64_MIN > value || value > INT64_MAX)) {
        *error = 1;
    }
    return (int64_t)value;
}

static bool MPZ_small_value(PyObject *obj, int64_t *value);

#define Number_Check(op) (PyFloat_Check((op)) || PyComplex_Check((op)))

#define CHECK_OP(u, a)                  \
    if (MPZ_Check(a)) {                 \
        u = (MPZ_Object *)Py_NewRef(a); \
    }                                   \
    else if (PyLong_Check(a)) {         \
        u = MPZ_from_int(a);            \
        if (!u) {                       \
            goto end;                   \
        }                               \
    }                                   \
    else if (Number_Check(a)) {         \
        goto numbers;                   \
    }                                   \
    else {                              \
        goto fallback;                  \
    }

#define CHECK_OPv2(u, a)                             \
    if (MPZ_Check(a)) {                              \
        u = (MPZ_Object *)Py_NewRef(a);              \
    }                                                \
    else if (PyLong_Check(a)) {                      \
        int error;                                   \
                                                     \
        ival = PyLong_AsInt64AndOverflow(a, &error); \
        if (error) {                                 \
            u = MPZ_from_int(a);                     \
            if (!u) {                                \
                goto end;                            \
            }                                        \
        }                                            \
    }                                                \
    else if (Number_Check(a)) {                      \
        goto numbers;                                \
    }                                                \
    else {                                           \
        goto fallback;                               \
    }

Py_LOCAL(PyObject *)
richcompare(PyObject *self, PyObject *other, int op)
{
    MPZ_Object *u = (MPZ_Object *)self, *v = NULL;
    zz_ord r;
    int64_t ival = 0;
    int64_t x, y;

    if (MPZ_small_value(self, &x) && MPZ_small_value(other, &y)) {
        switch (op) {
            case Py_LT: return PyBool_FromLong(x < y);
            case Py_LE: return PyBool_FromLong(x <= y);
            case Py_GT: return PyBool_FromLong(x > y);
            case Py_GE: return PyBool_FromLong(x >= y);
            case Py_EQ: return PyBool_FromLong(x == y);
            case Py_NE: return PyBool_FromLong(x != y);
        }
    }

    CHECK_OPv2(v, other);
    if (v) {
        r = zz_cmp(MPZ_Z(u), MPZ_Z(v));
    }
    else {
        r = zz_cmp(MPZ_Z(u), ival);
    }
    switch (op) {
        case Py_LT:
            return PyBool_FromLong(r == ZZ_LT);
        case Py_LE:
            return PyBool_FromLong(r != ZZ_GT);
        case Py_GT:
            return PyBool_FromLong(r == ZZ_GT);
        case Py_GE:
            return PyBool_FromLong(r != ZZ_LT);
        case Py_EQ:
            return PyBool_FromLong(r == ZZ_EQ);
        case Py_NE:
            return PyBool_FromLong(r != ZZ_EQ);
    }
    /* LCOV_EXCL_START */
end:
    return NULL;
    /* LCOV_EXCL_STOP */
fallback:
    Py_RETURN_NOTIMPLEMENTED;
numbers:
    self = MPZ_to_int((MPZ_Object *)self);
    if (!self) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    PyObject *res = PyObject_RichCompare(self, other, op);

    Py_DECREF(self);
    return res;
}

Py_LOCAL(Py_hash_t)
hash(PyObject *self)
{
    MPZ_Object *u = (MPZ_Object *)self;
#ifdef Py_GIL_DISABLED
    Py_hash_t hash = atomic_load_explicit((const _Atomic(Py_hash_t) *)&u->hash,
                                          memory_order_relaxed);
#else
    Py_hash_t hash = u->hash;
#endif

    if (hash != -1) {
        return hash;
    }

    if (!MPZ_IS_TAGGED(u->value)) {
        hash = u->value % pyhash_modulus;
        if (hash == -1) {
            hash = -2;
        }
#ifdef Py_GIL_DISABLED
        atomic_store_explicit((_Atomic(Py_hash_t) *)&u->hash,
                              hash, memory_order_relaxed);
#else
        u->hash = hash;
#endif
        return hash;
    }

    zz_t w;

    if (zz_init(&w)) {
        return -1; /* LCOV_EXCL_LINE */
    }
    assert((int64_t)INT64_MAX > pyhash_modulus);
    (void)zz_rem(MPZ_UNTAG_POINTER(u->value), (int64_t)pyhash_modulus, &w);
    assert(sizeof(Py_hash_t) == 8);
    (void)zz_get(&w, (int64_t *)&hash);
    zz_clear(&w);
    if (zz_isneg(MPZ_UNTAG_POINTER(u->value)) && hash) {
        hash = -(pyhash_modulus - hash);
    }
    if (hash == -1) {
        hash = -2;
    }
#ifdef Py_GIL_DISABLED
    atomic_store_explicit((_Atomic(Py_hash_t) *)&u->hash,
                          hash, memory_order_relaxed);
    return hash;
#else
    return u->hash = hash;
#endif
}

#define UNOP(suff, func, fastop)                                \
    Py_LOCAL(PyObject *)                                       \
    func(PyObject *self)                                       \
    {                                                          \
        if (fastop != MPZ_FAST_NONE) {                         \
            PyObject *fast_result = MPZ_small_unary(self, fastop); \
            if (fast_result || PyErr_Occurred()) {             \
                return fast_result;                            \
            }                                                  \
        }                                                      \
        MPZ_Object *u = (MPZ_Object *)self;                    \
        MPZ_Object *res = MPZ_new();                           \
                                                               \
        if (!res) {                                            \
            return NULL;                                       \
        }                                                      \
                                                               \
        zz_err ret = zz_##suff(MPZ_Z(u), MPZ_Z(res));                \
                                                               \
        if (ret) {                                             \
            Py_CLEAR(res);                                     \
            if (ret == ZZ_BUF) {                               \
                PyErr_SetString(PyExc_OverflowError,           \
                                "too many digits in integer"); \
            }                                                  \
            else {                                             \
                PyErr_NoMemory();                              \
            }                                                  \
        }                                                      \
        else {                                                 \
            MPZ_demote(res);                                  \
        }                                                      \
        return (PyObject *)res;                                \
    }

UNOP(pos, plus, MPZ_FAST_NONE)
UNOP(neg, nb_negative, MPZ_FAST_NEG)
UNOP(abs, nb_absolute, MPZ_FAST_ABS)
UNOP(invert, nb_invert, MPZ_FAST_INVERT) /* may overflow */

Py_LOCAL(PyObject *)
to_int(PyObject *self)
{
    return MPZ_to_int((MPZ_Object *)self);
}

Py_LOCAL(int)
to_bool(PyObject *self)
{
    MPZ_Object *u = (MPZ_Object *)self;
    if (!MPZ_IS_TAGGED(u->value)) {
        return u->value != 0;
    }
    return !zz_iszero(MPZ_Z(u));
}

static bool
MPZ_small_value(PyObject *obj, int64_t *value)
{
    if (MPZ_Check(obj)) {
        MPZ_Object *u = (MPZ_Object *)obj;
        if (!MPZ_IS_TAGGED(u->value)) {
            *value = u->value;
            return true;
        }
        return false;
    }
    if (PyLong_Check(obj)) {
        int error;
        int64_t v = PyLong_AsInt64AndOverflow(obj, &error);
        if (error || (v == -1 && PyErr_Occurred())
            || v < MPZ_SMALL_MIN || v > MPZ_SMALL_MAX)
        {
            return false;
        }
        *value = v;
        return true;
    }
    return false;
}

static bool
MPZ_small_mul_fits(int64_t a, int64_t b)
{
    return !a || !b
        || !((a > 0 && b > 0 && a > MPZ_SMALL_MAX / b)
             || (a > 0 && b < 0 && b < MPZ_SMALL_MIN / a)
             || (a < 0 && b > 0 && a < MPZ_SMALL_MIN / b)
             || (a < 0 && b < 0 && a < MPZ_SMALL_MAX / b));
}

#if defined(__SIZEOF_INT128__)
__extension__ typedef __int128 mpz_int128_t;
__extension__ typedef unsigned __int128 mpz_uint128_t;

static PyObject *
MPZ_small_mul_from_wide(mpz_int128_t product)
{
    mpz_uint128_t bits = (mpz_uint128_t)product;
    unsigned char bytes[sizeof(product)];

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    memcpy(bytes, &bits, sizeof(bytes));
#else
    for (size_t i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (unsigned char)(bits & 0xff);
        bits >>= 8;
    }
#endif

    MPZ_Object *res = MPZ_new();
    /* LCOV_EXCL_START */
    if (!res) {
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    zz_t *z = MPZ_Z(res);
    /* LCOV_EXCL_START */
    if (!z) {
        Py_DECREF(res);
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    zz_err ret;
    if (INT64_MIN <= product && product <= INT64_MAX) {
        ret = zz_set_i64((int64_t)product, z);
    }
    else {
        ret = zz_set_bytes(bytes, sizeof(bytes), true, z);
    }
    /* LCOV_EXCL_START */
    if (ret) {
        Py_DECREF(res);
        if (ret == ZZ_MEM) {
            return PyErr_NoMemory();
        }
        PyErr_SetString(PyExc_SystemError, "could not construct wide product");
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    return (PyObject *)res;
}
#endif

static PyObject *
MPZ_small_binary(PyObject *left, PyObject *right, mpz_fast_op op)
{
    int64_t a, b, result;

    if (op == MPZ_FAST_NONE
        || !MPZ_small_value(left, &a)
        || !MPZ_small_value(right, &b))
    {
        return NULL;
    }

    switch (op) {
        case MPZ_FAST_ADD:
            result = a + b;
            break;
        case MPZ_FAST_SUB:
            result = a - b;
            break;
        case MPZ_FAST_MUL:
#if defined(__SIZEOF_INT128__)
            {
                mpz_int128_t product = (mpz_int128_t)a * b;
                if (MPZ_SMALL_MIN <= product && product <= MPZ_SMALL_MAX) {
                    result = (int64_t)product;
                    break;
                }
                return MPZ_small_mul_from_wide(product);
            }
#else
            if (!MPZ_small_mul_fits(a, b)) {
                return NULL;
            }
            result = a * b;
            break;
#endif
        case MPZ_FAST_FLOORDIV:
        case MPZ_FAST_MOD:
            if (!b) {
                return NULL;
            }
            result = a % b;
            if (result && ((a < 0) != (b < 0))) {
                result += b;
                if (op == MPZ_FAST_FLOORDIV) {
                    result = a / b - 1;
                }
            }
            else if (op == MPZ_FAST_FLOORDIV) {
                result = a / b;
            }
            break;
        case MPZ_FAST_AND:
            result = a & b;
            break;
        case MPZ_FAST_OR:
            result = a | b;
            break;
        case MPZ_FAST_XOR:
            result = a ^ b;
            break;
        case MPZ_FAST_LSHIFT:
            if (b < 0 || a == 0) {
                if (b < 0) {
                    return NULL;
                }
                result = 0;
                break;
            }
            if (b >= MPZ_SMALL_BITCOUNT_MAX) {
                return NULL;
            }
            else {
                int64_t scale = INT64_C(1) << b;
                if (a > MPZ_SMALL_MAX / scale
                    || a < MPZ_SMALL_MIN / scale)
                {
                    return NULL;
                }
                result = a * scale;
            }
            break;
        case MPZ_FAST_RSHIFT:
            if (b < 0) {
                return NULL;
            }
            if (b >= MPZ_SMALL_BITCOUNT_MAX) {
                result = a < 0 ? -1 : 0;
            }
            else {
                int64_t scale = INT64_C(1) << b;
                result = a / scale;
                if (a < 0 && a % scale) {
                    result--;
                }
            }
            break;
        /* LCOV_EXCL_START */
        case MPZ_FAST_NONE:
        default:
            return NULL;
        /* LCOV_EXCL_STOP */
    }

    if (result < MPZ_SMALL_MIN || result > MPZ_SMALL_MAX) {
        return NULL;
    }

    MPZ_Object *res = MPZ_new();
    /* LCOV_EXCL_START */
    if (!res) {
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    MPZ_set_small(res, result);
    return (PyObject *)res;
}

static PyObject *
MPZ_small_unary(PyObject *self, mpz_fast_op op)
{
    if (!MPZ_Check(self) || MPZ_IS_TAGGED(((MPZ_Object *)self)->value)) {
        return NULL;
    }

    int64_t value = ((MPZ_Object *)self)->value;
    switch (op) {
        case MPZ_FAST_NEG:
            value = -value;
            break;
        case MPZ_FAST_ABS:
            if (value < 0) {
                value = -value;
            }
            break;
        case MPZ_FAST_INVERT:
            value = ~value;
            break;
        /* LCOV_EXCL_START */
        default:
            return NULL;
        /* LCOV_EXCL_STOP */
    }
    if (value < MPZ_SMALL_MIN || value > MPZ_SMALL_MAX) {
        return NULL;
    }

    MPZ_Object *res = MPZ_new();
    /* LCOV_EXCL_START */
    if (!res) {
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    MPZ_set_small(res, value);
    return (PyObject *)res;
}

#define BINOP_WITH_FAST(suff, slot, fastop)                     \
    Py_LOCAL(PyObject *)                                        \
    nb_##suff(PyObject *self, PyObject *other)                  \
    {                                                           \
        PyObject *fast_result = MPZ_small_binary(self, other, fastop); \
        if (fast_result || PyErr_Occurred()) {                  \
            return fast_result;                                 \
        }                                                       \
        MPZ_Object *u = NULL, *v = NULL, *res = NULL;           \
        int64_t ival = 0;                                       \
                                                                \
        CHECK_OPv2(u, self);                                    \
        CHECK_OPv2(v, other);                                   \
        zz_t *uz = u ? (MPZ_IS_TAGGED(u->value)                 \
                        ? MPZ_UNTAG_POINTER(u->value) : MPZ_Z(u)) \
                     : NULL;                                    \
        zz_t *vz = v ? (MPZ_IS_TAGGED(v->value)                 \
                        ? MPZ_UNTAG_POINTER(v->value) : MPZ_Z(v)) \
                     : NULL;                                    \
        res = MPZ_new();                                        \
        if (!res) {                                             \
            goto end;                                           \
        }                                                       \
                                                                \
        zz_err ret = ZZ_OK;                                     \
                                                                \
        if (u) {                                                \
            if (v) {                                            \
                ret = zz_##suff(uz, vz, MPZ_Z(res));           \
            }                                                   \
            else {                                              \
                ret = zz_##suff(uz, ival, MPZ_Z(res));          \
            }                                                   \
        }                                                       \
        else {                                                  \
            ret = zz_##suff(ival, vz, MPZ_Z(res));              \
        }                                                       \
        if (ret) {                                              \
            Py_CLEAR(res);                                      \
            if (ret == ZZ_VAL) {                                \
                PyErr_SetString(PyExc_ZeroDivisionError,        \
                                "division by zero");            \
            }                                                   \
            else if (ret == ZZ_BUF) {                           \
                PyErr_SetString(PyExc_OverflowError,            \
                                "too many digits in integer");  \
            }                                                   \
            else {                                              \
                PyErr_NoMemory();                               \
            }                                                   \
        }                                                       \
        else {                                                  \
            MPZ_demote(res);                                    \
        }                                                       \
    end:                                                        \
        Py_XDECREF((PyObject *)u);                              \
        Py_XDECREF((PyObject *)v);                              \
        return (PyObject *)res;                                 \
    fallback:                                                   \
        Py_XDECREF((PyObject *)u);                              \
        Py_XDECREF((PyObject *)v);                              \
        Py_RETURN_NOTIMPLEMENTED;                               \
    numbers:                                                    \
        Py_XDECREF((PyObject *)u);                              \
        Py_XDECREF((PyObject *)v);                              \
                                                                \
        PyObject *uf, *vf, *rf;                                 \
                                                                \
        if (Number_Check(self)) {                               \
            uf = Py_NewRef(self);                               \
        }                                                       \
        else {                                                  \
            uf = to_float(self);                                \
            if (!uf) {                                          \
                return NULL;                                    \
            }                                                   \
        }                                                       \
        if (Number_Check(other)) {                              \
            vf = Py_NewRef(other);                              \
        }                                                       \
        else {                                                  \
            vf = to_float(other);                               \
            if (!vf) {                                          \
                Py_DECREF(uf);                                  \
                return NULL;                                    \
            }                                                   \
        }                                                       \
        rf = slot(uf, vf);                                      \
        Py_DECREF(uf);                                          \
        Py_DECREF(vf);                                          \
        return rf;                                              \
    }

#define BINOP(suff, slot, fastop) \
    BINOP_WITH_FAST(suff, slot, fastop)

BINOP(add, PyNumber_Add, MPZ_FAST_ADD)
BINOP(sub, PyNumber_Subtract, MPZ_FAST_SUB)
BINOP(mul, PyNumber_Multiply, MPZ_FAST_MUL)

/* can't overflow */
BINOP(quo, PyNumber_FloorDivide, MPZ_FAST_FLOORDIV)
BINOP(rem, PyNumber_Remainder, MPZ_FAST_MOD)

#define CHECK_OP_INT(u, a)              \
    if (MPZ_Check(a)) {                 \
        u = (MPZ_Object *)Py_NewRef(a); \
    }                                   \
    else {                              \
        u = MPZ_from_int(a);            \
        if (!u) {                       \
            goto end;                   \
        }                               \
    }                                   \

#define CHECK_OP_INTv2(u, a)                         \
    if (MPZ_Check(a)) {                              \
        u = (MPZ_Object *)Py_NewRef(a);              \
    }                                                \
    else {                                           \
        int error;                                   \
                                                     \
        ival = PyLong_AsInt64AndOverflow(a, &error); \
        if (error) {                                 \
            u = MPZ_from_int(a);                     \
            if (!u) {                                \
                goto end;                            \
            }                                        \
        }                                            \
        else if (ival == -1 && PyErr_Occurred()) {   \
            goto end;                                \
        }                                            \
    }


Py_LOCAL(PyObject *)
nb_divmod(PyObject *self, PyObject *other)
{
    int64_t a, b;

    if (MPZ_small_value(self, &a) && MPZ_small_value(other, &b) && b) {
        int64_t quotient = a / b;
        int64_t remainder = a % b;
        if (remainder && ((a < 0) != (b < 0))) {
            quotient--;
            remainder += b;
        }

        MPZ_Object *q = MPZ_new();
        MPZ_Object *r = MPZ_new();
        PyObject *res = PyTuple_New(2);
        /* LCOV_EXCL_START */
        if (!q || !r || !res) {
            Py_XDECREF(q);
            Py_XDECREF(r);
            Py_XDECREF(res);
            return NULL;
        }
        /* LCOV_EXCL_STOP */
        MPZ_set_small(q, quotient);
        MPZ_set_small(r, remainder);
        PyTuple_SET_ITEM(res, 0, (PyObject *)q);
        PyTuple_SET_ITEM(res, 1, (PyObject *)r);
        return res;
    }

    PyObject *res = PyTuple_New(2);
    MPZ_Object *u = NULL, *v = NULL;
    int64_t ival = 0;

    if (!res) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    CHECK_OP_INTv2(u, self);
    CHECK_OP_INTv2(v, other);

    zz_t *uz = u ? (MPZ_IS_TAGGED(u->value)
                    ? MPZ_UNTAG_POINTER(u->value) : MPZ_Z(u)) : NULL;
    zz_t *vz = v ? (MPZ_IS_TAGGED(v->value)
                    ? MPZ_UNTAG_POINTER(v->value) : MPZ_Z(v)) : NULL;
    MPZ_Object *q = MPZ_new();
    MPZ_Object *r = MPZ_new();

    if (!q || !r) {
        /* LCOV_EXCL_START */
        Py_XDECREF((PyObject *)q);
        Py_XDECREF((PyObject *)r);
        return NULL;
        /* LCOV_EXCL_STOP */
    }

    zz_err ret = ZZ_OK;

    if (u) {
        if (v) {
            ret = zz_div(uz, vz, MPZ_Z(q), MPZ_Z(r));
        }
        else {
            ret = zz_div(uz, ival, MPZ_Z(q), MPZ_Z(r));
        }
    }
    else {
        ret = zz_div(ival, vz, MPZ_Z(q), MPZ_Z(r));
    }
    if (ret) {
        Py_DECREF(q);
        Py_DECREF(r);
        if (ret == ZZ_VAL) {
            PyErr_SetString(PyExc_ZeroDivisionError, "division by zero");
        }
        else {
            PyErr_NoMemory(); /* LCOV_EXCL_LINE */
        }
        goto end;
    }
    Py_XDECREF(u);
    Py_XDECREF(v);
    MPZ_demote(q);
    MPZ_demote(r);
    (void)PyTuple_SetItem(res, 0, (PyObject *)q);
    (void)PyTuple_SetItem(res, 1, (PyObject *)r);
    return res;
    /* LCOV_EXCL_START */
end:
    Py_DECREF(res);
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);
    return NULL;
    /* LCOV_EXCL_STOP */
}

Py_LOCAL(PyObject *)
nb_truediv(PyObject *self, PyObject *other)
{
    PyObject *res = NULL;
    MPZ_Object *u = NULL, *v = NULL;

    CHECK_OP(u, self);
    CHECK_OP(v, other);

    double d;

    zz_err ret = zz_truediv(MPZ_Z(u), MPZ_Z(v), &d);

    if (ret == ZZ_OK) {
        res = PyFloat_FromDouble(d);
        goto end;
    }
    if (ret == ZZ_VAL) {
        PyErr_SetString(PyExc_ZeroDivisionError, "division by zero");
    }
    else if (ret == ZZ_BUF) {
        PyErr_SetString(PyExc_OverflowError,
                        "integer too large to convert to float");
    }
    else {
        PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
end:
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);
    return res;
fallback:
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);
    Py_RETURN_NOTIMPLEMENTED;
numbers:
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);

    PyObject *uf, *vf;

    if (Number_Check(self)) {
        uf = Py_NewRef(self);
    }
    else {
        uf = to_float(self);
        if (!uf) {
            return NULL; /* LCOV_EXCL_LINE */
        }
    }
    if (Number_Check(other)) {
        vf = Py_NewRef(other);
    }
    else {
        vf = to_float(other);
        if (!vf) {
            /* LCOV_EXCL_START */
            Py_DECREF(uf);
            return NULL;
            /* LCOV_EXCL_STOP */
        }
    }
    res = PyNumber_TrueDivide(uf, vf);
    Py_DECREF(uf);
    Py_DECREF(vf);
    return res;
}

#define BINOP_INT_MIXED(suff, fastop)                           \
    Py_LOCAL(PyObject *)                                        \
    nb_##suff(PyObject *self, PyObject *other)                  \
    {                                                           \
        PyObject *fast_result = MPZ_small_binary(self, other, fastop); \
        if (fast_result || PyErr_Occurred()) {                  \
            return fast_result;                                 \
        }                                                       \
        MPZ_Object *u = NULL, *v = NULL, *res = NULL;           \
        int64_t ival = 0;                                       \
                                                                \
        CHECK_OP_INTv2(u, self);                                \
        CHECK_OP_INTv2(v, other);                               \
        zz_t *uz = u ? (MPZ_IS_TAGGED(u->value)                 \
                        ? MPZ_UNTAG_POINTER(u->value) : MPZ_Z(u)) \
                     : NULL;                                    \
        zz_t *vz = v ? (MPZ_IS_TAGGED(v->value)                 \
                        ? MPZ_UNTAG_POINTER(v->value) : MPZ_Z(v)) \
                     : NULL;                                    \
        res = MPZ_new();                                        \
        if (!res) {                                             \
            goto end;                                           \
        }                                                       \
                                                                \
        zz_err ret = ZZ_OK;                                     \
                                                                \
        if (u) {                                                \
            if (v) {                                            \
                ret = zz_##suff(uz, vz, MPZ_Z(res));           \
            }                                                   \
            else {                                              \
                ret = zz_##suff(uz, ival, MPZ_Z(res));          \
            }                                                   \
        }                                                       \
        else {                                                  \
            ret = zz_##suff(ival, vz, MPZ_Z(res));              \
        }                                                       \
        if (ret) {                                              \
            /* LCOV_EXCL_START */                               \
            Py_CLEAR(res);                                      \
            if (ret == ZZ_VAL) {                                \
                PyErr_SetString(PyExc_ValueError,               \
                                "negative shift count");        \
            }                                                   \
            else if (ret == ZZ_BUF) {                           \
                PyErr_SetString(PyExc_OverflowError,            \
                                "too many digits in integer");  \
            }                                                   \
            else {                                              \
                PyErr_NoMemory();                               \
            }                                                   \
            /* LCOV_EXCL_STOP */                                \
        }                                                       \
        else {                                                  \
            MPZ_demote(res);                                    \
        }                                                       \
    end:                                                        \
        Py_XDECREF((PyObject *)u);                              \
        Py_XDECREF((PyObject *)v);                              \
        return (PyObject *)res;                                 \
    }

#define BINOP_INT(suff, fastop)                                 \
    Py_LOCAL(PyObject *)                                        \
    nb_##suff(PyObject *self, PyObject *other)                  \
    {                                                           \
        PyObject *fast_result = MPZ_small_binary(self, other, fastop); \
        if (fast_result || PyErr_Occurred()) {                  \
            return fast_result;                                 \
        }                                                       \
        MPZ_Object *u = NULL, *v = NULL, *res = NULL;           \
                                                                \
        CHECK_OP_INT(u, self);                                  \
        CHECK_OP_INT(v, other);                                 \
        zz_t *uz = MPZ_IS_TAGGED(u->value)                      \
                 ? MPZ_UNTAG_POINTER(u->value) : MPZ_Z(u);      \
        zz_t *vz = MPZ_IS_TAGGED(v->value)                      \
                 ? MPZ_UNTAG_POINTER(v->value) : MPZ_Z(v);      \
        res = MPZ_new();                                        \
                                                                \
        zz_err ret = ZZ_OK;                                     \
                                                                \
        if (res && (ret = zz_##suff(uz, vz, MPZ_Z(res)))) {     \
            /* LCOV_EXCL_START */                               \
            Py_CLEAR(res);                                      \
            if (ret == ZZ_VAL) {                                \
                PyErr_SetString(PyExc_ValueError,               \
                                "negative shift count");        \
            }                                                   \
            else if (ret == ZZ_BUF) {                           \
                PyErr_SetString(PyExc_OverflowError,            \
                                "too many digits in integer");  \
            }                                                   \
            else {                                              \
                PyErr_NoMemory();                               \
            }                                                   \
            /* LCOV_EXCL_STOP */                                \
        }                                                       \
    end:                                                        \
        Py_XDECREF((PyObject *)u);                              \
        Py_XDECREF((PyObject *)v);                              \
        return (PyObject *)res;                                 \
    }

BINOP_INT_MIXED(and, MPZ_FAST_AND)
BINOP_INT_MIXED(or, MPZ_FAST_OR)
BINOP_INT_MIXED(xor, MPZ_FAST_XOR)
BINOP_INT(lshift, MPZ_FAST_LSHIFT)
BINOP_INT(rshift, MPZ_FAST_RSHIFT)

static PyObject *
MPZ_small_power(PyObject *base_obj, PyObject *exp_obj, PyObject *modulus)
{
    int64_t base, exponent;

    if (!Py_IsNone(modulus)
        || !MPZ_small_value(base_obj, &base)
        || !MPZ_small_value(exp_obj, &exponent)
        || exponent < 0)
    {
        return NULL;
    }

    int64_t result = 1;
    while (exponent) {
        if (exponent & 1) {
            if (!MPZ_small_mul_fits(result, base)) {
                return NULL;
            }
            result *= base;
        }
        exponent >>= 1;
        if (exponent) {
            if (!MPZ_small_mul_fits(base, base)) {
                return NULL;
            }
            base *= base;
        }
    }

    MPZ_Object *res = MPZ_new();
    /* LCOV_EXCL_START */
    if (!res) {
        return NULL;
    }
    /* LCOV_EXCL_STOP */
    MPZ_set_small(res, result);
    return (PyObject *)res;
}

Py_LOCAL(PyObject *)
power(PyObject *self, PyObject *other, PyObject *modulus)
{
    PyObject *fast_result = MPZ_small_power(self, other, modulus);
    if (fast_result || PyErr_Occurred()) {
        return fast_result;
    }

    MPZ_Object *res = NULL;
    MPZ_Object *u = NULL, *v = NULL;

    CHECK_OP(u, self);
    CHECK_OP(v, other);
    if (Py_IsNone(modulus)) {
        if (zz_isneg(MPZ_Z(v))) {
            PyObject *uf, *vf, *resf;

            uf = to_float((PyObject *)u);
            Py_DECREF(u);
            if (!uf) {
                Py_DECREF(v);
                return NULL;
            }
            vf = to_float((PyObject *)v);
            Py_DECREF(v);
            if (!vf) {
                Py_DECREF(uf);
                return NULL;
            }

            ternaryfunc nb_power = PyType_GetSlot(&PyFloat_Type, Py_nb_power);

            resf = nb_power(uf, vf, Py_None);
            Py_DECREF(uf);
            Py_DECREF(vf);
            return resf;
        }

        uint64_t exp;

        if (zz_get(MPZ_Z(v), &exp)) {
            PyErr_SetString(PyExc_OverflowError,
                            "too many digits in integer");
        }
        else {
            res = MPZ_new();
            if (res) {
                zz_err ret = zz_pow(MPZ_Z(u), exp, MPZ_Z(res));

                if (ret) {
                    Py_CLEAR(res);
                    if (ret == ZZ_MEM) {
                        PyErr_SetNone(PyExc_MemoryError); /* LCOV_EXCL_LINE */
                    }
                    else {
                        PyErr_SetString(PyExc_OverflowError,
                                        "too many digits in integer");
                    }
                }
            }
        }
        Py_DECREF(u);
        Py_DECREF(v);
        return (PyObject *)res;
    }
    else {
        MPZ_Object *w = NULL;

        CHECK_OP_INT(w, modulus);

        zz_err ret = ZZ_OK;

        res = MPZ_new();
        if (!res || (ret = zz_powm(MPZ_Z(u), MPZ_Z(v), MPZ_Z(w), MPZ_Z(res)))) {
            /* LCOV_EXCL_START */
            if (ret == ZZ_VAL) {
                PyErr_SetString(PyExc_ValueError,
                                "base is not invertible for the given modulus");
            }
            else {
                PyErr_NoMemory();
            }
            Py_CLEAR(res);
            /* LCOV_EXCL_STOP */
        }
        Py_DECREF(w);
    }
end:
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);
    return (PyObject *)res;
fallback:
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);
    Py_RETURN_NOTIMPLEMENTED;
numbers:
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);

    PyObject *uf, *vf;

    if (Number_Check(self)) {
        uf = Py_NewRef(self);
    }
    else {
        uf = to_float(self);
        if (!uf) {
            return NULL;
        }
    }
    if (Number_Check(other)) {
        vf = Py_NewRef(other);
    }
    else {
        vf = to_float(other);
        if (!vf) {
            Py_DECREF(uf);
            return NULL;
        }
    }

    PyObject *res2 = PyNumber_Power(uf, vf, Py_None);

    Py_DECREF(uf);
    Py_DECREF(vf);
    return res2;
}

static PyNumberMethods as_number = {
    .nb_add = nb_add,
    .nb_subtract = nb_sub,
    .nb_multiply = nb_mul,
    .nb_divmod = nb_divmod,
    .nb_floor_divide = nb_quo,
    .nb_true_divide = nb_truediv,
    .nb_remainder = nb_rem,
    .nb_power = power,
    .nb_positive = plus,
    .nb_negative = nb_negative,
    .nb_absolute = nb_absolute,
    .nb_invert = nb_invert,
    .nb_lshift = nb_lshift,
    .nb_rshift = nb_rshift,
    .nb_and = nb_and,
    .nb_or = nb_or,
    .nb_xor = nb_xor,
    .nb_int = to_int,
    .nb_float = to_float,
    .nb_index = to_int,
    .nb_bool = to_bool,
};

Py_LOCAL_INLINE(PyObject *)
get_copy(PyObject *self, void *Py_UNUSED(args))
{
    return Py_NewRef(self);
}

Py_LOCAL(PyObject *)
get_one(PyObject *Py_UNUSED(self), void *Py_UNUSED(args))
{
    MPZ_Object *res = MPZ_new();

    if (res && zz_set(1, MPZ_Z(res))) {
        PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
    return (PyObject *)res;
}

Py_LOCAL_INLINE(PyObject *)
get_zero(PyObject *Py_UNUSED(self), void *Py_UNUSED(args))
{
    return (PyObject *)MPZ_new();
}

static PyGetSetDef getsetters[] = {
    {"numerator", (getter)get_copy, NULL,
     "the numerator of self (the value itself)", NULL},
    {"denominator", (getter)get_one, NULL,
     "the denominator of self (mpz(1))", NULL},
    {"real", (getter)get_copy, NULL, "the real part of self (the value itself)",
     NULL},
    {"imag", (getter)get_zero, NULL, "the imaginary part of self (mpz(0))",
     NULL},
    {NULL} /* sentinel */
};

Py_LOCAL(PyObject *)
bit_length(PyObject *self, PyObject *Py_UNUSED(args))
{
    MPZ_Object *u = (MPZ_Object *)self;
    zz_digit_t digit = zz_bitlen(MPZ_Z(u));

    return PyLong_FromUnsignedLongLong(digit);
}

Py_LOCAL(PyObject *)
bit_count(PyObject *self, PyObject *Py_UNUSED(args))
{
    MPZ_Object *u = (MPZ_Object *)self;
    zz_bitcnt_t count = zz_bitcnt(MPZ_Z(u));

    return PyLong_FromUnsignedLongLong(count);
}

Py_LOCAL(PyObject *)
to_bytes(PyObject *self, PyObject *const *args, Py_ssize_t nargs,
         PyObject *kwnames)
{
    static const char *const keywords[] = {"length", "byteorder", "signed"};
    const static gmp_pyargs fnargs = {
        .keywords = keywords,
        .maxpos = 2,
        .minargs = 0,
        .maxargs = 3,
        .fname = "to_bytes",
    };
    Py_ssize_t argidx[3] = {-1, -1, -1};

    if (gmp_parse_pyargs(&fnargs, argidx, args, nargs, kwnames) == -1) {
        return NULL;
    }

    Py_ssize_t length = 1;
    int is_big = 1, is_signed = 0;

    if (argidx[0] >= 0) {
        PyObject *arg = args[argidx[0]];

        if (PyLong_Check(arg)) {
            length = PyLong_AsSsize_t(arg);
            if (length < 0) {
                PyErr_SetString(PyExc_ValueError,
                                "length argument must be non-negative");
                return NULL;
            }
        }
        else {
            PyErr_SetString(PyExc_TypeError,
                            "to_bytes() takes an integer argument 'length'");
            return NULL;
        }
    }
    if (argidx[1] >= 0) {
        PyObject *arg = args[argidx[1]];

        if (PyUnicode_Check(arg)) {
            const char *byteorder = PyUnicode_AsUTF8AndSize(arg, NULL);

            if (!byteorder) {
                return NULL; /* LCOV_EXCL_LINE */
            }
            else if (strcmp(byteorder, "big") == 0) {
                is_big = 1;
            }
            else if (strcmp(byteorder, "little") == 0) {
                is_big = 0;
            }
            else {
                PyErr_SetString(PyExc_ValueError,
                                "byteorder must be either 'little' or 'big'");
                return NULL;
            }
        }
        else {
            PyErr_SetString(PyExc_TypeError,
                            "to_bytes() argument 'byteorder' must be str");
            return NULL;
        }
    }
    if (argidx[2] >= 0) {
        is_signed = PyObject_IsTrue(args[argidx[2]]);
    }
    return MPZ_to_bytes((MPZ_Object *)self, length, is_big, is_signed);
}

Py_LOCAL(PyObject *)
_from_bytes(PyObject *Py_UNUSED(type), PyObject *bytes)
{
    return (PyObject *)MPZ_from_bytes(bytes, 0, 1);
}

Py_LOCAL(PyObject *)
from_bytes(PyTypeObject *Py_UNUSED(type), PyObject *const *args,
           Py_ssize_t nargs, PyObject *kwnames)
{
    static const char *const keywords[] = {"bytes", "byteorder", "signed"};
    const static gmp_pyargs fnargs = {
        .keywords = keywords,
        .maxpos = 3,
        .minargs = 1,
        .maxargs = 3,
        .fname = "from_bytes",
    };
    Py_ssize_t argidx[3] = {-1, -1, -1};

    if (gmp_parse_pyargs(&fnargs, argidx, args, nargs, kwnames) == -1) {
        return NULL;
    }

    int is_big = 1, is_signed = 0;

    if (argidx[1] >= 0) {
        PyObject *arg = args[argidx[1]];

        if (PyUnicode_Check(arg)) {
            const char *byteorder = PyUnicode_AsUTF8AndSize(arg, NULL);

            if (!byteorder) {
                return NULL; /* LCOV_EXCL_LINE */
            }
            else if (strcmp(byteorder, "big") == 0) {
                is_big = 1;
            }
            else if (strcmp(byteorder, "little") == 0) {
                is_big = 0;
            }
            else {
                PyErr_SetString(PyExc_ValueError,
                                ("byteorder must be either 'little'"
                                 " or 'big'"));
                return NULL;
            }
        }
        else {
            PyErr_SetString(PyExc_TypeError,
                            ("from_bytes() argument 'byteorder'"
                             " must be str"));
            return NULL;
        }
    }
    if (argidx[2] >= 0) {
        is_signed = PyObject_IsTrue(args[argidx[2]]);
    }
    return (PyObject *)MPZ_from_bytes(args[argidx[0]], is_big, is_signed);
}

Py_LOCAL(PyObject *)
as_integer_ratio(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyObject *one = get_one(NULL, NULL);

    if (!one) {
        return NULL; /* LCOV_EXCL_LINE */
    }

    PyObject *u = Py_NewRef(self);
    PyObject *ratio_tuple = PyTuple_Pack(2, u, one);

    Py_DECREF(u);
    Py_DECREF(one);
    return ratio_tuple;
}

Py_LOCAL(PyObject *)
__round__(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs > 1) {
        PyErr_Format(PyExc_TypeError,
                     "__round__ expected at most 1 argument, got %zu");
        return NULL;
    }

    MPZ_Object *u = (MPZ_Object *)self;

    if (!nargs) {
noop:
        return plus(self);
    }

    MPZ_Object *ndigits = NULL;

    if (MPZ_Check(args[0])) {
        ndigits = (MPZ_Object *)plus(args[0]);
    }
    else {
        ndigits = MPZ_from_int(args[0]);
    }
    if (!ndigits) {
        return NULL;
    }
    if (!zz_isneg(MPZ_Z(ndigits))) {
        Py_DECREF(ndigits);
        goto noop;
    }

    zz_t divisor;
    uint64_t exp;

    (void)zz_neg(MPZ_Z(ndigits), MPZ_Z(ndigits));
    if (zz_init(&divisor) || zz_set(10, &divisor)) {
        /* LCOV_EXCL_START */
        zz_clear(&divisor);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    if (zz_get(MPZ_Z(ndigits), &exp)) {
        zz_clear(&divisor);
        goto overflow;
    }

    zz_err ret = zz_pow(&divisor, exp, &divisor);

    if (ret) {
        zz_clear(&divisor);
        Py_DECREF(ndigits);
        if (ret == ZZ_MEM) {
            return PyErr_NoMemory(); /* LCOV_EXCL_LINE */
        }
overflow:
        PyErr_SetString(PyExc_OverflowError,
                        "too many digits in integer");
        return NULL;
    }
    Py_DECREF(ndigits);

    MPZ_Object *res = MPZ_new();

    if (!res) {
        /* LCOV_EXCL_START */
        zz_clear(&divisor);
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    if (zz_divnear(MPZ_Z(u), &divisor, NULL, MPZ_Z(res))) {
        /* LCOV_EXCL_START */
        zz_clear(&divisor);
        Py_DECREF(res);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    zz_clear(&divisor);
    if (zz_sub(MPZ_Z(u), MPZ_Z(res), MPZ_Z(res))) {
        /* LCOV_EXCL_START */
        Py_DECREF(res);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    return (PyObject *)res;
}

Py_LOCAL(PyObject *)
__reduce_ex__(PyObject *self, PyObject *Py_UNUSED(protocol))
{
    MPZ_Object *u = (MPZ_Object *)self;
    Py_ssize_t len;

    if (!MPZ_IS_TAGGED(u->value)) {
        len = 8;
    }
    else {
        len = 8*((Py_ssize_t)MPZ_UNTAG_POINTER(u->value)->size + 1);
    }

    return Py_BuildValue("N(N)",
                         PyObject_GetAttrString(self, "_from_bytes"),
                         MPZ_to_bytes(u, len, 0, 1));
}

Py_LOCAL(PyObject *)
__sizeof__(PyObject *self, PyObject *Py_UNUSED(args))
{
    MPZ_Object *u = (MPZ_Object *)self;

    size_t size = sizeof(MPZ_Object);
    if (MPZ_IS_TAGGED(u->value)) {
        size += zz_sizeof(MPZ_UNTAG_POINTER(u->value));
    }
    return PyLong_FromSize_t(size);
}

Py_LOCAL_INLINE(PyObject *)
is_integer(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(args))
{
    Py_RETURN_TRUE;
}

Py_LOCAL(PyObject *)
digits(PyObject *self, PyObject *const *args, Py_ssize_t nargs,
       PyObject *kwnames)
{
    static const char *const keywords[] = {"base"};
    const static gmp_pyargs fnargs = {
        .keywords = keywords,
        .maxpos = 1,
        .minargs = 0,
        .maxargs = 1,
        .fname = "digits",
    };
    Py_ssize_t argidx[1] = {-1};

    if (gmp_parse_pyargs(&fnargs, argidx, args, nargs, kwnames) == -1) {
        return NULL;
    }

    int base = 10;

    if (argidx[0] != -1) {
        PyObject *arg = args[argidx[0]];

        if (PyLong_Check(arg)) {
            base = PyLong_AsInt(args[argidx[0]]);
            if (base == -1 && PyErr_Occurred()) {
                return NULL;
            }
        }
        else {
            PyErr_SetString(PyExc_TypeError,
                            "digits() takes an integer argument 'base'");
            return NULL;
        }
    }
    return MPZ_to_str((MPZ_Object *)self, base, false);
}

/* Accomulates decimal digit characters from an input string,
   returns nonnegative integer or -1 on error.
*/
Py_LOCAL(Py_ssize_t)
get_integer(char **start, const char *end)
{
    char *pos = *start;
    Py_ssize_t accumulator = 0, digitval;

    for (; pos < end; pos++) {
        digitval = *pos - '0';
        if (digitval < 0 || digitval > 9) {
            break;
        }
        if (accumulator > (PY_SSIZE_T_MAX - digitval) / 10) {
            PyErr_Format(PyExc_ValueError,
                         "Too many decimal digits in format string");
            return -1;
        }
        accumulator = accumulator * 10 + digitval;
    }
    *start = pos;
    return accumulator;
}

Py_LOCAL_INLINE(int)
is_alignment_token(char c)
{
    switch (c) {
    case '<':
    case '>':
    case '=':
    case '^':
        return 1;
    default:
        return 0;
    }
}

Py_LOCAL_INLINE(int)
is_sign_element(char c)
{
    switch (c) {
    case ' ':
    case '+':
    case '-':
        return 1;
    default:
        return 0;
    }
}

typedef struct {
    char fill_char;
    char align;
    bool zeropad;
    bool alternate;
    char sign;
    Py_ssize_t width;
    char group;
    int base;
    char prefix[2];
    char type;
} IntFormatSpec;

/* Fills in format with the parsed information.  Returns 1 on success,
   0 on failure with an exception set.
*/
Py_LOCAL(int)
parse_int_format_spec(PyObject *obj, PyObject *format_spec,
                      Py_ssize_t len, IntFormatSpec *format)
{
    const char *start = PyUnicode_AsUTF8AndSize(format_spec, NULL);
    char *pos = (char *)start;
    const char *end = start + len;
    bool align_specified = false;
    bool fill_char_specified = false;
    bool thousands_separators = false;

    format->fill_char = ' ';
    format->align = '>';
    format->zeropad = false;
    format->alternate = false;
    format->sign = '\0';
    format->width = -1;
    format->group = 0;
    format->base = 10;
    format->prefix[0] = '0';
    format->prefix[1] = '\0';
    format->type = 'd';
    assert(pos);
    /* If the second char is an alignment token, then parse the fill char. */
    if (end-pos >= 2 && is_alignment_token(*(pos + 1))) {
        format->fill_char = *pos++;
        format->align = *pos++;
        fill_char_specified = true;
        align_specified = true;
    }
    else if (end-pos >= 1 && is_alignment_token(*pos)) {
        format->align = *pos++;
        align_specified = true;
    }
    /* Parse the various sign options. */
    if (end-pos >= 1 && is_sign_element(*pos)) {
        format->sign = *pos++;
    }
    /* If the next character is #, we're in alternate mode. */
    if (end-pos >= 1 && *pos == '#') {
        format->alternate = true;
        pos++;
    }
    /* The special case for 0-padding (backwards compat). */
    if (!fill_char_specified && end-pos >= 1 && *pos == '0') {
        format->fill_char = '0';
        if (!align_specified) {
            format->align = '=';
        }
        pos++;
    }
    format->width = get_integer(&pos, end);
    if (format->width == -1) {
        return 0; /* overflow */
    }
    if (format->fill_char == '0' && format->align == '='
        && format->width > 0)
    {
        format->zeropad = true;
    }
    /* Underscore signifies thousands separators. */
    if (end-pos && *pos == '_') {
        thousands_separators = true;
        pos++;
    }
    /* Finally, parse the type field. */
    if (end-pos > 1) {
        /* More than one char remains, so this is an invalid format
           specifier. */
        PyErr_Format(PyExc_ValueError,
                     ("Invalid format specifier '%U' for object "
                      "of type '%.200U'"), format_spec,
                     PyType_GetFullyQualifiedName(Py_TYPE(obj)));
        return 0;
    }
    if (end-pos == 1) {
        format->type = *pos++;
        switch (format->type) {
        case 'b':
            format->base = 2;
            break;
        case 'o':
            format->base = 8;
            break;
        case 'x':
            format->base = 16;
            break;
        case 'X':
            format->base = -16;
            break;
        default:
        case 'd':
            format->base = 10;
            format->alternate = 0;
            break;
        }
    }
    if (format->alternate) {
        if (format->base == 2) {
            format->prefix[1] = 'b';
        }
        else if (format->base == 8) {
            format->prefix[1] = 'o';
        }
        else if (format->base == 16) {
            format->prefix[1] = 'x';
        }
        else {
            format->prefix[1] = 'X';
        }
    }
    if (thousands_separators) {
        if (format->base == 10) {
            format->group = 3;
        }
        else {
            format->group = 4;
        }
    }
    return 1;
}

/* Describes the layout for an integer, see the comment in
   calc_number_widths() for details. */
typedef struct {
    Py_ssize_t n_lpadding;
    Py_ssize_t n_prefix;
    Py_ssize_t n_spadding;
    Py_ssize_t n_rpadding;
    char sign;
    Py_ssize_t n_leading_zeros;
    Py_ssize_t n_sign; /* number of digits needed for sign */
    Py_ssize_t n_digits; /* the number of digits, */
    Py_ssize_t n_grouped_digits;  /* ... including separators. */
} IntFieldWidths;

Py_LOCAL(Py_ssize_t)
calc_number_widths(bool negative, size_t len, const IntFormatSpec *format,
                   IntFieldWidths *spec)
{
    spec->n_lpadding = 0;
    spec->n_prefix = format->alternate ? 2 : 0;
    spec->n_spadding = 0;
    spec->n_rpadding = 0;
    spec->sign = '\0';
    spec->n_sign = 0;
    spec->n_leading_zeros = 0;
    spec->n_digits = (Py_ssize_t)len;
    spec->n_grouped_digits = spec->n_digits;
    /* The output will look like:
       |                                                                   |
       | <lpadding> <sign> <prefix> <spadding> <grouped_digits> <rpadding> |
       |                                                                   |

       Sign is computed from format->sign and the actual sign of the number.
       Prefix is given (it's for the '0x' prefix).
       Digits is already known.
       The total width is either given, or computed from the actual digits.
    */
    switch (format->sign) {
    case '+':
        spec->n_sign = 1;
        spec->sign = negative ? '-' : '+';
        break;
    case ' ':
        spec->n_sign = 1;
        spec->sign = negative ? '-' : ' ';
        break;
    case '-':
    default:
        if (negative) {
            spec->n_sign = 1;
            spec->sign = '-';
        }
    }

    Py_ssize_t n = spec->n_digits;
    Py_ssize_t m = format->group;
    Py_ssize_t w = format->width - spec->n_sign - spec->n_prefix;

    if (format->group) {
        /* Compute number of grouped digits.  If no zero-padding is needed,
           i.e. n digits being grouped in m digits, then the number of
           separators is obviously ⌊(n - 1)/m⌋.

           The tricky part is computing number of leading zeros, if required.
           Let now w - requested width of output, without sign and prefix,
           and n - number of digits in the number.
           Then if x = ⌈(w*m + 1)/(m + 1)⌉ > n - it's the required number
           of digits, including zero-padding.

           Indeed, w - x - ⌊(x - 1)/m⌋ = w - ⌊((m + 1)*x - 1)/m⌋.
           Now (positive m) use identity ⌈n/m⌉ = ⌊(n - 1)/m⌋ + 1:
           = w - ⌊((m+1)*⌊(w*m)/(m + 1)⌋ + m)/m⌋ =
           = ⌊(m + 1)/m*{(w*m)/(m + 1)} - 1⌋.  That's equal either to
           0 or -1, because -1 ≤ (m + 1)/m*{(w*m)/(m + 1)} - 1 < 1/m < 1.

           In other words, actual width of output will be either w or
           one digit bigger, as in examples below:

              >>> format(123, '011_d')
              '000_000_123'
              >>> format(123, '012_d')
              '0_000_000_123'
         */
        if (format->zeropad) {
            spec->n_leading_zeros = Py_MAX(0, (m*(w + 1) + 1)/(m + 1) - n);
            n += spec->n_leading_zeros;
            spec->n_digits = n;
        }
        spec->n_grouped_digits = n + (n - 1)/m;
    }
    w -= spec->n_grouped_digits;
    assert(!spec->n_leading_zeros || w == 0 || w == -1);
    /* Given the desired width and the total of digit and non-digit
       space we consume, see if we need any padding.  format->width can
       be zero (meaning no padding). */
    if (w > 0) {
        switch (format->align) {
        case '<':
            spec->n_rpadding = w;
            break;
        case '^':
            spec->n_lpadding = w / 2;
            spec->n_rpadding = w - spec->n_lpadding;
            break;
        case '=':
            spec->n_spadding = w;
            break;
        case '>':
        default:
            spec->n_lpadding = w;
            break;
        }
    }
    return (spec->n_lpadding + spec->n_sign + spec->n_prefix
            + spec->n_spadding + spec->n_grouped_digits + spec->n_rpadding);
}

Py_LOCAL(void)
insert_from_end_inplace(char *str, Py_ssize_t n, char c)
{
    Py_ssize_t len = (Py_ssize_t)strlen(str);
    Py_ssize_t src = len, dest = len + (len - 1)/n, count = -1;

    assert(str && 0 < n);
    while (src >= 0) {
        if (count > 0 && count % n == 0 && src < len) {
            str[dest--] = c;
        }
        str[dest--] = str[src--];
        count++;
    }
}

Py_LOCAL(PyObject *)
MPZ_format(MPZ_Object *value, const IntFormatSpec *format)
{
    size_t n_total;
    bool negative = zz_isneg(MPZ_Z(value));
    IntFieldWidths spec;

    /* n_total will be exact, unless base = 10.  Then it could
       be 1 too big. */
    (void)zz_sizeinbase(MPZ_Z(value), format->base, &n_total);
    n_total = (size_t)calc_number_widths(negative, n_total, format, &spec);

    char *buf = malloc(n_total + 1), *p = buf;

    if (buf == NULL || zz_get_str(MPZ_Z(value), format->base, buf)) {
        /* LCOV_EXCL_START */
        free(buf);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    if (format->base == 10) {
        n_total = (size_t)calc_number_widths(negative, strlen(buf) - negative,
                                             format, &spec);
    }
    /* Fill in leading zeros and separators, if specified. */
    memmove(buf + spec.n_leading_zeros, buf + negative,
            strlen(buf) - negative + 1);
    for (Py_ssize_t i = 0; i < spec.n_leading_zeros; i++) {
        buf[i] = '0';
    }
    if (spec.n_grouped_digits > spec.n_digits) {
        insert_from_end_inplace(buf, format->group, '_');
    }
    memmove(buf + spec.n_lpadding + spec.n_sign + spec.n_prefix + spec.n_spadding,
            buf, (size_t)spec.n_grouped_digits);
    /* Fill in the non-digit parts of a number's string representation,
       as determined in calc_number_widths(). */
    for (Py_ssize_t i = 0; i < spec.n_lpadding; i++) {
        *(p++) = format->fill_char;
    }
    if (spec.n_sign) {
        *(p++) = spec.sign;
    }
    if (spec.n_prefix) {
        *(p++) = format->prefix[0];
        *(p++) = format->prefix[1];
    }
    for (Py_ssize_t i = 0; i < spec.n_spadding; i++) {
        *(p++) = format->fill_char;
    }
    p += spec.n_grouped_digits;
    for (Py_ssize_t i = 0; i < spec.n_rpadding; i++) {
        *(p++) = format->fill_char;
    }
    *p = '\0';

    PyObject *res = PyUnicode_FromString(buf);

    free(buf);
    return res;
}

Py_LOCAL(PyObject *)
__format__(PyObject *self, PyObject *format_spec)
{
    if (!PyUnicode_Check(format_spec)) {
        PyErr_Format(PyExc_TypeError,
                     "__format__() argument must be str, not %U",
                     PyType_GetFullyQualifiedName(Py_TYPE(format_spec)));
        return NULL;
    }

    Py_ssize_t len = PyUnicode_GetLength(format_spec);

    if (!len) {
       return PyObject_Str(self);
    }

    IntFormatSpec format;
    unaryfunc cast = to_int;

    if (PyUnicode_IS_ASCII(format_spec)) {
        if (!parse_int_format_spec(self, format_spec, len, &format)) {
            PyErr_Clear();
            goto fallback;
        }
    }
    else {
        goto fallback;
    }
    switch (format.type) {
    case 'b':
    case 'd':
    case 'o':
    case 'x':
    case 'X':
        return MPZ_format((MPZ_Object *)self, &format);
    case 'c':
    case 'n':
        break;
    case 'e':
    case 'E':
    case 'f':
    case 'F':
    case 'g':
    case 'G':
    case '%':
        cast = to_float;
        break;
    default:
        PyErr_Format(PyExc_ValueError,
                     "Unknown format code '%c' for object of type '%U'",
                     format.type, PyType_GetFullyQualifiedName(Py_TYPE(self)));
        return NULL;
    }

fallback:
    {
        PyObject *num = cast(self);

        if (!num) {
            return NULL; /* LCOV_EXCL_LINE */
        }

        PyObject *res = PyObject_CallMethod(num, "__format__", "O", format_spec);

        Py_DECREF(num);
        return res;
    }
}

/* Explicit signatures for METH_NOARGS methods are redundant
   since CPython 3.13. */

static PyMethodDef methods[] = {
    {"conjugate", (PyCFunction)plus, METH_NOARGS,
     "conjugate($self, /)\n--\n\nReturns self."},
    {"bit_length", bit_length, METH_NOARGS,
     ("bit_length($self, /)\n--\n\nNumber of bits necessary "
      "to represent self in binary.")},
    {"bit_count", bit_count, METH_NOARGS,
     ("bit_count($self, /)\n--\n\nNumber of ones in the binary "
      "representation of the absolute value of self.")},
    {"to_bytes", (PyCFunction)to_bytes, METH_FASTCALL | METH_KEYWORDS,
     "to_bytes($self, /, length=1, byteorder=\'big\', *, signed=False)\n--\n\n\
Return an array of bytes representing self.\n\n\
The integer is represented using length bytes.  An OverflowError is\n\
raised if self is not representable with the given number of bytes.\n\n\
The byteorder argument determines the byte order used to represent self.\n\
Accepted values are \'big\' and \'little\', when the most significant\n\
byte is at the beginning or at the end of the byte array, respectively.\n\n\
The signed argument determines whether two\'s complement is used to\n\
represent self.  If signed is False and a negative integer is given,\n\
an OverflowError is raised."},
    {"from_bytes", (PyCFunction)from_bytes,
     METH_FASTCALL | METH_KEYWORDS | METH_CLASS,
     "from_bytes($type, /, bytes, byteorder=\'big\', *, signed=False)\n--\n\n\
Return the integer represented by the given array of bytes.\n\n\
The argument bytes must either be a bytes-like object or an iterable\n\
producing bytes.\n\n\
The byteorder argument determines the byte order used to represent the\n\
integer.  Accepted values are \'big\' and \'little\', when the most\n\
significant byte is at the beginning or at the end of the byte array,\n\
respectively.\n\n\
The signed argument indicates whether two’s complement is used."},
    {"as_integer_ratio", as_integer_ratio, METH_NOARGS,
     ("as_integer_ratio($self, /)\n--\n\nReturn a pair of integers, "
      "whose ratio is equal to self.\n\n"
      "The ratio is in lowest terms and has a positive denominator.")},
    {"__trunc__", (PyCFunction)plus, METH_NOARGS,
     "__trunc__($self, /)\n--\n\nReturns self."},
    {"__floor__", (PyCFunction)plus, METH_NOARGS,
     "__floor__($self, /)\n--\n\nReturns self."},
    {"__ceil__", (PyCFunction)plus, METH_NOARGS,
     "__ceil__($self, /)\n--\n\nReturns self."},
    {"__round__", (PyCFunction)__round__, METH_FASTCALL,
     ("__round__($self, ndigits=0, /)\n--\n\n"
      "Round self to to the closest multiple of 10**-ndigits\n\n"
      "Always return an integer.  If two multiples are equally close,\n"
      "rounding is done toward the even choice.")},
    {"__reduce_ex__", __reduce_ex__, METH_O,
     ("__reduce_ex__($self, protocol, /)\n--\n\n"
      "Return state information for pickling.")},
    {"__format__", __format__, METH_O,
     ("__format__($self, format_spec, /)\n--\n\n"
      "Convert self to a string according to format_spec.")},
    {"__sizeof__", __sizeof__, METH_NOARGS,
     "__sizeof__($self, /)\n--\n\nReturns size of self in memory, in bytes."},
    {"is_integer", is_integer, METH_NOARGS,
     "is_integer($self, /)\n--\n\nReturns True."},
    {"digits", (PyCFunction)digits, METH_FASTCALL | METH_KEYWORDS,
     ("digits($self, base=10)\n--\n\n"
      "Return string representing self in the given base.\n\n"
      "Values for base can range between 2 to 36.")},
    {"_from_bytes", _from_bytes, METH_O | METH_CLASS,
     "_from_bytes($type, bytes, /)\n--\n\nReconstruct an integer from bytes."},
    {NULL} /* sentinel */
};

PyDoc_STRVAR(mpz_doc, "mpz(number=0, /)\nmpz(string, /, base=10)\n\n\
Convert a number or a string to an integer.  If numeric argument is not\n\
an int subclass, return same as mpz(int(number)).\n\n\
If argument is not a number or if base is given, then it must be a string,\n\
bytes, or bytearray instance representing an integer literal in the\n\
given base.  The literal can be preceded by '+' or '-' and be surrounded\n\
by whitespace.  Valid bases are 0 and 2-36.  Base 0 means to interpret \n\
the base from the string as an integer literal.");

PyTypeObject MPZ_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "gmp.mpz",
    .tp_basicsize = sizeof(MPZ_Object),
    .tp_new = new,
    .tp_dealloc = dealloc,
    .tp_repr = repr,
    .tp_str = str,
    .tp_richcompare = richcompare,
    .tp_hash = hash,
    .tp_as_number = &as_number,
    .tp_getset = getsetters,
    .tp_methods = methods,
    .tp_doc = mpz_doc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
    .tp_vectorcall = vectorcall,
};

Py_LOCAL(PyObject *)
gmp_gcd(PyObject *Py_UNUSED(module), PyObject *const *args, Py_ssize_t nargs)
{
    MPZ_Object *res = MPZ_new();

    if (!res) {
        return (PyObject *)res; /* LCOV_EXCL_LINE */
    }
    for (Py_ssize_t i = 0; i < nargs; i++) {
        MPZ_Object *arg;

        CHECK_OP_INT(arg, args[i]);
        if (zz_cmp(MPZ_Z(res), 1) == ZZ_EQ) {
            Py_DECREF(arg);
            continue;
        }
        if (zz_gcdext(MPZ_Z(res), MPZ_Z(arg), MPZ_Z(res), NULL, NULL)) {
            /* LCOV_EXCL_START */
            Py_DECREF(res);
            Py_DECREF(arg);
            return PyErr_NoMemory();
            /* LCOV_EXCL_STOP */
        }
        Py_DECREF(arg);
    }
    return (PyObject *)res;
end:
    Py_DECREF(res);
    return NULL;
}

Py_LOCAL(PyObject *)
gmp_gcdext(PyObject *Py_UNUSED(module), PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "gcdext() expects two arguments");
        return NULL;
    }
    MPZ_Object *u = NULL, *v = NULL;
    MPZ_Object *g = MPZ_new(), *s = MPZ_new(), *t = MPZ_new();

    if (!g || !s || !t) {
        /* LCOV_EXCL_START */
        Py_XDECREF((PyObject *)g);
        Py_XDECREF((PyObject *)s);
        Py_XDECREF((PyObject *)t);
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }
    CHECK_OP_INT(u, args[0]);
    CHECK_OP_INT(v, args[1]);

    zz_err ret = zz_gcdext(MPZ_Z(u), MPZ_Z(v), MPZ_Z(g), MPZ_Z(s), MPZ_Z(t));

    Py_DECREF(u);
    Py_DECREF(v);
    if (ret == ZZ_MEM) {
        return PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
    PyObject *tup = PyTuple_Pack(3, g, s, t);

    Py_DECREF(g);
    Py_DECREF(s);
    Py_DECREF(t);
    return tup;
end:
    Py_DECREF(g);
    Py_DECREF(s);
    Py_DECREF(t);
    Py_XDECREF((PyObject *)u);
    Py_XDECREF((PyObject *)v);
    return NULL;
}

Py_LOCAL(PyObject *)
gmp_lcm(PyObject *Py_UNUSED(module), PyObject *const *args, Py_ssize_t nargs)
{
    MPZ_Object *res = MPZ_new();

    if (!res || zz_set(1, MPZ_Z(res))) {
        return PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
    for (Py_ssize_t i = 0; i < nargs; i++) {
        MPZ_Object *arg;

        CHECK_OP_INT(arg, args[i]);
        if (zz_cmp(MPZ_Z(res), 0) == ZZ_EQ) {
            Py_DECREF(arg);
            continue;
        }

        zz_err ret = zz_lcm(MPZ_Z(res), MPZ_Z(arg), MPZ_Z(res));

        if (ret) {
            /* LCOV_EXCL_START */
            Py_DECREF(res);
            Py_DECREF(arg);
            if (ret == ZZ_BUF) {
                PyErr_SetString(PyExc_OverflowError,
                                "too many digits in integer");
                return NULL;
            }
            return PyErr_NoMemory();
            /* LCOV_EXCL_STOP */
        }
        Py_DECREF(arg);
    }
    return (PyObject *)res;
end:
    Py_DECREF(res);
    return NULL;
}

Py_LOCAL(PyObject *)
gmp_isqrt(PyObject *Py_UNUSED(module), PyObject *n)
{
    MPZ_Object *u, *root = MPZ_new();

    if (!root) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    CHECK_OP_INT(u, n);

    zz_err ret = zz_sqrtrem(MPZ_Z(u), MPZ_Z(root), NULL);

    Py_DECREF(u);
    if (ret == ZZ_OK) {
        return (PyObject *)root;
    }
    if (ret == ZZ_VAL) {
        PyErr_SetString(PyExc_ValueError,
                        "isqrt() argument must be nonnegative");
    }
    else {
        PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
end:
    Py_DECREF(root);
    return NULL;
}

Py_LOCAL(PyObject *)
gmp_isqrt_rem(PyObject *Py_UNUSED(module), PyObject *n)
{
    MPZ_Object *u, *root = MPZ_new(), *rem = MPZ_new();
    PyObject *tup = NULL;

    if (!root || !rem) {
        /* LCOV_EXCL_START */
        Py_XDECREF((PyObject *)root);
        Py_XDECREF((PyObject *)rem);
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    CHECK_OP_INT(u, n);

    zz_err ret = zz_sqrtrem(MPZ_Z(u), MPZ_Z(root), MPZ_Z(rem));

    Py_DECREF(u);
    if (ret == ZZ_OK) {
        tup = PyTuple_Pack(2, root, rem);
    }
    else if (ret == ZZ_VAL) {
        PyErr_SetString(PyExc_ValueError,
                        "isqrt() argument must be nonnegative");
    }
    else {
        PyErr_NoMemory(); /* LCOV_EXCL_LINE */
    }
end:
    Py_DECREF(root);
    Py_DECREF(rem);
    return tup;
}

Py_LOCAL(PyObject *)
gmp_fac(PyObject *Py_UNUSED(module), PyObject *n)
{
    MPZ_Object *u, *res = MPZ_new();

    if (!res) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    CHECK_OP_INT(u, n);
    if (zz_isneg(MPZ_Z(u))) {
        PyErr_SetString(PyExc_ValueError,
                        "fac() not defined for negative values");
        goto err;
    }

    uint64_t x;

    if (zz_get(MPZ_Z(u), &x)) {
overflow:
        PyErr_Format(PyExc_OverflowError,
                     "fac() argument should not exceed %ld",
                     ULONG_MAX);
        goto err;
    }
    Py_DECREF((PyObject *)u);

    zz_err ret = zz_fac((zz_digit_t)x, MPZ_Z(res));

    if (ret) {
        /* LCOV_EXCL_START */
        if (ret == ZZ_BUF) {
            goto overflow;
        }
        PyErr_NoMemory();
        goto err;
        /* LCOV_EXCL_STOP */
    }
    return (PyObject *)res;
err:
end:
    Py_DECREF(res);
    return NULL;
}

Py_LOCAL(PyObject *)
gmp_comb(PyObject *Py_UNUSED(module), PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "two arguments required");
        return NULL;
    }

    MPZ_Object *u, *v, *res = MPZ_new();

    if (!res) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    CHECK_OP_INT(u, args[0]);
    CHECK_OP_INT(v, args[1]);
    if (zz_isneg(MPZ_Z(u)) || zz_isneg(MPZ_Z(v))) {
        PyErr_SetString(PyExc_ValueError,
                        "comb() not defined for negative values");
        goto err;
    }

    uint64_t n, k;

    if (zz_get(MPZ_Z(u), &n) || zz_get(MPZ_Z(v), &k)) {
overflow:
        PyErr_Format(PyExc_OverflowError,
                     "comb() arguments should not exceed %ld",
                     ULONG_MAX);
        goto err;
    }
    Py_DECREF((PyObject *)u);
    Py_DECREF((PyObject *)v);

    zz_err ret = zz_bin(n, k, MPZ_Z(res));

    if (ret) {
        /* LCOV_EXCL_START */
        if (ret == ZZ_BUF) {
            goto overflow;
        }
        PyErr_NoMemory();
        goto err;
        /* LCOV_EXCL_STOP */
    }
    return (PyObject *)res;
err:
end:
    Py_DECREF(res);
    return NULL;
}

Py_LOCAL(PyObject *)
gmp_perm(PyObject *module, PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs > 2 || nargs < 1) {
        PyErr_SetString(PyExc_TypeError, "one or two arguments required");
        return NULL;
    }
    if (nargs == 1) {
        return gmp_fac(module, args[0]);
    }

    MPZ_Object *u, *v, *res = MPZ_new();

    if (!res) {
        return NULL; /* LCOV_EXCL_LINE */
    }
    CHECK_OP_INT(u, args[0]);
    CHECK_OP_INT(v, args[1]);
    if (zz_isneg(MPZ_Z(u)) || zz_isneg(MPZ_Z(v))) {
        PyErr_SetString(PyExc_ValueError,
                        "perm() not defined for negative values");
        goto err;
    }

    uint64_t n, k;

    if (zz_get(MPZ_Z(u), &n) || zz_get(MPZ_Z(v), &k)) {
overflow:
        PyErr_Format(PyExc_OverflowError,
                     "perm() arguments should not exceed %ld",
                     ULONG_MAX);
        goto err;
    }
    Py_DECREF((PyObject *)u);
    Py_DECREF((PyObject *)v);
    if (k > n) {
        return (PyObject *)res;
    }

    MPZ_Object *den = MPZ_new();

    if (!den) {
        /* LCOV_EXCL_START */
        PyErr_NoMemory();
        goto err;
        /* LCOV_EXCL_STOP */
    }

    zz_err ret = zz_fac((zz_digit_t)n, MPZ_Z(res));

    if (ret || zz_fac((zz_digit_t)(n - k), MPZ_Z(den))
        || zz_quo(MPZ_Z(res), MPZ_Z(den), MPZ_Z(res)))
    {
        /* LCOV_EXCL_START */
        Py_DECREF(den);
        if (ret == ZZ_BUF) {
            goto overflow;
        }
        PyErr_NoMemory();
        goto err;
        /* LCOV_EXCL_STOP */
    }
    Py_DECREF(den);
    return (PyObject *)res;
err:
end:
    Py_DECREF(res);
    return NULL;
}

Py_LOCAL(zz_rnd)
get_round_mode(PyObject *rndstr)
{
    if (!PyUnicode_Check(rndstr)) {
invalid:
        PyErr_SetString(PyExc_ValueError, "invalid rounding mode specified");
        return (zz_rnd)-1;
    }

    Py_UCS4 rndchr = PyUnicode_ReadChar(rndstr, 0);
    zz_rnd rnd = ZZ_RNDN;

    assert(rndchr != -1);
    switch (rndchr) {
        case (Py_UCS4)'f':
            rnd = ZZ_RNDD;
            break;
        case (Py_UCS4)'c':
            rnd = ZZ_RNDU;
            break;
        case (Py_UCS4)'d':
            rnd = ZZ_RNDZ;
            break;
        case (Py_UCS4)'u':
            rnd = ZZ_RNDA;
            break;
        case (Py_UCS4)'n':
            rnd = ZZ_RNDN;
            break;
        default:
            goto invalid;
    }
    return rnd;
}

Py_LOCAL(PyObject *)
gmp__mpmath_normalize(PyObject *Py_UNUSED(module), PyObject *const *args,
                      Py_ssize_t nargs)
{
    if (nargs != 6) {
        PyErr_SetString(PyExc_TypeError, "6 arguments required");
        return NULL;
    }

    long sign = PyLong_AsLong(args[0]);
    bool negative = (bool)sign;
    zz_bitcnt_t bc = PyLong_AsUnsignedLongLong(args[3]);
    zz_bitcnt_t prec = PyLong_AsUnsignedLongLong(args[4]);
    PyObject *rndstr = args[5];
    zz_rnd rnd = get_round_mode(rndstr);

    if (sign == -1 || bc == (zz_bitcnt_t)(-1) || prec == (zz_bitcnt_t)(-1)
        || !MPZ_Check(args[1]) || !PyLong_Check(args[2]))
    {
        PyErr_SetString(PyExc_TypeError,
                        ("arguments long, MPZ_Object*, PyObject*, "
                         "long, long, char needed"));
        return NULL;
    }
    if (rnd == -1) {
        return NULL;
    }

    MPZ_Object *man = (MPZ_Object *)plus(args[1]);
    MPZ_Object *exp = MPZ_from_int(args[2]);
    zz_err ret = ZZ_OK;

    if (!exp || !man || (ret = zz_mpmath_normalize(prec, rnd, &negative,
                                                   MPZ_Z(man), MPZ_Z(exp), &bc)))
    {
        /* LCOV_EXCL_START */
        Py_XDECREF((PyObject *)man);
        Py_XDECREF((PyObject *)exp);
        if (ret == ZZ_BUF) {
            PyErr_SetString(PyExc_OverflowError,
                            "too many digits in integer");
            return NULL;
        }
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }

    PyObject *iexp = MPZ_to_int(exp);

    Py_DECREF(exp);
    if (!iexp) {
        /* LCOV_EXCL_START */
        Py_DECREF(man);
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    return Py_BuildValue("(bNNK)", negative, man, iexp, bc);
}

Py_LOCAL(PyObject *)
gmp__mpmath_create(PyObject *Py_UNUSED(module), PyObject *const *args,
                   Py_ssize_t nargs)
{
    if (nargs < 2 || nargs > 4) {
        PyErr_Format(PyExc_TypeError,
                     "_mpmath_create() takes from 2 to 4 arguments");
        return NULL;
    }

    MPZ_Object *man;

    if (MPZ_Check(args[0])) {
        man = (MPZ_Object *)plus(args[0]);
    }
    else if (PyLong_Check(args[0])) {
        man = MPZ_from_int(args[0]);
        if (!man) {
            return NULL; /* LCOV_EXCL_LINE */
        }
    }
    else {
        PyErr_Format(PyExc_TypeError, "_mpmath_create() expects an integer");
        return NULL;
    }
    if (!PyLong_Check(args[1])) {
        Py_DECREF(man);
        PyErr_Format(PyExc_TypeError,
                     "_mpmath_create() expects an integer exp");
        return NULL;
    }

    bool negative = zz_isneg(MPZ_Z(man));
    zz_bitcnt_t bc = zz_bitlen(MPZ_Z(man));
    zz_bitcnt_t prec = 0;
    zz_rnd rnd = ZZ_RNDZ;

    if (negative) {
        (void)zz_abs(MPZ_Z(man), MPZ_Z(man));
    }
    if (nargs > 2) {
        prec = PyLong_AsUnsignedLongLong(args[2]);
        if (prec == (zz_bitcnt_t)(-1) && PyErr_Occurred()) {
            Py_DECREF(man);
            PyErr_SetString(PyExc_TypeError, "bad prec argument");
            return NULL;
        }
    }
    if (nargs > 3) {
        rnd = get_round_mode(args[3]);

        if (rnd == -1) {
            Py_DECREF(man);
            return NULL;
        }
    }
    if (!prec) {
        prec = bc;
    }

    MPZ_Object *exp = MPZ_from_int(args[1]);
    zz_err ret = ZZ_OK;

    if (!exp || (ret = zz_mpmath_normalize(prec, rnd, &negative,
                                           MPZ_Z(man), MPZ_Z(exp), &bc)))
    {
        /* LCOV_EXCL_START */
        Py_DECREF(man);
        Py_XDECREF((PyObject *)exp);
        if (ret == ZZ_BUF) {
            PyErr_SetString(PyExc_OverflowError,
                            "too many digits in integer");
            return NULL;
        }
        return PyErr_NoMemory();
        /* LCOV_EXCL_STOP */
    }

    PyObject *iexp = MPZ_to_int(exp);

    Py_DECREF(exp);
    if (!iexp) {
        /* LCOV_EXCL_START */
        Py_DECREF(man);
        return NULL;
        /* LCOV_EXCL_STOP */
    }
    return Py_BuildValue("(bNNK)", negative, man, iexp, bc);
}

static PyMethodDef gmp_functions[] = {
    {"gcd", (PyCFunction)gmp_gcd, METH_FASTCALL,
     ("gcd($module, /, *integers)\n--\n\n"
      "Greatest Common Divisor.")},
    {"gcdext", (PyCFunction)gmp_gcdext, METH_FASTCALL,
     ("gcdext($module, n, k, /)\n--\n\n"
      "Compute extended GCD.")},
    {"lcm", (PyCFunction)gmp_lcm, METH_FASTCALL,
     ("lcm($module, /, *integers)\n--\n\n"
      "Least Common Multiple.")},
    {"isqrt", gmp_isqrt, METH_O,
     ("isqrt($module, n, /)\n--\n\n"
      "Return the integer part of the square root of n.")},
    {"isqrt_rem", gmp_isqrt_rem, METH_O,
     ("isqrt_rem($module, n, /)\n--\n\n"
      "Return a 2-element tuple (s,t) such that s=isqrt(n) and t=n-s*s.")},
    {"factorial", gmp_fac, METH_O,
     ("factorial($module, n, /)\n--\n\n"
      "Find n!.")},
    {"comb", (PyCFunction)gmp_comb, METH_FASTCALL,
     ("comb($module, n, k, /)\n--\n\nNumber of ways to choose k"
      " items from n items without repetition and order.\n\n"
      "Also called the binomial coefficient.")},
    {"perm", (PyCFunction)gmp_perm, METH_FASTCALL,
     ("perm($module, n, k=None, /)\n--\n\nNumber of ways to choose k"
      " items from n items without repetition and with order.")},
    {"_mpmath_normalize", (PyCFunction)gmp__mpmath_normalize, METH_FASTCALL,
     ("_mpmath_normalize($module, sign, man, exp, bc, prec, rnd, /)\n--\n\n"
      "Helper function for mpmath.")},
    {"_mpmath_create", (PyCFunction)gmp__mpmath_create, METH_FASTCALL,
     ("_mpmath_create($module, man, exp, prec=0, rnd='d', /)\n--\n\n"
      "Helper function for mpmath.")},
    {NULL} /* sentinel */
};

PyDoc_STRVAR(mpz_info__doc__,
             "gmp.mpz_info\n\n\
A named tuple that holds information about mpz type.\n\
The attributes are read only.");

static PyStructSequence_Field mpz_info_fields[] = {
    {"bits_per_digit", "The size of a digit in bits."},
    {"sizeof_digit",
     "The size in bytes of the C type used to represent a digit."},
    {"bitcnt_max", "The maximal count of bits in an integer."},
    {NULL}};

static PyStructSequence_Desc mpz_info_desc = {
    "gmp.mpz_info", mpz_info__doc__, mpz_info_fields, 3};

Py_LOCAL(int)
gmp_exec(PyObject *module)
{
    if (zz_setup(PyMem_Malloc, PyMem_Realloc, PyMem_Free)) {
        return -1; /* LCOV_EXCL_LINE */
    }
    if (PyModule_AddType(module, &MPZ_Type) < 0) {
        return -1; /* LCOV_EXCL_LINE */
    }

    PyTypeObject *MPZ_InfoType = PyStructSequence_NewType(&mpz_info_desc);

    if (!MPZ_InfoType) {
        return -1; /* LCOV_EXCL_LINE */
    }

    PyObject *mpz_info = PyStructSequence_New(MPZ_InfoType);
    const zz_layout *layout = zz_get_layout();

    bits_per_digit = layout->bits_per_digit;
    Py_DECREF(MPZ_InfoType);
    if (mpz_info == NULL) {
        return -1; /* LCOV_EXCL_LINE */
    }
    PyStructSequence_SetItem(mpz_info, 0, PyLong_FromLong(bits_per_digit));
    PyStructSequence_SetItem(mpz_info, 1, PyLong_FromLong(layout->digit_size));
    PyStructSequence_SetItem(mpz_info, 2,
                             PyLong_FromUInt64(zz_get_bitcnt_max()));
    if (PyErr_Occurred()) {
        /* LCOV_EXCL_START */
fail1:
        Py_DECREF(mpz_info);
        return -1;
        /* LCOV_EXCL_STOP */
    }
    if (PyModule_AddObject(module, "mpz_info", mpz_info) < 0) {
        goto fail1; /* LCOV_EXCL_LINE */
    }
    if (PyModule_AddStringConstant(module, "_zz_version",
                                   zz_get_version()) < 0)
    {
        goto fail1; /* LCOV_EXCL_LINE */
    }

    PyObject *ns = PyDict_New();

    if (!ns) {
        goto fail1; /* LCOV_EXCL_LINE */
    }
    if (PyDict_SetItemString(ns, "gmp", module) < 0) {
        /* LCOV_EXCL_START */
        Py_DECREF(mpz_info);
        Py_DECREF(ns);
        return -1;
        /* LCOV_EXCL_STOP */
    }

    const char *str = ("import numbers, importlib.metadata as imp\n"
                       "numbers.Integral.register(gmp.mpz)\n"
                       "gmp.fac = gmp.factorial\n"
                       "gmp.__all__ = ['comb', 'factorial', 'gcd', 'isqrt',\n"
                       "               'lcm', 'mpz', 'perm', 'mpz_info']\n"
                       "gmp.__version__ = imp.version('python-gmp')\n");
    PyObject *codeobj = Py_CompileString(str, "<file>", Py_file_input);
    PyObject *res;

    if (!codeobj) {
        goto fail1; /* LCOV_EXCL_LINE */
    }
    res = PyEval_EvalCode(codeobj, ns, NULL);
    Py_DECREF(codeobj);
    if (!res) {
        goto fail1; /* LCOV_EXCL_LINE */
    }
    Py_DECREF(res);

    PyObject *sys_mod = PyImport_ImportModuleLevel("sys", NULL, NULL, NULL, 0);

    if (!sys_mod || PyDict_SetItemString(ns, "sys", sys_mod) < 0) {
        /* LCOV_EXCL_START */
        Py_DECREF(ns);
        goto fail1;
        /* LCOV_EXCL_STOP */
    }
    codeobj = Py_CompileString("sys.hash_info.modulus", "<string>",
                               Py_eval_input);
    if (!codeobj || !(res = PyEval_EvalCode(codeobj, ns, NULL))) {
        /* LCOV_EXCL_START */
        Py_XDECREF(codeobj);
        Py_DECREF(ns);
        goto fail1;
        /* LCOV_EXCL_STOP */
    }
    Py_DECREF(codeobj);
    Py_DECREF(sys_mod);
    Py_DECREF(ns);
    pyhash_modulus = (Py_hash_t)PyLong_AsSsize_t(res);
    Py_DECREF(res);
    if (pyhash_modulus == -1) {
        goto fail1; /* LCOV_EXCL_LINE */
    }
    return 0;
}

static PyModuleDef_Slot gmp_slots[] = {
    {Py_mod_exec, gmp_exec},
#if PY_VERSION_HEX >= 0x030C0000
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
#endif
#if PY_VERSION_HEX >= 0x030D0000
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
#endif
    {0, NULL}};

static struct PyModuleDef gmp_module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "gmp",
    .m_doc = "Bindings to the GNU GMP for Python, providing int-compatible\n\
integer type and functions as in the math.integer submodule.\n\n\
This module has no integer string conversion length limitation.",
    .m_size = 0,
    .m_methods = gmp_functions,
    .m_slots = gmp_slots,
};

PyMODINIT_FUNC
PyInit_gmp(void)
{
    return PyModuleDef_Init(&gmp_module);
}
