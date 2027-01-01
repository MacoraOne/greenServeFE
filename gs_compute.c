#define _POSIX_C_SOURCE 200809L
#include "module.h"

#include <math.h>
#include <float.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * gs_compute: practical everyday computation utilities for greenServeFE.
 * Pure C11 + libm; no network or external runtime dependency.
 *
 * APIs return null for invalid argument shapes, unsupported units, or
 * non-finite results. Numeric inputs must be VM numbers.
 */
static const GSNativeAPI *api;

/* Scratch allocations are owned by this module, never by the VM collector.
 * Store the matching deallocator beside each block so allocator selection
 * remains correct even if the active API pointer changes later. */
typedef union {
    max_align_t alignment;
    struct { void (*deallocate)(void *); } owner;
} GSComputeAllocationHeader;

static int compute_memory_api_ready(void) {
    if (!api || api->memory.abi_version != GSFE_MEMORY_API_VERSION) return 0;
    if (api->memory.struct_size <
        offsetof(GSMemoryAPI, deallocate) + sizeof(api->memory.deallocate)) return 0;
    return api->memory.allocate && api->memory.deallocate;
}

static void *compute_alloc(size_t size) {
    if (size > SIZE_MAX - sizeof(GSComputeAllocationHeader) - 1) return NULL;
    size_t total = sizeof(GSComputeAllocationHeader) + (size ? size : 1);
    void *(*allocate_fn)(size_t) = compute_memory_api_ready()
        ? api->memory.allocate : malloc;
    void (*deallocate_fn)(void *) = compute_memory_api_ready()
        ? api->memory.deallocate : free;
    GSComputeAllocationHeader *header =
        (GSComputeAllocationHeader *)allocate_fn(total);
    if (!header) return NULL;
    header->owner.deallocate = deallocate_fn;
    return (void *)(header + 1);
}

static void *compute_calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    size_t total = count * size;
    void *memory = compute_alloc(total);
    if (memory) memset(memory, 0, total ? total : 1);
    return memory;
}

static void compute_free(void *memory) {
    if (!memory) return;
    GSComputeAllocationHeader *header =
        ((GSComputeAllocationHeader *)memory) - 1;
    void (*deallocate_fn)(void *) = header->owner.deallocate;
    header->owner.deallocate = NULL;
    if (deallocate_fn) deallocate_fn(header);
}

static void compute_object_set(GSValue *object, const char *key, GSValue value) {
    api->object_set(object, key, value);
    api->release(value);
}

static void compute_array_push(GSValue *array, GSValue value) {
    api->array_push(array, value);
    api->release(value);
}

static void compute_add_native(GSValue *object, const char *name, GSNativeFn fn) {
    GSValue value = api->native(fn);
    api->object_set(object, name, value);
    api->release(value);
}

static int compute_core_api_ready(const GSNativeAPI *native_api) {
    return native_api && native_api->abi_version == GSFE_MODULE_ABI_VERSION &&
        native_api->null && native_api->number && native_api->string &&
        native_api->object && native_api->array && native_api->native &&
        native_api->copy && native_api->retain && native_api->release &&
        native_api->array_push && native_api->array_count && native_api->array_get &&
        native_api->object_set && native_api->cstring && native_api->number_value;
}


static int number_arg(GSValue *a, size_t n, size_t i, double *out) {
    if (i >= n || a[i].type != V_NUMBER) return 0;
    *out = api->number_value(a[i]);
    return isfinite(*out);
}

static GSValue num(double x) {
    return isfinite(x) ? api->number(x) : api->null();
}

static GSValue fn_percent(GSValue *a, size_t n) {
    double value, pct;
    if (n < 2 || !number_arg(a,n,0,&value) || !number_arg(a,n,1,&pct)) return api->null();
    return num(value * pct / 100.0);
}

static GSValue fn_percent_change(GSValue *a, size_t n) {
    double before, after;
    if (n < 2 || !number_arg(a,n,0,&before) || !number_arg(a,n,1,&after) || before == 0.0) return api->null();
    return num((after - before) / fabs(before) * 100.0);
}

static GSValue fn_discount(GSValue *a, size_t n) {
    double price, pct;
    if (n < 2 || !number_arg(a,n,0,&price) || !number_arg(a,n,1,&pct) || price < 0 || pct < 0 || pct > 100) return api->null();
    return num(price * (1.0 - pct / 100.0));
}

static GSValue fn_tax(GSValue *a, size_t n) {
    double price, pct;
    if (n < 2 || !number_arg(a,n,0,&price) || !number_arg(a,n,1,&pct) || price < 0 || pct < 0) return api->null();
    return num(price * (1.0 + pct / 100.0));
}

static GSValue fn_tip(GSValue *a, size_t n) {
    double bill, pct, people = 1.0;
    if (n < 2 || !number_arg(a,n,0,&bill) || !number_arg(a,n,1,&pct) ||
        (n >= 3 && !number_arg(a,n,2,&people)) || bill < 0 || pct < 0 || people < 1 || floor(people) != people) return api->null();
    GSValue out = api->object();
    double tip = bill * pct / 100.0;
    compute_object_set(&out, "tip", num(tip));
    compute_object_set(&out, "total", num(bill + tip));
    compute_object_set(&out, "per_person", num((bill + tip) / people));
    return out;
}

/* compound(principal, annual_rate_percent, years) uses annual compounding.
 * compound(principal, annual_rate_percent, periods_per_year, years) selects
 * the compounding frequency explicitly. The four-argument API is preserved. */
static GSValue fn_compound(GSValue *a, size_t n) {
    double principal, rate, periods = 1.0, years;
    if ((n != 3 && n != 4) ||
        !number_arg(a,n,0,&principal) || !number_arg(a,n,1,&rate) ||
        (n == 4 && !number_arg(a,n,2,&periods)) ||
        !number_arg(a,n,n == 3 ? 2 : 3,&years) ||
        principal < 0.0 || rate <= -100.0 || periods < 1.0 ||
        periods > 1000000.0 || floor(periods) != periods ||
        years < 0.0 || years > 100000.0) return api->null();

    double base = 1.0 + (rate / 100.0) / periods;
    double exponent = periods * years;
    if (!(base > 0.0) || !isfinite(exponent)) return api->null();
    /* exp/log1p is more accurate for small rates and avoids avoidable
       cancellation in (1 + rate)^n - style calculations. */
    double amount = principal * exp(exponent * log1p((rate / 100.0) / periods));
    return num(amount);
}

static GSValue fn_loan_payment(GSValue *a, size_t n) {
    double principal, annual_pct, months;
    if (n < 3 || !number_arg(a,n,0,&principal) || !number_arg(a,n,1,&annual_pct) ||
        !number_arg(a,n,2,&months) || principal < 0 || annual_pct < 0 ||
        months < 1 || months > 120000 || floor(months) != months) return api->null();
    double r = annual_pct / 1200.0;
    if (r == 0.0) return num(principal / months);
    double power = pow(1.0 + r, months);
    if (!isfinite(power) || power <= 1.0) return api->null();
    return num(principal * r * power / (power - 1.0));
}

static GSValue fn_clamp(GSValue *a, size_t n) {
    double x, lo, hi;
    if (n < 3 || !number_arg(a,n,0,&x) || !number_arg(a,n,1,&lo) || !number_arg(a,n,2,&hi)) return api->null();
    if (lo > hi) { double t = lo; lo = hi; hi = t; }
    return api->number(x < lo ? lo : (x > hi ? hi : x));
}

static GSValue fn_lerp(GSValue *a, size_t n) {
    double x, y, t;
    if (n < 3 || !number_arg(a,n,0,&x) || !number_arg(a,n,1,&y) || !number_arg(a,n,2,&t)) return api->null();
    return num(x + (y - x) * t);
}

static GSValue fn_map_range(GSValue *a, size_t n) {
    double x, in0, in1, out0, out1;
    if (n < 5 || !number_arg(a,n,0,&x) || !number_arg(a,n,1,&in0) ||
        !number_arg(a,n,2,&in1) || !number_arg(a,n,3,&out0) ||
        !number_arg(a,n,4,&out1) || in0 == in1) return api->null();
    return num(out0 + (x - in0) * (out1 - out0) / (in1 - in0));
}

static int compare_double(const void *pa, const void *pb) {
    double a = *(const double *)pa, b = *(const double *)pb;
    return (a > b) - (a < b);
}

static GSValue fn_stats(GSValue *a, size_t n) {
    if (n < 1 || a[0].type != V_ARRAY) return api->null();
    size_t count = api->array_count(a[0]);
    if (count == 0 || count > 1000000 || count > SIZE_MAX / sizeof(double)) return api->null();
    double *values = compute_alloc(count * sizeof(*values));
    if (!values) return api->null();
    double sum = 0.0, mean = 0.0, m2 = 0.0, minv = INFINITY, maxv = -INFINITY;
    for (size_t i = 0; i < count; ++i) {
        GSValue v = api->array_get(a[0], i);
        if (v.type != V_NUMBER) { compute_free(values); return api->null(); }
        double x = api->number_value(v);
        if (!isfinite(x)) { compute_free(values); return api->null(); }
        values[i] = x;
        sum += x;
        if (x < minv) minv = x;
        if (x > maxv) maxv = x;
        double delta = x - mean;
        mean += delta / (double)(i + 1);
        m2 += delta * (x - mean);
    }
    qsort(values, count, sizeof(*values), compare_double);
    double median = count % 2 ? values[count / 2] : values[count / 2 - 1] / 2.0 + values[count / 2] / 2.0;
    GSValue out = api->object();
    compute_object_set(&out, "count", api->number((double)count));
    compute_object_set(&out, "sum", num(sum));
    compute_object_set(&out, "mean", num(mean));
    compute_object_set(&out, "min", num(minv));
    compute_object_set(&out, "max", num(maxv));
    compute_object_set(&out, "median", num(median));
    compute_object_set(&out, "range", num(maxv - minv));
    compute_object_set(&out, "variance", num(m2 / (double)count));
    compute_object_set(&out, "stddev", num(sqrt(m2 / (double)count)));
    compute_free(values);
    return out;
}

static GSValue fn_sum(GSValue *a, size_t n) {
    if (n < 1 || a[0].type != V_ARRAY) return api->null();
    size_t count = api->array_count(a[0]);
    if (count > 1000000) return api->null();
    double total = 0.0;
    for (size_t i=0; i<count; ++i) {
        GSValue v=api->array_get(a[0],i);
        if (v.type != V_NUMBER) return api->null();
        total += api->number_value(v);
        if (!isfinite(total)) return api->null();
    }
    return api->number(total);
}

static GSValue fn_quadratic(GSValue *a, size_t n) {
    double aa, b, c;
    if (n < 3 || !number_arg(a,n,0,&aa) || !number_arg(a,n,1,&b) ||
        !number_arg(a,n,2,&c) || aa == 0.0) return api->null();
    double d = b*b - 4.0*aa*c;
    if (!isfinite(d) || d < 0.0) return api->null();
    double root = sqrt(d);
    GSValue out = api->array();
    compute_array_push(&out, num((-b - root)/(2.0*aa)));
    compute_array_push(&out, num((-b + root)/(2.0*aa)));
    return out;
}

static GSValue fn_convert(GSValue *a, size_t n) {
    double x;
    if (n < 3 || !number_arg(a,n,0,&x) || a[1].type != V_STRING || a[2].type != V_STRING) return api->null();
    const char *from = api->cstring(a[1]), *to = api->cstring(a[2]);
    if (!from || !to) return api->null();
    if (strcmp(from,to)==0) return api->number(x);

    /* Linear units are converted through a common base unit. */
    struct Unit { const char *name; const char *group; double factor; };
    static const struct Unit units[] = {
        {"m","length",1.0},{"km","length",1000.0},{"cm","length",0.01},{"mm","length",0.001},
        {"mi","length",1609.344},{"ft","length",0.3048},{"in","length",0.0254},{"yd","length",0.9144},
        {"kg","mass",1.0},{"g","mass",0.001},{"mg","mass",0.000001},{"lb","mass",0.45359237},{"oz","mass",0.028349523125},
        {"s","time",1.0},{"ms","time",0.001},{"min","time",60.0},{"h","time",3600.0},{"day","time",86400.0},
        {"B","data",1.0},{"KB","data",1000.0},{"MB","data",1000000.0},{"GB","data",1000000000.0},
        {"KiB","data",1024.0},{"MiB","data",1048576.0},{"GiB","data",1073741824.0}
    };
    const struct Unit *u=NULL,*v=NULL;
    for (size_t i=0;i<sizeof(units)/sizeof(units[0]);++i) {
        if (strcmp(units[i].name,from)==0) u=&units[i];
        if (strcmp(units[i].name,to)==0) v=&units[i];
    }
    if (u && v && strcmp(u->group,v->group)==0) return num(x*u->factor/v->factor);

    /* Temperature is converted through Celsius. */
    double celsius;
    if (strcmp(from,"C")==0) celsius=x;
    else if (strcmp(from,"F")==0) celsius=(x-32.0)*5.0/9.0;
    else if (strcmp(from,"K")==0) { if (x < 0.0) return api->null(); celsius=x-273.15; }
    else return api->null();
    if (strcmp(to,"C")==0) return num(celsius);
    if (strcmp(to,"F")==0) return num(celsius*9.0/5.0+32.0);
    if (strcmp(to,"K")==0) return celsius < -273.15 ? api->null() : num(celsius+273.15);
    return api->null();
}


/* -------------------------------------------------------------------------
 * Scientific computing extension.
 *
 * All public values remain ordinary greenServeFE numbers and arrays, so the
 * module works with the existing VM ABI. Algorithms validate shape and
 * finiteness before allocating outputs. Large operations have explicit
 * memory/element guards; matrix multiplication uses cache-friendly blocking.
 * ------------------------------------------------------------------------- */

#define GS_SCI_MAX_ELEMENTS ((size_t)10000000)
#define GS_SCI_BLOCK 32

static int array_numbers(GSValue value, double **out, size_t *count) {
    if (value.type != V_ARRAY) return 0;
    size_t n = api->array_count(value);
    if (n > GS_SCI_MAX_ELEMENTS || n > SIZE_MAX / sizeof(double)) return 0;
    double *p = n ? (double *)compute_alloc(n * sizeof(double)) : NULL;
    if (n && !p) return 0;
    for (size_t i = 0; i < n; ++i) {
        GSValue item = api->array_get(value, i);
        if (item.type != V_NUMBER) { compute_free(p); return 0; }
        p[i] = api->number_value(item);
        if (!isfinite(p[i])) { compute_free(p); return 0; }
    }
    *out = p; *count = n;
    return 1;
}

static GSValue number_array(const double *p, size_t n) {
    GSValue out = api->array();
    for (size_t i = 0; i < n; ++i) {
        if (!isfinite(p[i])) return api->null();
        compute_array_push(&out, api->number(p[i]));
    }
    return out;
}

static int matrix_read(GSValue value, double **data, size_t *rows, size_t *cols) {
    if (value.type != V_ARRAY) return 0;
    size_t r = api->array_count(value);
    if (!r || r > GS_SCI_MAX_ELEMENTS) return 0;
    GSValue first = api->array_get(value, 0);
    if (first.type != V_ARRAY) return 0;
    size_t c = api->array_count(first);
    if (!c || c > GS_SCI_MAX_ELEMENTS || r > GS_SCI_MAX_ELEMENTS / c) return 0;
    size_t total = r * c;
    if (total > SIZE_MAX / sizeof(double)) return 0;
    double *p = (double *)compute_alloc(total * sizeof(double));
    if (!p) return 0;
    for (size_t i = 0; i < r; ++i) {
        GSValue row = api->array_get(value, i);
        if (row.type != V_ARRAY || api->array_count(row) != c) { compute_free(p); return 0; }
        for (size_t j = 0; j < c; ++j) {
            GSValue cell = api->array_get(row, j);
            if (cell.type != V_NUMBER) { compute_free(p); return 0; }
            double x = api->number_value(cell);
            if (!isfinite(x)) { compute_free(p); return 0; }
            p[i*c+j] = x;
        }
    }
    *data = p; *rows = r; *cols = c;
    return 1;
}

static GSValue matrix_value(const double *p, size_t rows, size_t cols) {
    GSValue out = api->array();
    for (size_t i = 0; i < rows; ++i) {
        GSValue row = api->array();
        for (size_t j = 0; j < cols; ++j) {
            double x = p[i*cols+j];
            if (!isfinite(x)) return api->null();
            compute_array_push(&row, api->number(x));
        }
        compute_array_push(&out, row);
    }
    return out;
}

static GSValue fn_mean(GSValue *a, size_t n) {
    double *v = NULL; size_t count = 0;
    if (n < 1 || !array_numbers(a[0], &v, &count) || !count) return api->null();
    double mean = 0.0;
    for (size_t i=0; i<count; ++i) mean += (v[i] - mean) / (double)(i+1);
    compute_free(v); return num(mean);
}

static GSValue fn_variance(GSValue *a, size_t n) {
    double *v = NULL; size_t count = 0;
    if (n < 1 || !array_numbers(a[0], &v, &count) || !count) return api->null();
    double mean = 0.0, m2 = 0.0;
    for (size_t i=0; i<count; ++i) {
        double d = v[i] - mean;
        mean += d / (double)(i+1);
        m2 += d * (v[i] - mean);
    }
    compute_free(v); return num(m2 / (double)count);
}

static GSValue fn_dot(GSValue *a, size_t n) {
    double *x=NULL, *y=NULL; size_t nx=0, ny=0;
    if (n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || !nx) {
        compute_free(x); compute_free(y); return api->null();
    }
    double sum=0.0, correction=0.0;
    for (size_t i=0;i<nx;++i) {
        double term=x[i]*y[i]-correction, next=sum+term;
        correction=(next-sum)-term; sum=next;
    }
    compute_free(x); compute_free(y); return num(sum);
}

static GSValue fn_vector_add(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL; size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny) {
        compute_free(x);compute_free(y);return api->null();
    }
    for(size_t i=0;i<nx;++i)x[i]+=y[i];
    GSValue out=number_array(x,nx);compute_free(x);compute_free(y);return out;
}

static GSValue fn_vector_sub(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL; size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny) {
        compute_free(x);compute_free(y);return api->null();
    }
    for(size_t i=0;i<nx;++i)x[i]-=y[i];
    GSValue out=number_array(x,nx);compute_free(x);compute_free(y);return out;
}

static GSValue fn_vector_scale(GSValue *a, size_t n) {
    double *x=NULL, k; size_t nx=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !number_arg(a,n,1,&k)) {compute_free(x);return api->null();}
    for(size_t i=0;i<nx;++i)x[i]*=k;
    GSValue out=number_array(x,nx);compute_free(x);return out;
}

static GSValue fn_norm(GSValue *a, size_t n) {
    double *x=NULL; size_t nx=0;
    if(n<1 || !array_numbers(a[0],&x,&nx) || !nx) {compute_free(x);return api->null();}
    double scale=0.0, ssq=1.0;
    for(size_t i=0;i<nx;++i) {
        double z=fabs(x[i]);
        if(z!=0.0) { if(scale<z){double q=scale/z;ssq=1.0+ssq*q*q;scale=z;}
                     else {double q=z/scale;ssq+=q*q;} }
    }
    compute_free(x); return num(scale==0.0?0.0:scale*sqrt(ssq));
}

static GSValue fn_matrix_binary(GSValue *a, size_t n, int subtract) {
    double *x=NULL,*y=NULL; size_t xr=0,xc=0,yr=0,yc=0;
    if (n<2 || !matrix_read(a[0],&x,&xr,&xc) ||
        !matrix_read(a[1],&y,&yr,&yc) || xr!=yr || xc!=yc) {
        compute_free(x); compute_free(y); return api->null();
    }
    size_t count=xr*xc;
    for (size_t i=0;i<count;++i) x[i]=subtract ? x[i]-y[i] : x[i]+y[i];
    GSValue out=matrix_value(x,xr,xc);
    compute_free(x); compute_free(y); return out;
}
static GSValue fn_matrix_add(GSValue *a, size_t n) {
    return fn_matrix_binary(a,n,0);
}
static GSValue fn_matrix_sub(GSValue *a, size_t n) {
    return fn_matrix_binary(a,n,1);
}

/* Matrix-vector product: an r-by-c matrix multiplied by a c-element vector. */
static GSValue fn_matrix_vector(GSValue *a, size_t n) {
    double *m=NULL,*v=NULL; size_t r=0,c=0,nv=0;
    if (n<2 || !matrix_read(a[0],&m,&r,&c) ||
        !array_numbers(a[1],&v,&nv) || nv!=c) {
        compute_free(m); compute_free(v); return api->null();
    }
    double *out=(double*)compute_calloc(r,sizeof(double));
    if (!out) { compute_free(m); compute_free(v); return api->null(); }
    for (size_t i=0;i<r;++i) {
        double sum=0.0, correction=0.0;
        for (size_t j=0;j<c;++j) {
            double term=m[i*c+j]*v[j]-correction;
            double next=sum+term;
            correction=(next-sum)-term;
            sum=next;
        }
        out[i]=sum;
    }
    GSValue result=number_array(out,r);
    compute_free(m); compute_free(v); compute_free(out); return result;
}

/* Determinant by Gaussian elimination with partial pivoting.
 * A singular matrix has determinant zero; malformed input returns null. */
static GSValue fn_matrix_determinant(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0;
    if (n<1 || !matrix_read(a[0],&m,&r,&c) || r!=c) {
        compute_free(m); return api->null();
    }
    double det=1.0;
    int sign=1;
    for (size_t k=0;k<r;++k) {
        size_t pivot=k;
        double best=fabs(m[k*r+k]);
        for (size_t i=k+1;i<r;++i) {
            double candidate=fabs(m[i*r+k]);
            if (candidate>best) { best=candidate; pivot=i; }
        }
        if (best==0.0) { compute_free(m); return api->number(0.0); }
        if (pivot!=k) {
            for (size_t j=0;j<r;++j) {
                double t=m[k*r+j]; m[k*r+j]=m[pivot*r+j]; m[pivot*r+j]=t;
            }
            sign=-sign;
        }
        double diagonal=m[k*r+k];
        det*=diagonal;
        if (!isfinite(det)) { compute_free(m); return api->null(); }
        for (size_t i=k+1;i<r;++i) {
            double factor=m[i*r+k]/diagonal;
            for (size_t j=k+1;j<r;++j) m[i*r+j]-=factor*m[k*r+j];
        }
    }
    compute_free(m);
    return num(sign<0 ? -det : det);
}

/* Gauss-Jordan inverse with partial pivoting. Singular matrices return null. */
static GSValue fn_matrix_inverse(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0;
    if (n<1 || !matrix_read(a[0],&m,&r,&c) || r!=c ||
        r>GS_SCI_MAX_ELEMENTS/2 || r>SIZE_MAX/(2*r*sizeof(double))) {
        compute_free(m); return api->null();
    }
    size_t width=2*r, total=r*width;
    if (total>GS_SCI_MAX_ELEMENTS || total>SIZE_MAX/sizeof(double)) {
        compute_free(m); return api->null();
    }
    double *aug=(double*)compute_calloc(total,sizeof(double));
    double *scale=(double*)compute_calloc(r,sizeof(double));
    if (!aug || !scale) { compute_free(m); compute_free(aug); compute_free(scale); return api->null(); }
    for (size_t i=0;i<r;++i) {
        for (size_t j=0;j<r;++j) {
            aug[i*width+j]=m[i*r+j];
            if (fabs(m[i*r+j])>scale[i]) scale[i]=fabs(m[i*r+j]);
        }
        aug[i*width+r+i]=1.0;
    }
    compute_free(m);

    for (size_t k=0;k<r;++k) {
        size_t pivot=k; double best=-1.0;
        for (size_t i=k;i<r;++i) {
            double score=scale[i]>0.0?fabs(aug[i*width+k])/scale[i]:0.0;
            if (score>best) { best=score; pivot=i; }
        }
        if (scale[pivot]==0.0 ||
            fabs(aug[pivot*width+k])<=DBL_EPSILON*scale[pivot]*(double)r) {
            compute_free(aug); compute_free(scale); return api->null();
        }
        if (pivot!=k) {
            for (size_t j=0;j<width;++j) {
                double t=aug[k*width+j]; aug[k*width+j]=aug[pivot*width+j]; aug[pivot*width+j]=t;
            }
            double ts=scale[k]; scale[k]=scale[pivot]; scale[pivot]=ts;
        }
        double diagonal=aug[k*width+k];
        for (size_t j=0;j<width;++j) aug[k*width+j]/=diagonal;
        for (size_t i=0;i<r;++i) if (i!=k) {
            double factor=aug[i*width+k];
            if (factor!=0.0) for (size_t j=0;j<width;++j)
                aug[i*width+j]-=factor*aug[k*width+j];
        }
    }
    double *inverse=(double*)compute_alloc(r*r*sizeof(double));
    if (!inverse) { compute_free(aug); compute_free(scale); return api->null(); }
    for (size_t i=0;i<r;++i) for (size_t j=0;j<r;++j)
        inverse[i*r+j]=aug[i*width+r+j];
    GSValue out=matrix_value(inverse,r,r);
    compute_free(inverse); compute_free(aug); compute_free(scale); return out;
}

/* Numerical comparison using combined absolute and relative tolerances. */
static GSValue fn_is_close(GSValue *a, size_t n) {
    double x,y,abs_tol=1e-9,rel_tol=1e-9;
    if (n<2 || !number_arg(a,n,0,&x) || !number_arg(a,n,1,&y) ||
        (n>=3 && !number_arg(a,n,2,&abs_tol)) ||
        (n>=4 && !number_arg(a,n,3,&rel_tol)) ||
        abs_tol<0.0 || rel_tol<0.0) return api->null();
    double difference=fabs(x-y);
    double scale=fmax(fabs(x),fabs(y));
    return api->boolean(difference<=abs_tol+rel_tol*scale);
}
static GSValue fn_is_null(GSValue *a, size_t n) {
    return api->boolean(n>=1 && a[0].type==V_NULL);
}

/* Large-data benchmark for the same Welford + sorting workload used by stats.
 * The generated deterministic data avoids allocating VM arrays and measures
 * native computation only. Results are machine-dependent, not pass/fail limits. */
static GSValue fn_benchmark_stats(GSValue *a, size_t n) {
    double requested;
    if (n<1 || !number_arg(a,n,0,&requested) || requested<1.0 ||
        requested>(double)GS_SCI_MAX_ELEMENTS || floor(requested)!=requested)
        return api->null();
    size_t count=(size_t)requested;
    double *values=(double*)compute_alloc(count*sizeof(double));
    if (!values) return api->null();
    clock_t begin=clock();
    if (begin==(clock_t)-1) { compute_free(values); return api->null(); }
    double mean=0.0,m2=0.0;
    for (size_t i=0;i<count;++i) {
        double x=(double)(i%1000);
        values[i]=x;
        double delta=x-mean;
        mean+=delta/(double)(i+1);
        m2+=delta*(x-mean);
    }
    qsort(values,count,sizeof(*values),compare_double);
    double median=count%2 ? values[count/2] :
        values[count/2-1]/2.0+values[count/2]/2.0;
    double minv=values[0],maxv=values[count-1];
    clock_t end=clock();
    compute_free(values);
    if (end==(clock_t)-1) return api->null();
    double elapsed=((double)(end-begin)*1000.0)/(double)CLOCKS_PER_SEC;
    GSValue out=api->object();
    compute_object_set(&out, "count", api->number((double)count));
    compute_object_set(&out, "elapsed_ms", num(elapsed));
    compute_object_set(&out, "mean", num(mean));
    compute_object_set(&out, "variance", num(m2/(double)count));
    compute_object_set(&out, "min", api->number(minv));
    compute_object_set(&out, "max", api->number(maxv));
    compute_object_set(&out, "median", api->number(median));
    compute_object_set(&out, "workload", api->string("generate + Welford statistics + qsort"));
    return out;
}

static GSValue fn_transpose(GSValue *a, size_t n) {
    double *m=NULL;size_t r=0,c=0;
    if(n<1 || !matrix_read(a[0],&m,&r,&c)){compute_free(m);return api->null();}
    double *t=(double*)compute_alloc(r*c*sizeof(double));
    if(!t){compute_free(m);return api->null();}
    for(size_t i=0;i<r;++i)for(size_t j=0;j<c;++j)t[j*r+i]=m[i*c+j];
    GSValue out=matrix_value(t,c,r);compute_free(t);compute_free(m);return out;
}

static GSValue fn_matmul(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL;size_t ar=0,ac=0,br=0,bc=0;
    if(n<2 || !matrix_read(a[0],&x,&ar,&ac) || !matrix_read(a[1],&y,&br,&bc) || ac!=br ||
       ar>GS_SCI_MAX_ELEMENTS/bc) {compute_free(x);compute_free(y);return api->null();}
    size_t total=ar*bc;
    double *z=(double*)compute_calloc(total,sizeof(double));
    if(!z){compute_free(x);compute_free(y);return api->null();}
    for(size_t kk=0;kk<ac;kk+=GS_SCI_BLOCK)
      for(size_t ii=0;ii<ar;ii+=GS_SCI_BLOCK)
        for(size_t jj=0;jj<bc;jj+=GS_SCI_BLOCK) {
          size_t kend=kk+GS_SCI_BLOCK<ac?kk+GS_SCI_BLOCK:ac;
          size_t iend=ii+GS_SCI_BLOCK<ar?ii+GS_SCI_BLOCK:ar;
          size_t jend=jj+GS_SCI_BLOCK<bc?jj+GS_SCI_BLOCK:bc;
          for(size_t i=ii;i<iend;++i)for(size_t k=kk;k<kend;++k) {
            double v=x[i*ac+k];
            for(size_t j=jj;j<jend;++j)z[i*bc+j]+=v*y[k*bc+j];
          }
        }
    GSValue out=matrix_value(z,ar,bc);compute_free(z);compute_free(x);compute_free(y);return out;
}

static GSValue fn_zeros(GSValue *a, size_t n) {
    double rd,cd;
    if(n<2 || !number_arg(a,n,0,&rd) || !number_arg(a,n,1,&cd) ||
       rd<1 || cd<1 || floor(rd)!=rd || floor(cd)!=cd ||
       rd>GS_SCI_MAX_ELEMENTS || cd>GS_SCI_MAX_ELEMENTS ||
       rd>GS_SCI_MAX_ELEMENTS/cd) return api->null();
    size_t r=(size_t)rd,c=(size_t)cd,total=r*c;
    double *p=(double*)compute_calloc(total,sizeof(double));
    if(!p)return api->null();
    GSValue out=matrix_value(p,r,c);compute_free(p);return out;
}

static GSValue fn_identity(GSValue *a, size_t n) {
    double d;
    if(n<1 || !number_arg(a,n,0,&d) || d<1 || d>3162 || floor(d)!=d)return api->null();
    size_t k=(size_t)d;
    double *p=(double*)compute_calloc(k*k,sizeof(double));
    if(!p)return api->null();
    for(size_t i=0;i<k;++i)p[i*k+i]=1.0;
    GSValue out=matrix_value(p,k,k);compute_free(p);return out;
}

/* Solve A*x=b using scaled partial-pivot Gaussian elimination.
 * Singular or numerically non-finite systems return null. */
static GSValue fn_solve(GSValue *a, size_t n) {
    double *m=NULL,*b=NULL;size_t r=0,c=0,nb=0;
    if(n<2 || !matrix_read(a[0],&m,&r,&c) || r!=c ||
       !array_numbers(a[1],&b,&nb) || nb!=r) {compute_free(m);compute_free(b);return api->null();}
    double *scale=(double*)compute_calloc(r,sizeof(double));
    if(!scale){compute_free(m);compute_free(b);return api->null();}
    for(size_t i=0;i<r;++i)for(size_t j=0;j<r;++j)
        if(fabs(m[i*r+j])>scale[i])scale[i]=fabs(m[i*r+j]);
    for(size_t k=0;k<r;++k) {
        size_t pivot=k;double best=-1.0;
        for(size_t i=k;i<r;++i) {
            double score=scale[i]>0.0?fabs(m[i*r+k])/scale[i]:0.0;
            if(score>best){best=score;pivot=i;}
        }
        if(scale[pivot]==0.0 ||
           fabs(m[pivot*r+k])<=DBL_EPSILON*scale[pivot]*(double)r) {
            compute_free(m);compute_free(b);compute_free(scale);return api->null();
        }
        if(pivot!=k) {
            for(size_t j=0;j<r;++j){double t=m[k*r+j];m[k*r+j]=m[pivot*r+j];m[pivot*r+j]=t;}
            double tb=b[k];b[k]=b[pivot];b[pivot]=tb;
            double ts=scale[k];scale[k]=scale[pivot];scale[pivot]=ts;
        }
        for(size_t i=k+1;i<r;++i) {
            double factor=m[i*r+k]/m[k*r+k];m[i*r+k]=0.0;
            for(size_t j=k+1;j<r;++j)m[i*r+j]-=factor*m[k*r+j];
            b[i]-=factor*b[k];
        }
    }
    for(size_t ii=r;ii>0;--ii) {
        size_t i=ii-1;double v=b[i];
        for(size_t j=i+1;j<r;++j)v-=m[i*r+j]*b[j];
        b[i]=v/m[i*r+i];
        if(!isfinite(b[i])){compute_free(m);compute_free(b);compute_free(scale);return api->null();}
    }
    GSValue out=number_array(b,r);compute_free(m);compute_free(b);compute_free(scale);return out;
}

/* Composite trapezoidal integration and first derivative from sampled data.
 * Both accept x and y arrays, allowing non-uniform sample spacing. */
static GSValue fn_integrate(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2) {
        compute_free(x);compute_free(y);return api->null();
    }
    double total=0.0,comp=0.0;
    for(size_t i=1;i<nx;++i) {
        double dx=x[i]-x[i-1];
        if(dx<0.0){compute_free(x);compute_free(y);return api->null();}
        double area=dx*(y[i]+y[i-1])*0.5;
        double q=area-comp,t=total+q;comp=(t-total)-q;total=t;
    }
    compute_free(x);compute_free(y);return num(total);
}

static GSValue fn_differentiate(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2) {
        compute_free(x);compute_free(y);return api->null();
    }
    double *d=(double*)compute_alloc(nx*sizeof(double));
    if(!d){compute_free(x);compute_free(y);return api->null();}
    for(size_t i=0;i<nx;++i) {
        size_t lo=i?i-1:i, hi=i+1<nx?i+1:i;
        double dx=x[hi]-x[lo];
        if(dx==0.0 || dx<0.0){compute_free(x);compute_free(y);compute_free(d);return api->null();}
        d[i]=(y[hi]-y[lo])/dx;
    }
    GSValue out=number_array(d,nx);compute_free(x);compute_free(y);compute_free(d);return out;
}

static GSValue fn_linspace(GSValue *a, size_t n) {
    double start,end,nd;
    if(n<3 || !number_arg(a,n,0,&start) || !number_arg(a,n,1,&end) ||
       !number_arg(a,n,2,&nd) || nd<1 || nd>GS_SCI_MAX_ELEMENTS || floor(nd)!=nd)return api->null();
    size_t count=(size_t)nd;
    double *p=(double*)compute_alloc(count*sizeof(double));
    if(!p)return api->null();
    if(count==1)p[0]=start;
    else for(size_t i=0;i<count;++i)p[i]=start+(end-start)*((double)i/(double)(count-1));
    GSValue out=number_array(p,count);compute_free(p);return out;
}

/* Deterministic, explicitly seedable per-module PRNG. This is for simulation,
 * sampling and reproducible experiments, not cryptographic use. */
static uint64_t gs_rng_state=UINT64_C(0x9e3779b97f4a7c15);
static uint64_t gs_rng_next(void) {
    uint64_t x=gs_rng_state;
    x^=x>>12;x^=x<<25;x^=x>>27;gs_rng_state=x;
    return x*UINT64_C(2685821657736338717);
}
static GSValue fn_random_seed(GSValue *a, size_t n) {
    double seed;
    if(n<1 || !number_arg(a,n,0,&seed) || fabs(seed)>9007199254740991.0)return api->null();
    uint64_t s=(uint64_t)(int64_t)seed;
    gs_rng_state=s?s:UINT64_C(0x9e3779b97f4a7c15);
    return api->boolean(1);
}
static GSValue fn_random(GSValue *a, size_t n) {
    double lo=0.0,hi=1.0;
    if(n>=1 && !number_arg(a,n,0,&lo))return api->null();
    if(n>=2 && !number_arg(a,n,1,&hi))return api->null();
    if(lo>hi){double t=lo;lo=hi;hi=t;}
    double unit=(double)(gs_rng_next()>>11)*(1.0/9007199254740992.0);
    return num(lo+(hi-lo)*unit);
}
static GSValue fn_random_array(GSValue *a, size_t n) {
    double nd,lo=0.0,hi=1.0;
    if(n<1 || !number_arg(a,n,0,&nd) || nd<0 || nd>GS_SCI_MAX_ELEMENTS || floor(nd)!=nd ||
       (n>=2 && !number_arg(a,n,1,&lo)) || (n>=3 && !number_arg(a,n,2,&hi)))return api->null();
    if(lo>hi){double t=lo;lo=hi;hi=t;}
    size_t count=(size_t)nd;double *p=count?(double*)compute_alloc(count*sizeof(double)):NULL;
    if(count&&!p)return api->null();
    for(size_t i=0;i<count;++i) {
        double unit=(double)(gs_rng_next()>>11)*(1.0/9007199254740992.0);
        p[i]=lo+(hi-lo)*unit;
    }
    GSValue out=number_array(p,count);compute_free(p);return out;
}



/* -------------------------------------------------------------------------
 * NumPy-inspired array API. Arrays are currently one-dimensional VM arrays;
 * matrices remain rectangular arrays of rows. Broadcasting is scalar-to-array
 * or equal-length array-to-array. All operations reject non-finite results.
 * ------------------------------------------------------------------------- */

static GSValue fn_shape(GSValue *a, size_t n) {
    if (n < 1 || a[0].type != V_ARRAY) return api->null();
    GSValue out = api->array();
    size_t rows = api->array_count(a[0]);
    if (rows && api->array_get(a[0], 0).type == V_ARRAY) {
        GSValue first = api->array_get(a[0], 0);
        size_t cols = api->array_count(first);
        for (size_t i = 0; i < rows; ++i) {
            GSValue row = api->array_get(a[0], i);
            if (row.type != V_ARRAY || api->array_count(row) != cols) return api->null();
        }
        compute_array_push(&out, api->number((double)rows));
        compute_array_push(&out, api->number((double)cols));
    } else {
        compute_array_push(&out, api->number((double)rows));
    }
    return out;
}

static GSValue fn_flatten(GSValue *a, size_t n) {
    double *m = NULL; size_t r = 0, c = 0;
    if (n < 1 || !matrix_read(a[0], &m, &r, &c)) {
        if (n < 1 || a[0].type != V_ARRAY) return api->null();
        size_t count = 0;
        if (!array_numbers(a[0], &m, &count)) return api->null();
        GSValue out = number_array(m, count);
        compute_free(m);
        return out;
    }
    GSValue out = number_array(m, r*c);
    compute_free(m);
    return out;
}

static GSValue fn_reshape(GSValue *a, size_t n) {
    double *v = NULL; size_t count = 0;
    double rd, cd;
    if (n < 3 || !array_numbers(a[0], &v, &count) ||
        !number_arg(a,n,1,&rd) || !number_arg(a,n,2,&cd) ||
        rd < 1 || cd < 1 || floor(rd) != rd || floor(cd) != cd ||
        rd > GS_SCI_MAX_ELEMENTS || cd > GS_SCI_MAX_ELEMENTS ||
        rd > GS_SCI_MAX_ELEMENTS/cd || (size_t)rd*(size_t)cd != count) {
        compute_free(v); return api->null();
    }
    GSValue out = matrix_value(v, (size_t)rd, (size_t)cd);
    compute_free(v);
    return out;
}

static GSValue fn_full(GSValue *a, size_t n) {
    double rd, cd, fill;
    if (n < 3 || !number_arg(a,n,0,&rd) || !number_arg(a,n,1,&cd) ||
        !number_arg(a,n,2,&fill) || rd < 1 || cd < 1 ||
        floor(rd) != rd || floor(cd) != cd ||
        rd > GS_SCI_MAX_ELEMENTS || cd > GS_SCI_MAX_ELEMENTS ||
        rd > GS_SCI_MAX_ELEMENTS/cd) return api->null();
    size_t r=(size_t)rd, c=(size_t)cd, total=r*c;
    double *p=(double*)compute_alloc(total*sizeof(double));
    if (!p) return api->null();
    for (size_t i=0;i<total;++i) p[i]=fill;
    GSValue out=matrix_value(p,r,c);
    compute_free(p);
    return out;
}

static GSValue fn_ones(GSValue *a, size_t n) {
    double rd, cd;
    if (n < 2 || !number_arg(a,n,0,&rd) || !number_arg(a,n,1,&cd) ||
        rd < 1 || cd < 1 || floor(rd) != rd || floor(cd) != cd ||
        rd > GS_SCI_MAX_ELEMENTS || cd > GS_SCI_MAX_ELEMENTS ||
        rd > GS_SCI_MAX_ELEMENTS/cd) return api->null();
    size_t r=(size_t)rd, c=(size_t)cd, total=r*c;
    double *p=(double*)compute_alloc(total*sizeof(double));
    if (!p) return api->null();
    for (size_t i=0;i<total;++i) p[i]=1.0;
    GSValue out=matrix_value(p,r,c);
    compute_free(p);
    return out;
}

static GSValue fn_arange(GSValue *a, size_t n) {
    double start=0.0, stop, step=1.0;
    if (n < 1 || n > 3) return api->null();
    if (n == 1) {
        if (!number_arg(a,n,0,&stop)) return api->null();
    } else {
        if (!number_arg(a,n,0,&start) || !number_arg(a,n,1,&stop)) return api->null();
        if (n == 3 && !number_arg(a,n,2,&step)) return api->null();
    }
    if (step == 0.0) return api->null();
    double span=(stop-start)/step;
    if (!isfinite(span) || span > (double)GS_SCI_MAX_ELEMENTS)
        return api->null();
    size_t count=span > 0.0 ? (size_t)ceil(span) : 0;
    double *p=count?(double*)compute_alloc(count*sizeof(double)):NULL;
    if (count && !p) return api->null();
    for (size_t i=0;i<count;++i) p[i]=start+(double)i*step;
    GSValue out=number_array(p,count);
    compute_free(p);
    return out;
}

enum GSUnaryOp { GS_U_ABS, GS_U_SQRT, GS_U_EXP, GS_U_LOG, GS_U_LOG10,
                 GS_U_SIN, GS_U_COS, GS_U_TAN, GS_U_FLOOR, GS_U_CEIL,
                 GS_U_ROUND, GS_U_NEG };
static double unary_apply(double x, enum GSUnaryOp op) {
    switch (op) {
        case GS_U_ABS: return fabs(x);
        case GS_U_SQRT: return x < 0.0 ? NAN : sqrt(x);
        case GS_U_EXP: return exp(x);
        case GS_U_LOG: return x <= 0.0 ? NAN : log(x);
        case GS_U_LOG10: return x <= 0.0 ? NAN : log10(x);
        case GS_U_SIN: return sin(x);
        case GS_U_COS: return cos(x);
        case GS_U_TAN: return tan(x);
        case GS_U_FLOOR: return floor(x);
        case GS_U_CEIL: return ceil(x);
        case GS_U_ROUND: return nearbyint(x);
        case GS_U_NEG: return -x;
    }
    return NAN;
}
static GSValue unary_array(GSValue *a, size_t n, enum GSUnaryOp op) {
    double *v=NULL; size_t count=0;
    if (n<1 || !array_numbers(a[0],&v,&count)) return api->null();
    for (size_t i=0;i<count;++i) v[i]=unary_apply(v[i],op);
    GSValue out=number_array(v,count);
    compute_free(v);
    return out;
}
#define GS_UNARY_FN(name, op) \
    static GSValue name(GSValue *a, size_t n) { return unary_array(a,n,op); }
GS_UNARY_FN(fn_abs, GS_U_ABS)
GS_UNARY_FN(fn_sqrt, GS_U_SQRT)
GS_UNARY_FN(fn_exp, GS_U_EXP)
GS_UNARY_FN(fn_log, GS_U_LOG)
GS_UNARY_FN(fn_log10, GS_U_LOG10)
GS_UNARY_FN(fn_sin, GS_U_SIN)
GS_UNARY_FN(fn_cos, GS_U_COS)
GS_UNARY_FN(fn_tan, GS_U_TAN)
GS_UNARY_FN(fn_floor, GS_U_FLOOR)
GS_UNARY_FN(fn_ceil, GS_U_CEIL)
GS_UNARY_FN(fn_round, GS_U_ROUND)
GS_UNARY_FN(fn_negative, GS_U_NEG)

enum GSBinaryOp { GS_B_ADD, GS_B_SUB, GS_B_MUL, GS_B_DIV, GS_B_POW,
                  GS_B_MAX, GS_B_MIN };
static double binary_apply(double x, double y, enum GSBinaryOp op) {
    switch (op) {
        case GS_B_ADD: return x+y;
        case GS_B_SUB: return x-y;
        case GS_B_MUL: return x*y;
        case GS_B_DIV: return y==0.0 ? NAN : x/y;
        case GS_B_POW: return pow(x,y);
        case GS_B_MAX: return fmax(x,y);
        case GS_B_MIN: return fmin(x,y);
    }
    return NAN;
}
static GSValue binary_array(GSValue *a, size_t n, enum GSBinaryOp op) {
    if (n<2) return api->null();
    int xa=a[0].type==V_ARRAY, ya=a[1].type==V_ARRAY;
    double *x=NULL,*y=NULL; size_t nx=0,ny=0;
    if (xa && !array_numbers(a[0],&x,&nx)) return api->null();
    if (ya && !array_numbers(a[1],&y,&ny)) { compute_free(x); return api->null(); }
    double sx=0.0, sy=0.0;
    if (!xa && !number_arg(a,n,0,&sx)) { compute_free(x); compute_free(y); return api->null(); }
    if (!ya && !number_arg(a,n,1,&sy)) { compute_free(x); compute_free(y); return api->null(); }
    if (!xa && !ya) return num(binary_apply(sx,sy,op));
    if (xa && ya && nx!=ny) { compute_free(x); compute_free(y); return api->null(); }
    size_t count=xa?nx:ny;
    double *outv=count?(double*)compute_alloc(count*sizeof(double)):NULL;
    if (count && !outv) { compute_free(x); compute_free(y); return api->null(); }
    for (size_t i=0;i<count;++i) {
        double vx=xa?x[i]:sx, vy=ya?y[i]:sy;
        outv[i]=binary_apply(vx,vy,op);
    }
    GSValue out=number_array(outv,count);
    compute_free(x); compute_free(y); compute_free(outv);
    return out;
}
#define GS_BINARY_FN(name, op) \
    static GSValue name(GSValue *a, size_t n) { return binary_array(a,n,op); }
GS_BINARY_FN(fn_add, GS_B_ADD)
GS_BINARY_FN(fn_subtract, GS_B_SUB)
GS_BINARY_FN(fn_multiply, GS_B_MUL)
GS_BINARY_FN(fn_divide, GS_B_DIV)
GS_BINARY_FN(fn_power, GS_B_POW)
GS_BINARY_FN(fn_maximum, GS_B_MAX)
GS_BINARY_FN(fn_minimum, GS_B_MIN)

static GSValue fn_cumsum(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count)) return api->null();
    double total=0.0;
    for(size_t i=0;i<count;++i) { total+=v[i]; v[i]=total; }
    GSValue out=number_array(v,count); compute_free(v); return out;
}
static GSValue fn_product(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count)) return api->null();
    double total=1.0;
    for(size_t i=0;i<count;++i) total*=v[i];
    compute_free(v); return num(total);
}
static GSValue fn_std(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { compute_free(v); return api->null(); }
    double mean=0.0,m2=0.0;
    for(size_t i=0;i<count;++i) {
        double d=v[i]-mean; mean+=d/(double)(i+1); m2+=d*(v[i]-mean);
    }
    compute_free(v); return num(sqrt(m2/(double)count));
}
static GSValue fn_sort(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count)) return api->null();
    qsort(v,count,sizeof(*v),compare_double);
    GSValue out=number_array(v,count); compute_free(v); return out;
}
static GSValue fn_clip(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0; double lo,hi;
    if(n<3 || !array_numbers(a[0],&v,&count) ||
       !number_arg(a,n,1,&lo) || !number_arg(a,n,2,&hi) || lo>hi) {
        compute_free(v); return api->null();
    }
    for(size_t i=0;i<count;++i) { if(v[i]<lo)v[i]=lo; else if(v[i]>hi)v[i]=hi; }
    GSValue out=number_array(v,count); compute_free(v); return out;
}
static GSValue fn_matrix_trace(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0;
    if(n<1 || !matrix_read(a[0],&m,&r,&c) || r!=c) { compute_free(m); return api->null(); }
    double sum=0.0;
    for(size_t i=0;i<r;++i) sum+=m[i*r+i];
    compute_free(m); return num(sum);
}
static GSValue fn_matrix_scale(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0; double k;
    if(n<2 || !matrix_read(a[0],&m,&r,&c) || !number_arg(a,n,1,&k)) {
        compute_free(m); return api->null();
    }
    for(size_t i=0;i<r*c;++i) m[i]*=k;
    GSValue out=matrix_value(m,r,c); compute_free(m); return out;
}
static GSValue fn_diag(GSValue *a, size_t n) {
    if(n<1 || a[0].type!=V_ARRAY) return api->null();
    GSValue first=api->array_count(a[0])?api->array_get(a[0],0):api->null();
    if(first.type==V_ARRAY) {
        double *m=NULL; size_t r=0,c=0;
        if(!matrix_read(a[0],&m,&r,&c)) return api->null();
        size_t d=r<c?r:c;
        double *v=d?(double*)compute_alloc(d*sizeof(double)):NULL;
        if(d&&!v){compute_free(m);return api->null();}
        for(size_t i=0;i<d;++i)v[i]=m[i*c+i];
        GSValue out=number_array(v,d);compute_free(v);compute_free(m);return out;
    }
    double *v=NULL; size_t count=0;
    if(!array_numbers(a[0],&v,&count) || !count ||
       count>GS_SCI_MAX_ELEMENTS/count) { compute_free(v); return api->null(); }
    double *m=(double*)compute_calloc(count*count,sizeof(double));
    if(!m){compute_free(v);return api->null();}
    for(size_t i=0;i<count;++i)m[i*count+i]=v[i];
    GSValue out=matrix_value(m,count,count);
    compute_free(v);compute_free(m);return out;
}
static GSValue fn_eye(GSValue *a, size_t n) {
    return fn_identity(a,n);
}

static GSValue fn_array_max(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { compute_free(v); return api->null(); }
    double result=v[0];
    for(size_t i=1;i<count;++i) if(v[i]>result) result=v[i];
    compute_free(v); return num(result);
}
static GSValue fn_array_min(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { compute_free(v); return api->null(); }
    double result=v[0];
    for(size_t i=1;i<count;++i) if(v[i]<result) result=v[i];
    compute_free(v); return num(result);
}
static GSValue fn_argmax(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { compute_free(v); return api->null(); }
    size_t best=0;
    for(size_t i=1;i<count;++i) if(v[i]>v[best]) best=i;
    compute_free(v); return api->number((double)best);
}
static GSValue fn_argmin(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { compute_free(v); return api->null(); }
    size_t best=0;
    for(size_t i=1;i<count;++i) if(v[i]<v[best]) best=i;
    compute_free(v); return api->number((double)best);
}



/* -------------------------------------------------------------------------
 * gs_compute 1.0.4 extended numerical/statistical toolkit.
 * ------------------------------------------------------------------------- */
static GSValue fn_median(GSValue *a,size_t n) {
    double *v=NULL; size_t k=0;
    if(n<1 || !array_numbers(a[0],&v,&k) || !k){compute_free(v);return api->null();}
    qsort(v,k,sizeof(double),compare_double);
    double x=k%2?v[k/2]:v[k/2-1]/2.0+v[k/2]/2.0;
    compute_free(v);return num(x);
}
static GSValue fn_quantile(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;double q;
    if(n<2 || !array_numbers(a[0],&v,&k) || !k || !number_arg(a,n,1,&q) || q<0 || q>1){compute_free(v);return api->null();}
    qsort(v,k,sizeof(double),compare_double);
    double pos=q*(double)(k-1),lo=floor(pos),t=pos-lo;
    size_t i=(size_t)lo,j=i+1<k?i+1:i;
    double result=v[i]+(v[j]-v[i])*t;
    compute_free(v);return num(result);
}
static GSValue fn_sample_variance(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;
    if(n<1 || !array_numbers(a[0],&v,&k) || k<2){compute_free(v);return api->null();}
    double mean=0,m2=0;
    for(size_t i=0;i<k;++i){double d=v[i]-mean;mean+=d/(double)(i+1);m2+=d*(v[i]-mean);}
    compute_free(v);return num(m2/(double)(k-1));
}
static GSValue fn_covariance(GSValue *a,size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2){compute_free(x);compute_free(y);return api->null();}
    double mx=0,my=0,c=0;
    for(size_t i=0;i<nx;++i){double dx=x[i]-mx,dy=y[i]-my;mx+=dx/(double)(i+1);my+=dy/(double)(i+1);c+=dx*(y[i]-my);}
    double divisor=(n>=3 && api->truthy(a[2]))?(double)(nx-1):(double)nx;
    compute_free(x);compute_free(y);return num(c/divisor);
}
static GSValue fn_correlation(GSValue *a,size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2){compute_free(x);compute_free(y);return api->null();}
    double mx=0,my=0,sxx=0,syy=0,sxy=0;
    for(size_t i=0;i<nx;++i){double dx=x[i]-mx,dy=y[i]-my;mx+=dx/(double)(i+1);my+=dy/(double)(i+1);sxx+=dx*(x[i]-mx);syy+=dy*(y[i]-my);sxy+=dx*(y[i]-my);}
    compute_free(x);compute_free(y);
    if(sxx<=0 || syy<=0)return api->null();
    return num(sxy/sqrt(sxx*syy));
}
static GSValue fn_normalize(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;
    if(n<1 || !array_numbers(a[0],&v,&k) || !k){compute_free(v);return api->null();}
    double lo=v[0],hi=v[0];
    for(size_t i=1;i<k;++i){if(v[i]<lo)lo=v[i];if(v[i]>hi)hi=v[i];}
    if(hi==lo){for(size_t i=0;i<k;++i)v[i]=0.0;}
    else for(size_t i=0;i<k;++i)v[i]=(v[i]-lo)/(hi-lo);
    GSValue out=number_array(v,k);compute_free(v);return out;
}
static GSValue fn_zscore(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;
    if(n<1 || !array_numbers(a[0],&v,&k) || !k){compute_free(v);return api->null();}
    double mean=0,m2=0;
    for(size_t i=0;i<k;++i){double d=v[i]-mean;mean+=d/(double)(i+1);m2+=d*(v[i]-mean);}
    double sd=sqrt(m2/(double)k);
    if(sd==0){compute_free(v);return api->null();}
    for(size_t i=0;i<k;++i)v[i]=(v[i]-mean)/sd;
    GSValue out=number_array(v,k);compute_free(v);return out;
}
static GSValue fn_softmax(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;
    if(n<1 || !array_numbers(a[0],&v,&k) || !k){compute_free(v);return api->null();}
    double mx=v[0];for(size_t i=1;i<k;++i)if(v[i]>mx)mx=v[i];
    double total=0;for(size_t i=0;i<k;++i){v[i]=exp(v[i]-mx);total+=v[i];}
    if(!isfinite(total)||total==0){compute_free(v);return api->null();}
    for(size_t i=0;i<k;++i)v[i]/=total;
    GSValue out=number_array(v,k);compute_free(v);return out;
}
static GSValue fn_entropy(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;
    if(n<1 || !array_numbers(a[0],&v,&k) || !k){compute_free(v);return api->null();}
    double total=0;for(size_t i=0;i<k;++i){if(v[i]<0){compute_free(v);return api->null();}total+=v[i];}
    if(total<=0){compute_free(v);return api->null();}
    double h=0;for(size_t i=0;i<k;++i)if(v[i]>0){double p=v[i]/total;h-=p*log2(p);}
    compute_free(v);return num(h);
}
static GSValue fn_moving_average(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;double wd;
    if(n<2 || !array_numbers(a[0],&v,&k) || !number_arg(a,n,1,&wd) || wd<1 || floor(wd)!=wd || wd>(double)k){compute_free(v);return api->null();}
    size_t w=(size_t)wd,outn=k-w+1;double *outv=(double*)compute_alloc(outn*sizeof(double));
    if(!outv){compute_free(v);return api->null();}
    double sum=0;for(size_t i=0;i<w;++i)sum+=v[i];outv[0]=sum/(double)w;
    for(size_t i=w;i<k;++i){sum+=v[i]-v[i-w];outv[i-w+1]=sum/(double)w;}
    GSValue out=number_array(outv,outn);compute_free(v);compute_free(outv);return out;
}
static GSValue fn_convolve(GSValue *a,size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || !nx || !ny || nx>GS_SCI_MAX_ELEMENTS-ny+1){compute_free(x);compute_free(y);return api->null();}
    size_t count=nx+ny-1;double *z=(double*)compute_calloc(count,sizeof(double));
    if(!z){compute_free(x);compute_free(y);return api->null();}
    for(size_t i=0;i<nx;++i)for(size_t j=0;j<ny;++j)z[i+j]+=x[i]*y[j];
    GSValue out=number_array(z,count);compute_free(x);compute_free(y);compute_free(z);return out;
}
static GSValue fn_histogram(GSValue *a,size_t n) {
    double *v=NULL;size_t k=0;double bd,lo,hi;
    if(n<2 || !array_numbers(a[0],&v,&k) || !k || !number_arg(a,n,1,&bd) || bd<1 || bd>100000 || floor(bd)!=bd){compute_free(v);return api->null();}
    size_t bins=(size_t)bd;lo=v[0];hi=v[0];
    for(size_t i=1;i<k;++i){if(v[i]<lo)lo=v[i];if(v[i]>hi)hi=v[i];}
    if(n>=3 && !number_arg(a,n,2,&lo)){compute_free(v);return api->null();}
    if(n>=4 && !number_arg(a,n,3,&hi)){compute_free(v);return api->null();}
    if(!(hi>lo)){compute_free(v);return api->null();}
    double *counts=(double*)compute_calloc(bins,sizeof(double));
    if(!counts){compute_free(v);return api->null();}
    for(size_t i=0;i<k;++i)if(v[i]>=lo && v[i]<=hi){
        size_t b=v[i]==hi?bins-1:(size_t)((v[i]-lo)/(hi-lo)*(double)bins);
        if(b<bins)counts[b]+=1.0;
    }
    GSValue out=api->object(),arr=number_array(counts,bins);
    compute_object_set(&out, "counts", arr);
    compute_object_set(&out, "min", api->number(lo));
    compute_object_set(&out, "max", api->number(hi));
    compute_object_set(&out, "bin_width", api->number((hi-lo)/(double)bins));
    compute_object_set(&out, "sample_count", api->number((double)k));
    compute_free(v);compute_free(counts);return out;
}
static GSValue fn_poly_eval(GSValue *a,size_t n) {
    double *c=NULL;size_t k=0;double x;
    if(n<2 || !array_numbers(a[0],&c,&k) || !k || !number_arg(a,n,1,&x)){compute_free(c);return api->null();}
    double y=0;for(size_t i=0;i<k;++i)y=y*x+c[i];
    compute_free(c);return num(y);
}
static GSValue fn_poly_derivative(GSValue *a,size_t n) {
    double *c=NULL;size_t k=0;double x;
    if(n<2 || !array_numbers(a[0],&c,&k) || !k || !number_arg(a,n,1,&x)){compute_free(c);return api->null();}
    double y=0;for(size_t i=0;i+1<k;++i)y=y*x+c[i]*(double)(k-1-i);
    compute_free(c);return num(y);
}
static GSValue fn_root_bisect(GSValue *a,size_t n) {
    double *c=NULL;size_t k=0;double lo,hi,iters=100;
    if(n<3 || !array_numbers(a[0],&c,&k) || !k || !number_arg(a,n,1,&lo) || !number_arg(a,n,2,&hi) ||
       (n>=4 && !number_arg(a,n,3,&iters)) || lo>=hi || iters<1 || iters>10000 || floor(iters)!=iters){compute_free(c);return api->null();}
    double flo=0,fhi=0;for(size_t i=0;i<k;++i){flo=flo*lo+c[i];fhi=fhi*hi+c[i];}
    if(flo==0){compute_free(c);return num(lo);}if(fhi==0){compute_free(c);return num(hi);}
    if((flo>0)==(fhi>0)){compute_free(c);return api->null();}
    for(size_t i=0;i<(size_t)iters;++i){
        double mid=lo+(hi-lo)*0.5,fm=0;for(size_t j=0;j<k;++j)fm=fm*mid+c[j];
        if(fm==0 || fabs(hi-lo)<=1e-12*fmax(1.0,fabs(mid))){lo=hi=mid;break;}
        if((fm>0)==(flo>0)){lo=mid;flo=fm;}else{hi=mid;fhi=fm;}
    }
    double root=lo+(hi-lo)*0.5;compute_free(c);return num(root);
}
static GSValue fn_simpson(GSValue *a,size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2){compute_free(x);compute_free(y);return api->null();}
    double total=0;size_t i=0;
    for(;i+2<nx;i+=2){
        double h0=x[i+1]-x[i],h1=x[i+2]-x[i+1];
        if(h0<=0 || h1<=0){compute_free(x);compute_free(y);return api->null();}
        double h=h0+h1;
        total+=h/6.0*(y[i]*(2.0-h1/h0)+y[i+1]*(h*h/(h0*h1))+y[i+2]*(2.0-h0/h1));
    }
    if(i+1<nx){
        double h=x[i+1]-x[i];if(h<=0){compute_free(x);compute_free(y);return api->null();}
        total+=h*(y[i]+y[i+1])*0.5;
    }
    compute_free(x);compute_free(y);return num(total);
}
static GSValue fn_cross(GSValue *a,size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=3 || ny!=3){compute_free(x);compute_free(y);return api->null();}
    double z[3]={x[1]*y[2]-x[2]*y[1],x[2]*y[0]-x[0]*y[2],x[0]*y[1]-x[1]*y[0]};
    GSValue out=number_array(z,3);compute_free(x);compute_free(y);return out;
}
static GSValue fn_distance(GSValue *a,size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || !nx){compute_free(x);compute_free(y);return api->null();}
    double scale=0,ssq=1;
    for(size_t i=0;i<nx;++i){double z=fabs(x[i]-y[i]);if(z){if(scale<z){double q=scale/z;ssq=1+ssq*q*q;scale=z;}else{double q=z/scale;ssq+=q*q;}}}
    compute_free(x);compute_free(y);return num(scale==0?0:scale*sqrt(ssq));
}
static GSValue fn_sigmoid(GSValue *a,size_t n) {
    double x;if(n<1 || !number_arg(a,n,0,&x))return api->null();
    if(x>=0){double z=exp(-x);return num(1.0/(1.0+z));}
    double z=exp(x);return num(z/(1.0+z));
}


static GSValue fn_collect_cycles(GSValue *args, size_t count) {
    (void)args; (void)count;
    if (!compute_memory_api_ready() ||
        api->memory.struct_size < offsetof(GSMemoryAPI, collect) + sizeof(api->memory.collect) ||
        !api->memory.collect) return api->null();
    return api->number((double)api->memory.collect());
}

static GSValue fn_memory_stats(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = api->object();
    compute_object_set(&out, "vm_memory_api", api->boolean(compute_memory_api_ready()));
    if (compute_memory_api_ready() &&
        api->memory.struct_size >= offsetof(GSMemoryAPI, tracked_count) + sizeof(api->memory.tracked_count) &&
        api->memory.tracked_count) {
        compute_object_set(&out, "tracked_vm_objects",
                           api->number((double)api->memory.tracked_count()));
    }
    compute_object_set(&out, "scratch_allocator",
                       api->string(compute_memory_api_ready() ? "greenServeFE VM memory API" : "C heap fallback"));
    compute_object_set(&out, "scratch_allocations",
                       api->string("temporary numeric buffers are released before each native call returns"));
    return out;
}

static GSValue fn_info(GSValue *a, size_t n) {
    (void)a; (void)n;
    GSValue out=api->object();
    compute_object_set(&out, "name", api->string("gs_compute"));
    compute_object_set(&out, "version", api->string("1.0.4"));
    compute_object_set(&out, "backend", api->string("native C CPU"));
    compute_object_set(&out, "numeric_type", api->string("IEEE-754 double"));
    compute_object_set(&out, "vm_memory_api", api->boolean(compute_memory_api_ready()));
    compute_object_set(&out, "garbage_collection", api->string("VM reference counting and cycle collection; explicit collect_cycles export"));
    compute_object_set(&out, "scratch_memory", api->string("VM allocator-backed temporary buffers with matched deallocation"));
    compute_object_set(&out, "status", api->string("greenServeFE native compute toolkit 1.0.4: statistics, probability, data preparation, signal operations, polynomial tools, numerical integration, vectors, matrices, linear algebra, array math, unit conversion, and reproducible random sampling"));
    return out;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!compute_core_api_ready(native_api)) return native_api ? native_api->null() : (GSValue){0};
    api=native_api;
    GSValue m=api->object();
    compute_add_native(&m, "info", fn_info);
    compute_add_native(&m, "collect_cycles", fn_collect_cycles);
    compute_add_native(&m, "memory_stats", fn_memory_stats);
    compute_object_set(&m, "version", api->string("1.0.4"));
    compute_add_native(&m, "percent", fn_percent);
    compute_add_native(&m, "percent_change", fn_percent_change);
    compute_add_native(&m, "discount", fn_discount);
    compute_add_native(&m, "tax", fn_tax);
    compute_add_native(&m, "tip", fn_tip);
    compute_add_native(&m, "compound", fn_compound);
    compute_add_native(&m, "loan_payment", fn_loan_payment);
    compute_add_native(&m, "clamp", fn_clamp);
    compute_add_native(&m, "lerp", fn_lerp);
    compute_add_native(&m, "map_range", fn_map_range);
    compute_add_native(&m, "stats", fn_stats);
    compute_add_native(&m, "sum", fn_sum);
    compute_add_native(&m, "quadratic", fn_quadratic);
    compute_add_native(&m, "convert", fn_convert);
    compute_add_native(&m, "mean", fn_mean);
    compute_add_native(&m, "variance", fn_variance);
    compute_add_native(&m, "dot", fn_dot);
    compute_add_native(&m, "vector_add", fn_vector_add);
    compute_add_native(&m, "vector_sub", fn_vector_sub);
    compute_add_native(&m, "vector_scale", fn_vector_scale);
    compute_add_native(&m, "norm", fn_norm);
    compute_add_native(&m, "matrix_add", fn_matrix_add);
    compute_add_native(&m, "matrix_sub", fn_matrix_sub);
    compute_add_native(&m, "matrix_determinant", fn_matrix_determinant);
    compute_add_native(&m, "matrix_inverse", fn_matrix_inverse);
    compute_add_native(&m, "matrix_vector", fn_matrix_vector);
    compute_add_native(&m, "is_close", fn_is_close);
    compute_add_native(&m, "is_null", fn_is_null);
    compute_add_native(&m, "benchmark_stats", fn_benchmark_stats);
    compute_add_native(&m, "transpose", fn_transpose);
    compute_add_native(&m, "matmul", fn_matmul);
    compute_add_native(&m, "zeros", fn_zeros);
    compute_add_native(&m, "identity", fn_identity);
    compute_add_native(&m, "solve", fn_solve);
    compute_add_native(&m, "integrate", fn_integrate);
    compute_add_native(&m, "differentiate", fn_differentiate);
    compute_add_native(&m, "linspace", fn_linspace);
    compute_add_native(&m, "random_seed", fn_random_seed);
    compute_add_native(&m, "random", fn_random);
    compute_add_native(&m, "random_array", fn_random_array);
    compute_add_native(&m, "shape", fn_shape);
    compute_add_native(&m, "flatten", fn_flatten);
    compute_add_native(&m, "reshape", fn_reshape);
    compute_add_native(&m, "full", fn_full);
    compute_add_native(&m, "ones", fn_ones);
    compute_add_native(&m, "arange", fn_arange);
    compute_add_native(&m, "abs", fn_abs);
    compute_add_native(&m, "sqrt", fn_sqrt);
    compute_add_native(&m, "exp", fn_exp);
    compute_add_native(&m, "log", fn_log);
    compute_add_native(&m, "log10", fn_log10);
    compute_add_native(&m, "sin", fn_sin);
    compute_add_native(&m, "cos", fn_cos);
    compute_add_native(&m, "tan", fn_tan);
    compute_add_native(&m, "floor", fn_floor);
    compute_add_native(&m, "ceil", fn_ceil);
    compute_add_native(&m, "round", fn_round);
    compute_add_native(&m, "negative", fn_negative);
    compute_add_native(&m, "add", fn_add);
    compute_add_native(&m, "subtract", fn_subtract);
    compute_add_native(&m, "multiply", fn_multiply);
    compute_add_native(&m, "divide", fn_divide);
    compute_add_native(&m, "power", fn_power);
    compute_add_native(&m, "maximum", fn_maximum);
    compute_add_native(&m, "minimum", fn_minimum);
    compute_add_native(&m, "cumsum", fn_cumsum);
    compute_add_native(&m, "product", fn_product);
    compute_add_native(&m, "std", fn_std);
    compute_add_native(&m, "sort", fn_sort);
    compute_add_native(&m, "clip", fn_clip);
    compute_add_native(&m, "matrix_trace", fn_matrix_trace);
    compute_add_native(&m, "matrix_scale", fn_matrix_scale);
    compute_add_native(&m, "diag", fn_diag);
    compute_add_native(&m, "eye", fn_eye);
    compute_add_native(&m, "array_max", fn_array_max);
    compute_add_native(&m, "array_min", fn_array_min);
    compute_add_native(&m, "argmax", fn_argmax);
    compute_add_native(&m, "argmin", fn_argmin);
    compute_add_native(&m, "matrix_multiply", fn_matmul);
    compute_add_native(&m, "prod", fn_product);
    compute_add_native(&m, "var", fn_variance);
    compute_add_native(&m, "median", fn_median);
    compute_add_native(&m, "quantile", fn_quantile);
    compute_add_native(&m, "sample_variance", fn_sample_variance);
    compute_add_native(&m, "covariance", fn_covariance);
    compute_add_native(&m, "correlation", fn_correlation);
    compute_add_native(&m, "normalize", fn_normalize);
    compute_add_native(&m, "zscore", fn_zscore);
    compute_add_native(&m, "softmax", fn_softmax);
    compute_add_native(&m, "entropy", fn_entropy);
    compute_add_native(&m, "moving_average", fn_moving_average);
    compute_add_native(&m, "convolve", fn_convolve);
    compute_add_native(&m, "histogram", fn_histogram);
    compute_add_native(&m, "poly_eval", fn_poly_eval);
    compute_add_native(&m, "poly_derivative", fn_poly_derivative);
    compute_add_native(&m, "root_bisect", fn_root_bisect);
    compute_add_native(&m, "simpson", fn_simpson);
    compute_add_native(&m, "cross", fn_cross);
    compute_add_native(&m, "distance", fn_distance);
    compute_add_native(&m, "sigmoid", fn_sigmoid);
    return m;
}
