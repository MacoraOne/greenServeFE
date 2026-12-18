#include "module.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * gsnum — numerical computing module for greenServeFE.
 *
 * Design goals:
 * - Keep the existing gsnum API backwards compatible.
 * - Work with arbitrary-length greenServeFE arrays (memory permitting).
 * - Support nested rectangular arrays for basic N-dimensional shape/reshape,
 *   elementwise arithmetic, reductions, and 1-D/2-D linear algebra.
 * - Return null for invalid argument shapes/types instead of crashing the VM.
 *
 * This is a native numerical toolkit, not a claim of full NumPy compatibility.
 * Values are currently represented by the VM's double-precision V_NUMBER type.
 */

static const GSNativeAPI *api;

#define GSNUM_MAX_RANK 16

typedef struct {
    double *data;
    size_t count;
    size_t capacity;
    size_t shape[GSNUM_MAX_RANK];
    size_t rank;
    int valid;
} GSNumBuffer;

static int number(GSValue value, double *out)
{
    if (value.type != V_NUMBER) return 0;
    *out = api->number_value(value);
    return 1;
}

static int is_array(GSValue value)
{
    return value.type == V_ARRAY;
}

static int checked_mul_size(size_t a, size_t b, size_t *out)
{
    if (a != 0 && b > SIZE_MAX / a) return 0;
    *out = a * b;
    return 1;
}

static int shape_count(const size_t *shape, size_t rank, size_t *out)
{
    size_t n = 1;
    for (size_t i = 0; i < rank; i++) {
        if (!checked_mul_size(n, shape[i], &n)) return 0;
    }
    *out = n;
    return 1;
}

static int buffer_append(GSNumBuffer *b, double value)
{
    if (b->count == b->capacity) {
        size_t next = b->capacity ? b->capacity * 2 : 32;
        if (next < b->capacity || next > SIZE_MAX / sizeof(double)) return 0;
        double *p = (double *)realloc(b->data, next * sizeof(double));
        if (!p) return 0;
        b->data = p;
        b->capacity = next;
    }
    b->data[b->count++] = value;
    return 1;
}

static int flatten_value(GSValue value, GSNumBuffer *b, size_t depth,
                         size_t *observed, int *shape_set)
{
    if (depth >= GSNUM_MAX_RANK) return 0;

    if (value.type != V_ARRAY) {
        double n;
        if (!number(value, &n)) return 0;
        return buffer_append(b, n);
    }

    size_t count = api->array_count(value);
    if (!shape_set[depth]) {
        observed[depth] = count;
        shape_set[depth] = 1;
    } else if (observed[depth] != count) {
        return 0; /* ragged nested arrays are not rectangular tensors */
    }

    if (depth + 1 > b->rank) b->rank = depth + 1;
    for (size_t i = 0; i < count; i++) {
        GSValue item = api->array_get(value, i);
        int ok = flatten_value(item, b, depth + 1, observed, shape_set);
        api->release(item);
        if (!ok) return 0;
    }
    return 1;
}

static int read_tensor(GSValue value, GSNumBuffer *b)
{
    memset(b, 0, sizeof(*b));
    b->valid = 0;

    if (value.type == V_NUMBER) {
        double n = api->number_value(value);
        if (!buffer_append(b, n)) return 0;
        b->rank = 0;
        b->valid = 1;
        return 1;
    }
    if (!is_array(value)) return 0;

    size_t observed[GSNUM_MAX_RANK] = {0};
    int shape_set[GSNUM_MAX_RANK] = {0};
    if (!flatten_value(value, b, 0, observed, shape_set)) {
        free(b->data);
        memset(b, 0, sizeof(*b));
        return 0;
    }

    b->rank = 0;
    for (size_t i = 0; i < GSNUM_MAX_RANK && shape_set[i]; i++) {
        b->shape[b->rank++] = observed[i];
    }

    size_t expected = 0;
    if (!shape_count(b->shape, b->rank, &expected) || expected != b->count) {
        free(b->data);
        memset(b, 0, sizeof(*b));
        return 0;
    }
    b->valid = 1;
    return 1;
}

static void free_tensor(GSNumBuffer *b)
{
    free(b->data);
    memset(b, 0, sizeof(*b));
}

static GSValue make_nested(const double *data, const size_t *shape,
                           size_t rank, size_t depth, size_t *offset)
{
    if (depth == rank) return api->number(data[(*offset)++]);

    GSValue array = api->array();
    for (size_t i = 0; i < shape[depth]; i++) {
        GSValue child = make_nested(data, shape, rank, depth + 1, offset);
        api->array_push(&array, child);
    }
    return array;
}

static GSValue tensor_result(const double *data, const size_t *shape, size_t rank)
{
    if (rank == 0) return api->number(data[0]);
    size_t offset = 0;
    return make_nested(data, shape, rank, 0, &offset);
}

static GSValue tensor_shape(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b)) return api->null();

    GSValue out = api->array();
    for (size_t i = 0; i < b.rank; i++)
        api->array_push(&out, api->number((double)b.shape[i]));
    free_tensor(&b);
    return out;
}

static GSValue tensor_size(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b)) return api->null();
    double count = (double)b.count;
    free_tensor(&b);
    return api->number(count);
}

static GSValue tensor_ndim(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b)) return api->null();
    double rank = (double)b.rank;
    free_tensor(&b);
    return api->number(rank);
}

static GSValue reshape(GSValue *args, size_t argc)
{
    if (argc != 2 || args[1].type != V_ARRAY) return api->null();

    GSNumBuffer src = {0}, dims = {0};
    if (!read_tensor(args[0], &src) || !read_tensor(args[1], &dims)) {
        free_tensor(&src);
        free_tensor(&dims);
        return api->null();
    }

    if (dims.rank != 1 || dims.count == 0 || dims.count > GSNUM_MAX_RANK) {
        free_tensor(&src);
        free_tensor(&dims);
        return api->null();
    }

    size_t shape[GSNUM_MAX_RANK];
    size_t inferred = SIZE_MAX;
    size_t known = 1;
    for (size_t i = 0; i < dims.count; i++) {
        double d = dims.data[i];
        if (!isfinite(d) || floor(d) != d || d < -1 || d > (double)SIZE_MAX) {
            free_tensor(&src);
            free_tensor(&dims);
            return api->null();
        }
        if (d == -1) {
            if (inferred != SIZE_MAX) {
                free_tensor(&src);
                free_tensor(&dims);
                return api->null();
            }
            inferred = i;
            shape[i] = 1;
        } else {
            shape[i] = (size_t)d;
            if (!checked_mul_size(known, shape[i], &known)) {
                free_tensor(&src);
                free_tensor(&dims);
                return api->null();
            }
        }
    }

    if (inferred != SIZE_MAX) {
        if (known == 0 || src.count % known != 0) {
            free_tensor(&src);
            free_tensor(&dims);
            return api->null();
        }
        shape[inferred] = src.count / known;
    }

    size_t target = 0;
    if (!shape_count(shape, dims.count, &target) || target != src.count) {
        free_tensor(&src);
        free_tensor(&dims);
        return api->null();
    }

    GSValue out = tensor_result(src.data, shape, dims.count);
    free_tensor(&src);
    free_tensor(&dims);
    return out;
}

static GSValue create_filled(GSValue *args, size_t argc, double fill)
{
    if (argc != 1 || args[0].type != V_ARRAY) return api->null();
    GSNumBuffer dims;
    if (!read_tensor(args[0], &dims)) return api->null();

    if (dims.rank != 1 || dims.count == 0 || dims.count > GSNUM_MAX_RANK) {
        free_tensor(&dims);
        return api->null();
    }

    size_t shape[GSNUM_MAX_RANK];
    for (size_t i = 0; i < dims.count; i++) {
        double d = dims.data[i];
        if (!isfinite(d) || floor(d) != d || d < 0 || d > (double)SIZE_MAX) {
            free_tensor(&dims);
            return api->null();
        }
        shape[i] = (size_t)d;
    }

    size_t count = 0;
    if (!shape_count(shape, dims.count, &count) ||
        count > SIZE_MAX / sizeof(double)) {
        free_tensor(&dims);
        return api->null();
    }

    double *values = count ? (double *)malloc(count * sizeof(double)) : NULL;
    if (count && !values) {
        free_tensor(&dims);
        return api->null();
    }
    for (size_t i = 0; i < count; i++) values[i] = fill;

    GSValue out = tensor_result(values, shape, dims.count);
    free(values);
    free_tensor(&dims);
    return out;
}

static GSValue zeros(GSValue *args, size_t argc) { return create_filled(args, argc, 0.0); }
static GSValue ones(GSValue *args, size_t argc) { return create_filled(args, argc, 1.0); }

static GSValue full(GSValue *args, size_t argc)
{
    double fill;
    if (argc != 2 || !number(args[1], &fill)) return api->null();
    GSValue dims = api->copy(args[0]);
    GSValue tmp[1] = { dims };
    GSValue out = create_filled(tmp, 1, fill);
    api->release(dims);
    return out;
}

static GSValue eye(GSValue *args, size_t argc)
{
    double dn, dm;
    if ((argc != 1 && argc != 2) || !number(args[0], &dn)) return api->null();
    dm = dn;
    if (argc == 2 && !number(args[1], &dm)) return api->null();
    if (!isfinite(dn) || !isfinite(dm) || floor(dn) != dn || floor(dm) != dm ||
        dn < 0 || dm < 0 || dn > (double)SIZE_MAX || dm > (double)SIZE_MAX)
        return api->null();

    size_t rows = (size_t)dn, cols = (size_t)dm, count;
    if (!checked_mul_size(rows, cols, &count) || count > SIZE_MAX / sizeof(double))
        return api->null();

    double *values = count ? (double *)calloc(count, sizeof(double)) : NULL;
    if (count && !values) return api->null();
    size_t n = rows < cols ? rows : cols;
    for (size_t i = 0; i < n; i++) values[i * cols + i] = 1.0;
    size_t shape[2] = { rows, cols };
    GSValue out = tensor_result(values, shape, 2);
    free(values);
    return out;
}

static GSValue arange(GSValue *args, size_t argc)
{
    double start, stop, step;
    if (argc == 1) {
        if (!number(args[0], &stop)) return api->null();
        start = 0; step = 1;
    } else if (argc == 2) {
        if (!number(args[0], &start) || !number(args[1], &stop)) return api->null();
        step = 1;
    } else if (argc == 3) {
        if (!number(args[0], &start) || !number(args[1], &stop) ||
            !number(args[2], &step)) return api->null();
    } else return api->null();

    if (!isfinite(start) || !isfinite(stop) || !isfinite(step) || step == 0)
        return api->null();

    double span = (stop - start) / step;
    if (!isfinite(span) || span <= 0) return api->array();
    double nd = ceil(span);
    if (nd > (double)(SIZE_MAX / sizeof(double))) return api->null();
    size_t n = (size_t)nd;
    double *values = n ? (double *)malloc(n * sizeof(double)) : NULL;
    if (n && !values) return api->null();
    for (size_t i = 0; i < n; i++) values[i] = start + (double)i * step;
    size_t shape[1] = { n };
    GSValue out = tensor_result(values, shape, 1);
    free(values);
    return out;
}

static GSValue linspace(GSValue *args, size_t argc)
{
    double start, stop, dn;
    if ((argc != 2 && argc != 3) || !number(args[0], &start) ||
        !number(args[1], &stop)) return api->null();
    dn = 50;
    if (argc == 3 && !number(args[2], &dn)) return api->null();
    if (!isfinite(start) || !isfinite(stop) || !isfinite(dn) ||
        floor(dn) != dn || dn < 0 || dn > (double)(SIZE_MAX / sizeof(double)))
        return api->null();

    size_t n = (size_t)dn;
    double *values = n ? (double *)malloc(n * sizeof(double)) : NULL;
    if (n && !values) return api->null();
    if (n == 1) values[0] = start;
    else for (size_t i = 0; i < n; i++)
        values[i] = start + (stop - start) * ((double)i / (double)(n - 1));

    size_t shape[1] = { n };
    GSValue out = tensor_result(values, shape, 1);
    free(values);
    return out;
}

static GSValue unary_math(GSValue *args, size_t argc, double (*fn)(double))
{
    if (argc != 1) return api->null();
    GSNumBuffer b = {0};
    if (!read_tensor(args[0], &b)) return api->null();
    for (size_t i = 0; i < b.count; i++) b.data[i] = fn(b.data[i]);
    GSValue out = tensor_result(b.data, b.shape, b.rank);
    free_tensor(&b);
    return out;
}

typedef enum { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_POW, OP_MIN, OP_MAX } GSNumOp;

/*
 * NumPy-style broadcasting: align dimensions from the right. Each aligned
 * dimension must match or one side must be 1. The resulting dimension is the
 * larger dimension (including zero-length dimensions).
 */
static int broadcast_shape(const GSNumBuffer *a, const GSNumBuffer *b,
                           size_t *shape, size_t *rank, size_t *count)
{
    size_t r = a->rank > b->rank ? a->rank : b->rank;
    if (r > GSNUM_MAX_RANK) return 0;

    for (size_t i = 0; i < r; i++) {
        size_t ad = 1, bd = 1;
        if (i >= r - a->rank) ad = a->shape[i - (r - a->rank)];
        if (i >= r - b->rank) bd = b->shape[i - (r - b->rank)];
        if (ad != bd && ad != 1 && bd != 1) return 0;
        shape[i] = ad > bd ? ad : bd;
        if (ad == 0 || bd == 0) {
            if (ad != bd && ad != 1 && bd != 1) return 0;
            shape[i] = 0;
        }
    }

    *rank = r;
    return shape_count(shape, r, count);
}

static size_t broadcast_source_offset(size_t out_index,
                                      const size_t *out_shape, size_t out_rank,
                                      const GSNumBuffer *src)
{
    size_t offset = 0;
    size_t src_stride = 1;
    for (size_t rev = 0; rev < src->rank; rev++) {
        size_t si = src->rank - 1 - rev;
        size_t oi = out_rank - 1 - rev;
        size_t dim = src->shape[si];
        size_t trailing = 1;
        for (size_t k = oi + 1; k < out_rank; k++)
            trailing *= out_shape[k];
        size_t coord = out_shape[oi] == 0 ? 0 : (out_index / trailing) % out_shape[oi];
        if (dim != 1) offset += coord * src_stride;
        src_stride *= dim;
    }
    return offset;
}

static GSValue elementwise(GSValue *args, size_t argc, GSNumOp op)
{
    if (argc != 2) return api->null();
    GSNumBuffer a = {0}, b = {0};
    if (!read_tensor(args[0], &a) || !read_tensor(args[1], &b)) {
        free_tensor(&a); free_tensor(&b); return api->null();
    }

    size_t shape[GSNUM_MAX_RANK] = {0}, rank = 0, n = 0;
    if (!broadcast_shape(&a, &b, shape, &rank, &n) ||
        n > SIZE_MAX / sizeof(double)) {
        free_tensor(&a); free_tensor(&b); return api->null();
    }

    double *values = n ? (double *)malloc(n * sizeof(double)) : NULL;
    if (n && !values) {
        free_tensor(&a); free_tensor(&b); return api->null();
    }

    for (size_t i = 0; i < n; i++) {
        double x = broadcast_source_offset(i, shape, rank, &a) < a.count
                 ? a.data[broadcast_source_offset(i, shape, rank, &a)] : 0.0;
        double y = broadcast_source_offset(i, shape, rank, &b) < b.count
                 ? b.data[broadcast_source_offset(i, shape, rank, &b)] : 0.0;
        switch (op) {
            case OP_ADD: values[i] = x + y; break;
            case OP_SUB: values[i] = x - y; break;
            case OP_MUL: values[i] = x * y; break;
            case OP_DIV:
                if (y == 0) {
                    free(values); free_tensor(&a); free_tensor(&b);
                    return api->null();
                }
                values[i] = x / y; break;
            case OP_POW: values[i] = pow(x, y); break;
            case OP_MIN: values[i] = x < y ? x : y; break;
            case OP_MAX: values[i] = x > y ? x : y; break;
        }
    }

    GSValue out = tensor_result(values, shape, rank);
    free(values); free_tensor(&a); free_tensor(&b);
    return out;
}

static GSValue add_scalar(GSValue *a, size_t n) { return elementwise(a, n, OP_ADD); }
static GSValue subtract_value(GSValue *a, size_t n) { return elementwise(a, n, OP_SUB); }
static GSValue multiply_value(GSValue *a, size_t n) { return elementwise(a, n, OP_MUL); }
static GSValue divide_value(GSValue *a, size_t n) { return elementwise(a, n, OP_DIV); }
static GSValue power_array(GSValue *a, size_t n) { return elementwise(a, n, OP_POW); }
static GSValue minimum_array(GSValue *a, size_t n) { return elementwise(a, n, OP_MIN); }
static GSValue maximum_array(GSValue *a, size_t n) { return elementwise(a, n, OP_MAX); }

static GSValue sum(GSValue *args, size_t argc)
{
    if (argc == 1 && args[0].type == V_ARRAY) {
        GSNumBuffer b = {0};
        if (!read_tensor(args[0], &b)) return api->null();
        double total = 0;
        for (size_t i = 0; i < b.count; i++) total += b.data[i];
        free_tensor(&b);
        return api->number(total);
    }
    double total = 0;
    for (size_t i = 0; i < argc; i++) {
        double x;
        if (!number(args[i], &x)) return api->null();
        total += x;
    }
    return api->number(total);
}

static GSValue product(GSValue *args, size_t argc)
{
    if (argc == 1 && args[0].type == V_ARRAY) {
        GSNumBuffer b = {0};
        if (!read_tensor(args[0], &b)) return api->null();
        double result = 1;
        for (size_t i = 0; i < b.count; i++) result *= b.data[i];
        free_tensor(&b);
        return api->number(result);
    }
    double result = 1;
    for (size_t i = 0; i < argc; i++) {
        double x;
        if (!number(args[i], &x)) return api->null();
        result *= x;
    }
    return api->number(result);
}

static GSValue reduce_minmax(GSValue *args, size_t argc, int want_max)
{
    if (argc == 1 && args[0].type == V_ARRAY) {
        GSNumBuffer b = {0};
        if (!read_tensor(args[0], &b) || b.count == 0) {
            free_tensor(&b); return api->null();
        }
        double v = b.data[0];
        for (size_t i = 1; i < b.count; i++)
            if (want_max ? b.data[i] > v : b.data[i] < v) v = b.data[i];
        free_tensor(&b);
        return api->number(v);
    }
    if (!argc) return api->null();
    double v;
    if (!number(args[0], &v)) return api->null();
    for (size_t i = 1; i < argc; i++) {
        double x;
        if (!number(args[i], &x)) return api->null();
        if (want_max ? x > v : x < v) v = x;
    }
    return api->number(v);
}
static GSValue min_value(GSValue *a, size_t n) { return reduce_minmax(a, n, 0); }
static GSValue max_value(GSValue *a, size_t n) { return reduce_minmax(a, n, 1); }

static GSValue mean(GSValue *args, size_t argc)
{
    if (argc == 1 && args[0].type == V_ARRAY) {
        GSNumBuffer b = {0};
        if (!read_tensor(args[0], &b) || b.count == 0) {
            free_tensor(&b); return api->null();
        }
        double total = 0;
        for (size_t i = 0; i < b.count; i++) total += b.data[i];
        double result = total / (double)b.count;
        free_tensor(&b);
        return api->number(result);
    }
    if (!argc) return api->null();
    double total = 0;
    for (size_t i = 0; i < argc; i++) {
        double x;
        if (!number(args[i], &x)) return api->null();
        total += x;
    }
    return api->number(total / (double)argc);
}

static int compare_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static GSValue median(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.count == 0) {
        free_tensor(&b); return api->null();
    }
    qsort(b.data, b.count, sizeof(double), compare_double);
    double result = b.count % 2 ? b.data[b.count / 2]
        : (b.data[b.count / 2 - 1] / 2.0 + b.data[b.count / 2] / 2.0);
    free_tensor(&b);
    return api->number(result);
}

static GSValue variance(GSValue *args, size_t argc, int sample)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) ||
        b.count <= (size_t)sample) {
        free_tensor(&b); return api->null();
    }
    double mean_value = 0;
    for (size_t i = 0; i < b.count; i++) mean_value += b.data[i];
    mean_value /= (double)b.count;
    double total = 0;
    for (size_t i = 0; i < b.count; i++) {
        double d = b.data[i] - mean_value;
        total += d * d;
    }
    double result = total / (double)(b.count - (size_t)sample);
    free_tensor(&b);
    return api->number(result);
}
static GSValue variance_pop(GSValue *a, size_t n) { return variance(a, n, 0); }
static GSValue variance_sample(GSValue *a, size_t n) { return variance(a, n, 1); }

static GSValue stddev(GSValue *args, size_t argc)
{
    GSValue v = variance_pop(args, argc);
    if (v.type != V_NUMBER) return v;
    double result = sqrt(api->number_value(v));
    api->release(v);
    return api->number(result);
}

static GSValue argminmax(GSValue *args, size_t argc, int want_max)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.count == 0) {
        free_tensor(&b); return api->null();
    }
    size_t best = 0;
    for (size_t i = 1; i < b.count; i++)
        if (want_max ? b.data[i] > b.data[best] : b.data[i] < b.data[best]) best = i;
    free_tensor(&b);
    return api->number((double)best);
}
static GSValue argmin_value(GSValue *a, size_t n) { return argminmax(a, n, 0); }
static GSValue argmax_value(GSValue *a, size_t n) { return argminmax(a, n, 1); }

static GSValue clamp_value(GSValue *args, size_t argc)
{
    double x, low, high;
    if (argc != 3 || !number(args[0], &x) || !number(args[1], &low) ||
        !number(args[2], &high) || low > high) return api->null();
    if (x < low) x = low;
    if (x > high) x = high;
    return api->number(x);
}

static GSValue clip_array(GSValue *args, size_t argc)
{
    if (argc != 3) return api->null();
    double low, high;
    if (!number(args[1], &low) || !number(args[2], &high) || low > high)
        return api->null();
    GSNumBuffer b = {0};
    if (!read_tensor(args[0], &b)) return api->null();
    for (size_t i = 0; i < b.count; i++) {
        if (b.data[i] < low) b.data[i] = low;
        if (b.data[i] > high) b.data[i] = high;
    }
    GSValue out = tensor_result(b.data, b.shape, b.rank);
    free_tensor(&b);
    return out;
}

static GSValue factorial(GSValue *args, size_t argc)
{
    if (argc != 1) return api->null();
    double value;
    if (!number(args[0], &value) || value < 0 || floor(value) != value || value > 170)
        return api->null();
    double result = 1;
    for (unsigned int i = 2; i <= (unsigned int)value; i++) result *= (double)i;
    return api->number(result);
}

static GSValue dot(GSValue *args, size_t argc)
{
    if (argc != 2) return api->null();
    GSNumBuffer a = {0}, b = {0};
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    if (!read_tensor(args[0], &a) || !read_tensor(args[1], &b)) {
        free_tensor(&a); free_tensor(&b); return api->null();
    }

    double result = 0;
    if (a.rank == 1 && b.rank == 1 && a.count == b.count) {
        for (size_t i = 0; i < a.count; i++) result += a.data[i] * b.data[i];
        free_tensor(&a); free_tensor(&b);
        return api->number(result);
    }

    if (a.rank == 2 && b.rank == 1 && a.shape[1] == b.count) {
        size_t rows = a.shape[0], cols = a.shape[1];
        double *outdata = rows ? (double *)calloc(rows, sizeof(double)) : NULL;
        if (rows && !outdata) { free_tensor(&a); free_tensor(&b); return api->null(); }
        for (size_t i = 0; i < rows; i++)
            for (size_t k = 0; k < cols; k++) outdata[i] += a.data[i * cols + k] * b.data[k];
        size_t shape[1] = { rows };
        GSValue out = tensor_result(outdata, shape, 1);
        free(outdata); free_tensor(&a); free_tensor(&b);
        return out;
    }

    free_tensor(&a); free_tensor(&b);
    return api->null();
}

static GSValue matmul(GSValue *args, size_t argc)
{
    if (argc != 2) return api->null();
    GSNumBuffer a = {0}, b = {0};
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    if (!read_tensor(args[0], &a) || !read_tensor(args[1], &b) ||
        a.rank != 2 || b.rank != 2 || a.shape[1] != b.shape[0]) {
        free_tensor(&a); free_tensor(&b); return api->null();
    }

    size_t rows = a.shape[0], inner = a.shape[1], cols = b.shape[1], count;
    if (!checked_mul_size(rows, cols, &count) || count > SIZE_MAX / sizeof(double)) {
        free_tensor(&a); free_tensor(&b); return api->null();
    }
    double *outdata = count ? (double *)calloc(count, sizeof(double)) : NULL;
    if (count && !outdata) { free_tensor(&a); free_tensor(&b); return api->null(); }

    /* i-k-j order reuses each left-hand value across a contiguous row. */
    for (size_t i = 0; i < rows; i++)
        for (size_t k = 0; k < inner; k++) {
            double x = a.data[i * inner + k];
            for (size_t j = 0; j < cols; j++)
                outdata[i * cols + j] += x * b.data[k * cols + j];
        }

    size_t shape[2] = { rows, cols };
    GSValue out = tensor_result(outdata, shape, 2);
    free(outdata); free_tensor(&a); free_tensor(&b);
    return out;
}

static GSValue transpose(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.rank != 2) {
        free_tensor(&b); return api->null();
    }
    size_t rows = b.shape[0], cols = b.shape[1], count = b.count;
    double *outdata = count ? (double *)malloc(count * sizeof(double)) : NULL;
    if (count && !outdata) { free_tensor(&b); return api->null(); }
    for (size_t i = 0; i < rows; i++)
        for (size_t j = 0; j < cols; j++)
            outdata[j * rows + i] = b.data[i * cols + j];
    size_t shape[2] = { cols, rows };
    GSValue out = tensor_result(outdata, shape, 2);
    free(outdata); free_tensor(&b);
    return out;
}

static GSValue norm(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b)) return api->null();
    double scale = 0, ssq = 1;
    for (size_t i = 0; i < b.count; i++) {
        double x = fabs(b.data[i]);
        if (x != 0) {
            if (scale < x) {
                double r = scale / x;
                ssq = 1 + ssq * r * r;
                scale = x;
            } else {
                double r = x / scale;
                ssq += r * r;
            }
        }
    }
    free_tensor(&b);
    return api->number(scale == 0 ? 0 : scale * sqrt(ssq));
}

static GSValue isfinite_value(GSValue *args, size_t argc)
{
    if (argc != 1) return api->null();
    GSNumBuffer b = {0};
    if (!read_tensor(args[0], &b)) return api->null();
    for (size_t i = 0; i < b.count; i++) b.data[i] = isfinite(b.data[i]) ? 1.0 : 0.0;
    GSValue out = tensor_result(b.data, b.shape, b.rank);
    free_tensor(&b);
    return out;
}

static GSValue round_value(GSValue *args, size_t argc) { return unary_math(args, argc, round); }
static GSValue abs_value(GSValue *args, size_t argc) { return unary_math(args, argc, fabs); }
static GSValue floor_value(GSValue *args, size_t argc) { return unary_math(args, argc, floor); }
static GSValue ceil_value(GSValue *args, size_t argc) { return unary_math(args, argc, ceil); }
static GSValue sqrt_value(GSValue *args, size_t argc) { return unary_math(args, argc, sqrt); }
static GSValue exp_value(GSValue *args, size_t argc) { return unary_math(args, argc, exp); }
static GSValue log_value(GSValue *args, size_t argc) { return unary_math(args, argc, log); }
static GSValue log10_value(GSValue *args, size_t argc) { return unary_math(args, argc, log10); }
static GSValue sin_value(GSValue *args, size_t argc) { return unary_math(args, argc, sin); }
static GSValue cos_value(GSValue *args, size_t argc) { return unary_math(args, argc, cos); }
static GSValue tan_value(GSValue *args, size_t argc) { return unary_math(args, argc, tan); }
static GSValue asin_value(GSValue *args, size_t argc) { return unary_math(args, argc, asin); }
static GSValue acos_value(GSValue *args, size_t argc) { return unary_math(args, argc, acos); }
static GSValue atan_value(GSValue *args, size_t argc) { return unary_math(args, argc, atan); }
static GSValue sinh_value(GSValue *args, size_t argc) { return unary_math(args, argc, sinh); }
static GSValue cosh_value(GSValue *args, size_t argc) { return unary_math(args, argc, cosh); }
static GSValue tanh_value(GSValue *args, size_t argc) { return unary_math(args, argc, tanh); }

static GSValue mod_value(GSValue *args, size_t argc)
{
    double a, b;
    if (argc != 2 || !number(args[0], &a) || !number(args[1], &b) || b == 0)
        return api->null();
    return api->number(fmod(a, b));
}

static GSValue hypot_value(GSValue *args, size_t argc)
{
    double a, b;
    if (argc != 2 || !number(args[0], &a) || !number(args[1], &b))
        return api->null();
    return api->number(hypot(a, b));
}

static GSValue atan2_value(GSValue *args, size_t argc)
{
    double a, b;
    if (argc != 2 || !number(args[0], &a) || !number(args[1], &b))
        return api->null();
    return api->number(atan2(a, b));
}

static GSValue log_base(GSValue *args, size_t argc)
{
    double x, base;
    if (argc != 2 || !number(args[0], &x) || !number(args[1], &base) ||
        x <= 0 || base <= 0 || base == 1) return api->null();
    return api->number(log(x) / log(base));
}

static GSValue percentile(GSValue *args, size_t argc)
{
    double q;
    GSNumBuffer b = {0};
    if (argc != 2 || !number(args[1], &q) || q < 0 || q > 100 ||
        !read_tensor(args[0], &b) || b.count == 0) {
        free_tensor(&b); return api->null();
    }
    qsort(b.data, b.count, sizeof(double), compare_double);
    double pos = (q / 100.0) * (double)(b.count - 1);
    size_t lo = (size_t)floor(pos), hi = (size_t)ceil(pos);
    double result = b.data[lo] + (b.data[hi] - b.data[lo]) * (pos - (double)lo);
    free_tensor(&b);
    return api->number(result);
}

static GSValue sum_axis0(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.rank != 2) {
        free_tensor(&b); return api->null();
    }
    size_t rows = b.shape[0], cols = b.shape[1];
    double *outdata = cols ? (double *)calloc(cols, sizeof(double)) : NULL;
    if (cols && !outdata) { free_tensor(&b); return api->null(); }
    for (size_t i = 0; i < rows; i++)
        for (size_t j = 0; j < cols; j++) outdata[j] += b.data[i * cols + j];
    size_t shape[1] = { cols };
    GSValue out = tensor_result(outdata, shape, 1);
    free(outdata); free_tensor(&b);
    return out;
}

static GSValue sum_axis1(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.rank != 2) {
        free_tensor(&b); return api->null();
    }
    size_t rows = b.shape[0], cols = b.shape[1];
    double *outdata = rows ? (double *)calloc(rows, sizeof(double)) : NULL;
    if (rows && !outdata) { free_tensor(&b); return api->null(); }
    for (size_t i = 0; i < rows; i++)
        for (size_t j = 0; j < cols; j++) outdata[i] += b.data[i * cols + j];
    size_t shape[1] = { rows };
    GSValue out = tensor_result(outdata, shape, 1);
    free(outdata); free_tensor(&b);
    return out;
}

static GSValue inverse_2x2(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.rank != 2 ||
        b.shape[0] != 2 || b.shape[1] != 2) {
        free_tensor(&b); return api->null();
    }
    double det = b.data[0] * b.data[3] - b.data[1] * b.data[2];
    if (det == 0 || !isfinite(det)) { free_tensor(&b); return api->null(); }
    double outdata[4] = { b.data[3] / det, -b.data[1] / det,
                         -b.data[2] / det, b.data[0] / det };
    size_t shape[2] = { 2, 2 };
    GSValue out = tensor_result(outdata, shape, 2);
    free_tensor(&b);
    return out;
}

static GSValue determinant_2x2(GSValue *args, size_t argc)
{
    GSNumBuffer b = {0};
    if (argc != 1 || !read_tensor(args[0], &b) || b.rank != 2 ||
        b.shape[0] != 2 || b.shape[1] != 2) {
        free_tensor(&b); return api->null();
    }
    double det = b.data[0] * b.data[3] - b.data[1] * b.data[2];
    free_tensor(&b);
    return api->number(det);
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api)
{
    api = native_api;
    GSValue module = api->object();

#define GSNUM_EXPORT(name, fn) api->object_set(&module, name, api->native(fn))

    /* Existing API: preserved. */
    GSNUM_EXPORT("sum", sum);
    GSNUM_EXPORT("product", product);
    GSNUM_EXPORT("min", min_value);
    GSNUM_EXPORT("max", max_value);
    GSNUM_EXPORT("average", mean);
    GSNUM_EXPORT("mean", mean);
    GSNUM_EXPORT("pow", power_array);
    GSNUM_EXPORT("sqrt", sqrt_value);
    GSNUM_EXPORT("abs", abs_value);
    GSNUM_EXPORT("floor", floor_value);
    GSNUM_EXPORT("ceil", ceil_value);
    GSNUM_EXPORT("round", round_value);
    GSNUM_EXPORT("sin", sin_value);
    GSNUM_EXPORT("cos", cos_value);
    GSNUM_EXPORT("tan", tan_value);
    GSNUM_EXPORT("mod", mod_value);
    GSNUM_EXPORT("clamp", clamp_value);
    GSNUM_EXPORT("factorial", factorial);

    /* Tensor construction and metadata. */
    GSNUM_EXPORT("arange", arange);
    GSNUM_EXPORT("linspace", linspace);
    GSNUM_EXPORT("zeros", zeros);
    GSNUM_EXPORT("ones", ones);
    GSNUM_EXPORT("full", full);
    GSNUM_EXPORT("eye", eye);
    GSNUM_EXPORT("shape", tensor_shape);
    GSNUM_EXPORT("size", tensor_size);
    GSNUM_EXPORT("ndim", tensor_ndim);
    GSNUM_EXPORT("reshape", reshape);

    /* Elementwise numerical operations. NumPy-style trailing-axis broadcasting supports scalars and compatible tensor shapes. */
    GSNUM_EXPORT("add", add_scalar);
    GSNUM_EXPORT("subtract", subtract_value);
    GSNUM_EXPORT("multiply", multiply_value);
    GSNUM_EXPORT("divide", divide_value);
    GSNUM_EXPORT("minimum", minimum_array);
    GSNUM_EXPORT("maximum", maximum_array);
    GSNUM_EXPORT("clip", clip_array);
    GSNUM_EXPORT("isfinite", isfinite_value);

    /* Statistics and reductions. */
    GSNUM_EXPORT("median", median);
    GSNUM_EXPORT("variance", variance_pop);
    GSNUM_EXPORT("sample_variance", variance_sample);
    GSNUM_EXPORT("std", stddev);
    GSNUM_EXPORT("argmin", argmin_value);
    GSNUM_EXPORT("argmax", argmax_value);
    GSNUM_EXPORT("percentile", percentile);
    GSNUM_EXPORT("sum_axis0", sum_axis0);
    GSNUM_EXPORT("sum_axis1", sum_axis1);
    GSNUM_EXPORT("norm", norm);

    /* Linear algebra. */
    GSNUM_EXPORT("dot", dot);
    GSNUM_EXPORT("matmul", matmul);
    GSNUM_EXPORT("transpose", transpose);
    GSNUM_EXPORT("inverse2", inverse_2x2);
    GSNUM_EXPORT("determinant2", determinant_2x2);

    /* Extended scalar/tensor math. */
    GSNUM_EXPORT("exp", exp_value);
    GSNUM_EXPORT("log", log_value);
    GSNUM_EXPORT("log10", log10_value);
    GSNUM_EXPORT("asin", asin_value);
    GSNUM_EXPORT("acos", acos_value);
    GSNUM_EXPORT("atan", atan_value);
    GSNUM_EXPORT("sinh", sinh_value);
    GSNUM_EXPORT("cosh", cosh_value);
    GSNUM_EXPORT("tanh", tanh_value);
    GSNUM_EXPORT("hypot", hypot_value);
    GSNUM_EXPORT("atan2", atan2_value);
    GSNUM_EXPORT("log_base", log_base);

#undef GSNUM_EXPORT
    return module;
}
