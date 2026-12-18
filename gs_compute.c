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
    api->object_set(&out, "tip", num(tip));
    api->object_set(&out, "total", num(bill + tip));
    api->object_set(&out, "per_person", num((bill + tip) / people));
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
    double *values = malloc(count * sizeof(*values));
    if (!values) return api->null();
    double sum = 0.0, mean = 0.0, m2 = 0.0, minv = INFINITY, maxv = -INFINITY;
    for (size_t i = 0; i < count; ++i) {
        GSValue v = api->array_get(a[0], i);
        if (v.type != V_NUMBER) { free(values); return api->null(); }
        double x = api->number_value(v);
        if (!isfinite(x)) { free(values); return api->null(); }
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
    api->object_set(&out, "count", api->number((double)count));
    api->object_set(&out, "sum", num(sum));
    api->object_set(&out, "mean", num(mean));
    api->object_set(&out, "min", num(minv));
    api->object_set(&out, "max", num(maxv));
    api->object_set(&out, "median", num(median));
    api->object_set(&out, "range", num(maxv - minv));
    api->object_set(&out, "variance", num(m2 / (double)count));
    api->object_set(&out, "stddev", num(sqrt(m2 / (double)count)));
    free(values);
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
    api->array_push(&out, num((-b - root)/(2.0*aa)));
    api->array_push(&out, num((-b + root)/(2.0*aa)));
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
    double *p = n ? (double *)malloc(n * sizeof(double)) : NULL;
    if (n && !p) return 0;
    for (size_t i = 0; i < n; ++i) {
        GSValue item = api->array_get(value, i);
        if (item.type != V_NUMBER) { free(p); return 0; }
        p[i] = api->number_value(item);
        if (!isfinite(p[i])) { free(p); return 0; }
    }
    *out = p; *count = n;
    return 1;
}

static GSValue number_array(const double *p, size_t n) {
    GSValue out = api->array();
    for (size_t i = 0; i < n; ++i) {
        if (!isfinite(p[i])) return api->null();
        api->array_push(&out, api->number(p[i]));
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
    double *p = (double *)malloc(total * sizeof(double));
    if (!p) return 0;
    for (size_t i = 0; i < r; ++i) {
        GSValue row = api->array_get(value, i);
        if (row.type != V_ARRAY || api->array_count(row) != c) { free(p); return 0; }
        for (size_t j = 0; j < c; ++j) {
            GSValue cell = api->array_get(row, j);
            if (cell.type != V_NUMBER) { free(p); return 0; }
            double x = api->number_value(cell);
            if (!isfinite(x)) { free(p); return 0; }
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
            api->array_push(&row, api->number(x));
        }
        api->array_push(&out, row);
    }
    return out;
}

static GSValue fn_mean(GSValue *a, size_t n) {
    double *v = NULL; size_t count = 0;
    if (n < 1 || !array_numbers(a[0], &v, &count) || !count) return api->null();
    double mean = 0.0;
    for (size_t i=0; i<count; ++i) mean += (v[i] - mean) / (double)(i+1);
    free(v); return num(mean);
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
    free(v); return num(m2 / (double)count);
}

static GSValue fn_dot(GSValue *a, size_t n) {
    double *x=NULL, *y=NULL; size_t nx=0, ny=0;
    if (n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || !nx) {
        free(x); free(y); return api->null();
    }
    double sum=0.0, correction=0.0;
    for (size_t i=0;i<nx;++i) {
        double term=x[i]*y[i]-correction, next=sum+term;
        correction=(next-sum)-term; sum=next;
    }
    free(x); free(y); return num(sum);
}

static GSValue fn_vector_add(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL; size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny) {
        free(x);free(y);return api->null();
    }
    for(size_t i=0;i<nx;++i)x[i]+=y[i];
    GSValue out=number_array(x,nx);free(x);free(y);return out;
}

static GSValue fn_vector_sub(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL; size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny) {
        free(x);free(y);return api->null();
    }
    for(size_t i=0;i<nx;++i)x[i]-=y[i];
    GSValue out=number_array(x,nx);free(x);free(y);return out;
}

static GSValue fn_vector_scale(GSValue *a, size_t n) {
    double *x=NULL, k; size_t nx=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !number_arg(a,n,1,&k)) {free(x);return api->null();}
    for(size_t i=0;i<nx;++i)x[i]*=k;
    GSValue out=number_array(x,nx);free(x);return out;
}

static GSValue fn_norm(GSValue *a, size_t n) {
    double *x=NULL; size_t nx=0;
    if(n<1 || !array_numbers(a[0],&x,&nx) || !nx) {free(x);return api->null();}
    double scale=0.0, ssq=1.0;
    for(size_t i=0;i<nx;++i) {
        double z=fabs(x[i]);
        if(z!=0.0) { if(scale<z){double q=scale/z;ssq=1.0+ssq*q*q;scale=z;}
                     else {double q=z/scale;ssq+=q*q;} }
    }
    free(x); return num(scale==0.0?0.0:scale*sqrt(ssq));
}

static GSValue fn_matrix_binary(GSValue *a, size_t n, int subtract) {
    double *x=NULL,*y=NULL; size_t xr=0,xc=0,yr=0,yc=0;
    if (n<2 || !matrix_read(a[0],&x,&xr,&xc) ||
        !matrix_read(a[1],&y,&yr,&yc) || xr!=yr || xc!=yc) {
        free(x); free(y); return api->null();
    }
    size_t count=xr*xc;
    for (size_t i=0;i<count;++i) x[i]=subtract ? x[i]-y[i] : x[i]+y[i];
    GSValue out=matrix_value(x,xr,xc);
    free(x); free(y); return out;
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
        free(m); free(v); return api->null();
    }
    double *out=(double*)calloc(r,sizeof(double));
    if (!out) { free(m); free(v); return api->null(); }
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
    free(m); free(v); free(out); return result;
}

/* Determinant by Gaussian elimination with partial pivoting.
 * A singular matrix has determinant zero; malformed input returns null. */
static GSValue fn_matrix_determinant(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0;
    if (n<1 || !matrix_read(a[0],&m,&r,&c) || r!=c) {
        free(m); return api->null();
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
        if (best==0.0) { free(m); return api->number(0.0); }
        if (pivot!=k) {
            for (size_t j=0;j<r;++j) {
                double t=m[k*r+j]; m[k*r+j]=m[pivot*r+j]; m[pivot*r+j]=t;
            }
            sign=-sign;
        }
        double diagonal=m[k*r+k];
        det*=diagonal;
        if (!isfinite(det)) { free(m); return api->null(); }
        for (size_t i=k+1;i<r;++i) {
            double factor=m[i*r+k]/diagonal;
            for (size_t j=k+1;j<r;++j) m[i*r+j]-=factor*m[k*r+j];
        }
    }
    free(m);
    return num(sign<0 ? -det : det);
}

/* Gauss-Jordan inverse with partial pivoting. Singular matrices return null. */
static GSValue fn_matrix_inverse(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0;
    if (n<1 || !matrix_read(a[0],&m,&r,&c) || r!=c ||
        r>GS_SCI_MAX_ELEMENTS/2 || r>SIZE_MAX/(2*r*sizeof(double))) {
        free(m); return api->null();
    }
    size_t width=2*r, total=r*width;
    if (total>GS_SCI_MAX_ELEMENTS || total>SIZE_MAX/sizeof(double)) {
        free(m); return api->null();
    }
    double *aug=(double*)calloc(total,sizeof(double));
    double *scale=(double*)calloc(r,sizeof(double));
    if (!aug || !scale) { free(m); free(aug); free(scale); return api->null(); }
    for (size_t i=0;i<r;++i) {
        for (size_t j=0;j<r;++j) {
            aug[i*width+j]=m[i*r+j];
            if (fabs(m[i*r+j])>scale[i]) scale[i]=fabs(m[i*r+j]);
        }
        aug[i*width+r+i]=1.0;
    }
    free(m);

    for (size_t k=0;k<r;++k) {
        size_t pivot=k; double best=-1.0;
        for (size_t i=k;i<r;++i) {
            double score=scale[i]>0.0?fabs(aug[i*width+k])/scale[i]:0.0;
            if (score>best) { best=score; pivot=i; }
        }
        if (scale[pivot]==0.0 ||
            fabs(aug[pivot*width+k])<=DBL_EPSILON*scale[pivot]*(double)r) {
            free(aug); free(scale); return api->null();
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
    double *inverse=(double*)malloc(r*r*sizeof(double));
    if (!inverse) { free(aug); free(scale); return api->null(); }
    for (size_t i=0;i<r;++i) for (size_t j=0;j<r;++j)
        inverse[i*r+j]=aug[i*width+r+j];
    GSValue out=matrix_value(inverse,r,r);
    free(inverse); free(aug); free(scale); return out;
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
    double *values=(double*)malloc(count*sizeof(double));
    if (!values) return api->null();
    clock_t begin=clock();
    if (begin==(clock_t)-1) { free(values); return api->null(); }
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
    free(values);
    if (end==(clock_t)-1) return api->null();
    double elapsed=((double)(end-begin)*1000.0)/(double)CLOCKS_PER_SEC;
    GSValue out=api->object();
    api->object_set(&out,"count",api->number((double)count));
    api->object_set(&out,"elapsed_ms",num(elapsed));
    api->object_set(&out,"mean",num(mean));
    api->object_set(&out,"variance",num(m2/(double)count));
    api->object_set(&out,"min",api->number(minv));
    api->object_set(&out,"max",api->number(maxv));
    api->object_set(&out,"median",api->number(median));
    api->object_set(&out,"workload",api->string("generate + Welford statistics + qsort"));
    return out;
}

static GSValue fn_transpose(GSValue *a, size_t n) {
    double *m=NULL;size_t r=0,c=0;
    if(n<1 || !matrix_read(a[0],&m,&r,&c)){free(m);return api->null();}
    double *t=(double*)malloc(r*c*sizeof(double));
    if(!t){free(m);return api->null();}
    for(size_t i=0;i<r;++i)for(size_t j=0;j<c;++j)t[j*r+i]=m[i*c+j];
    GSValue out=matrix_value(t,c,r);free(t);free(m);return out;
}

static GSValue fn_matmul(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL;size_t ar=0,ac=0,br=0,bc=0;
    if(n<2 || !matrix_read(a[0],&x,&ar,&ac) || !matrix_read(a[1],&y,&br,&bc) || ac!=br ||
       ar>GS_SCI_MAX_ELEMENTS/bc) {free(x);free(y);return api->null();}
    size_t total=ar*bc;
    double *z=(double*)calloc(total,sizeof(double));
    if(!z){free(x);free(y);return api->null();}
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
    GSValue out=matrix_value(z,ar,bc);free(z);free(x);free(y);return out;
}

static GSValue fn_zeros(GSValue *a, size_t n) {
    double rd,cd;
    if(n<2 || !number_arg(a,n,0,&rd) || !number_arg(a,n,1,&cd) ||
       rd<1 || cd<1 || floor(rd)!=rd || floor(cd)!=cd ||
       rd>GS_SCI_MAX_ELEMENTS || cd>GS_SCI_MAX_ELEMENTS ||
       rd>GS_SCI_MAX_ELEMENTS/cd) return api->null();
    size_t r=(size_t)rd,c=(size_t)cd,total=r*c;
    double *p=(double*)calloc(total,sizeof(double));
    if(!p)return api->null();
    GSValue out=matrix_value(p,r,c);free(p);return out;
}

static GSValue fn_identity(GSValue *a, size_t n) {
    double d;
    if(n<1 || !number_arg(a,n,0,&d) || d<1 || d>3162 || floor(d)!=d)return api->null();
    size_t k=(size_t)d;
    double *p=(double*)calloc(k*k,sizeof(double));
    if(!p)return api->null();
    for(size_t i=0;i<k;++i)p[i*k+i]=1.0;
    GSValue out=matrix_value(p,k,k);free(p);return out;
}

/* Solve A*x=b using scaled partial-pivot Gaussian elimination.
 * Singular or numerically non-finite systems return null. */
static GSValue fn_solve(GSValue *a, size_t n) {
    double *m=NULL,*b=NULL;size_t r=0,c=0,nb=0;
    if(n<2 || !matrix_read(a[0],&m,&r,&c) || r!=c ||
       !array_numbers(a[1],&b,&nb) || nb!=r) {free(m);free(b);return api->null();}
    double *scale=(double*)calloc(r,sizeof(double));
    if(!scale){free(m);free(b);return api->null();}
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
            free(m);free(b);free(scale);return api->null();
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
        if(!isfinite(b[i])){free(m);free(b);free(scale);return api->null();}
    }
    GSValue out=number_array(b,r);free(m);free(b);free(scale);return out;
}

/* Composite trapezoidal integration and first derivative from sampled data.
 * Both accept x and y arrays, allowing non-uniform sample spacing. */
static GSValue fn_integrate(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2) {
        free(x);free(y);return api->null();
    }
    double total=0.0,comp=0.0;
    for(size_t i=1;i<nx;++i) {
        double dx=x[i]-x[i-1];
        if(dx<0.0){free(x);free(y);return api->null();}
        double area=dx*(y[i]+y[i-1])*0.5;
        double q=area-comp,t=total+q;comp=(t-total)-q;total=t;
    }
    free(x);free(y);return num(total);
}

static GSValue fn_differentiate(GSValue *a, size_t n) {
    double *x=NULL,*y=NULL;size_t nx=0,ny=0;
    if(n<2 || !array_numbers(a[0],&x,&nx) || !array_numbers(a[1],&y,&ny) || nx!=ny || nx<2) {
        free(x);free(y);return api->null();
    }
    double *d=(double*)malloc(nx*sizeof(double));
    if(!d){free(x);free(y);return api->null();}
    for(size_t i=0;i<nx;++i) {
        size_t lo=i?i-1:i, hi=i+1<nx?i+1:i;
        double dx=x[hi]-x[lo];
        if(dx==0.0 || dx<0.0){free(x);free(y);free(d);return api->null();}
        d[i]=(y[hi]-y[lo])/dx;
    }
    GSValue out=number_array(d,nx);free(x);free(y);free(d);return out;
}

static GSValue fn_linspace(GSValue *a, size_t n) {
    double start,end,nd;
    if(n<3 || !number_arg(a,n,0,&start) || !number_arg(a,n,1,&end) ||
       !number_arg(a,n,2,&nd) || nd<1 || nd>GS_SCI_MAX_ELEMENTS || floor(nd)!=nd)return api->null();
    size_t count=(size_t)nd;
    double *p=(double*)malloc(count*sizeof(double));
    if(!p)return api->null();
    if(count==1)p[0]=start;
    else for(size_t i=0;i<count;++i)p[i]=start+(end-start)*((double)i/(double)(count-1));
    GSValue out=number_array(p,count);free(p);return out;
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
    size_t count=(size_t)nd;double *p=count?(double*)malloc(count*sizeof(double)):NULL;
    if(count&&!p)return api->null();
    for(size_t i=0;i<count;++i) {
        double unit=(double)(gs_rng_next()>>11)*(1.0/9007199254740992.0);
        p[i]=lo+(hi-lo)*unit;
    }
    GSValue out=number_array(p,count);free(p);return out;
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
        api->array_push(&out, api->number((double)rows));
        api->array_push(&out, api->number((double)cols));
    } else {
        api->array_push(&out, api->number((double)rows));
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
        free(m);
        return out;
    }
    GSValue out = number_array(m, r*c);
    free(m);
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
        free(v); return api->null();
    }
    GSValue out = matrix_value(v, (size_t)rd, (size_t)cd);
    free(v);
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
    double *p=(double*)malloc(total*sizeof(double));
    if (!p) return api->null();
    for (size_t i=0;i<total;++i) p[i]=fill;
    GSValue out=matrix_value(p,r,c);
    free(p);
    return out;
}

static GSValue fn_ones(GSValue *a, size_t n) {
    double rd, cd;
    if (n < 2 || !number_arg(a,n,0,&rd) || !number_arg(a,n,1,&cd) ||
        rd < 1 || cd < 1 || floor(rd) != rd || floor(cd) != cd ||
        rd > GS_SCI_MAX_ELEMENTS || cd > GS_SCI_MAX_ELEMENTS ||
        rd > GS_SCI_MAX_ELEMENTS/cd) return api->null();
    size_t r=(size_t)rd, c=(size_t)cd, total=r*c;
    double *p=(double*)malloc(total*sizeof(double));
    if (!p) return api->null();
    for (size_t i=0;i<total;++i) p[i]=1.0;
    GSValue out=matrix_value(p,r,c);
    free(p);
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
    double *p=count?(double*)malloc(count*sizeof(double)):NULL;
    if (count && !p) return api->null();
    for (size_t i=0;i<count;++i) p[i]=start+(double)i*step;
    GSValue out=number_array(p,count);
    free(p);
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
    free(v);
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
    if (ya && !array_numbers(a[1],&y,&ny)) { free(x); return api->null(); }
    double sx=0.0, sy=0.0;
    if (!xa && !number_arg(a,n,0,&sx)) { free(x); free(y); return api->null(); }
    if (!ya && !number_arg(a,n,1,&sy)) { free(x); free(y); return api->null(); }
    if (!xa && !ya) return num(binary_apply(sx,sy,op));
    if (xa && ya && nx!=ny) { free(x); free(y); return api->null(); }
    size_t count=xa?nx:ny;
    double *outv=count?(double*)malloc(count*sizeof(double)):NULL;
    if (count && !outv) { free(x); free(y); return api->null(); }
    for (size_t i=0;i<count;++i) {
        double vx=xa?x[i]:sx, vy=ya?y[i]:sy;
        outv[i]=binary_apply(vx,vy,op);
    }
    GSValue out=number_array(outv,count);
    free(x); free(y); free(outv);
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
    GSValue out=number_array(v,count); free(v); return out;
}
static GSValue fn_product(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count)) return api->null();
    double total=1.0;
    for(size_t i=0;i<count;++i) total*=v[i];
    free(v); return num(total);
}
static GSValue fn_std(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { free(v); return api->null(); }
    double mean=0.0,m2=0.0;
    for(size_t i=0;i<count;++i) {
        double d=v[i]-mean; mean+=d/(double)(i+1); m2+=d*(v[i]-mean);
    }
    free(v); return num(sqrt(m2/(double)count));
}
static GSValue fn_sort(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count)) return api->null();
    qsort(v,count,sizeof(*v),compare_double);
    GSValue out=number_array(v,count); free(v); return out;
}
static GSValue fn_clip(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0; double lo,hi;
    if(n<3 || !array_numbers(a[0],&v,&count) ||
       !number_arg(a,n,1,&lo) || !number_arg(a,n,2,&hi) || lo>hi) {
        free(v); return api->null();
    }
    for(size_t i=0;i<count;++i) { if(v[i]<lo)v[i]=lo; else if(v[i]>hi)v[i]=hi; }
    GSValue out=number_array(v,count); free(v); return out;
}
static GSValue fn_matrix_trace(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0;
    if(n<1 || !matrix_read(a[0],&m,&r,&c) || r!=c) { free(m); return api->null(); }
    double sum=0.0;
    for(size_t i=0;i<r;++i) sum+=m[i*r+i];
    free(m); return num(sum);
}
static GSValue fn_matrix_scale(GSValue *a, size_t n) {
    double *m=NULL; size_t r=0,c=0; double k;
    if(n<2 || !matrix_read(a[0],&m,&r,&c) || !number_arg(a,n,1,&k)) {
        free(m); return api->null();
    }
    for(size_t i=0;i<r*c;++i) m[i]*=k;
    GSValue out=matrix_value(m,r,c); free(m); return out;
}
static GSValue fn_diag(GSValue *a, size_t n) {
    if(n<1 || a[0].type!=V_ARRAY) return api->null();
    GSValue first=api->array_count(a[0])?api->array_get(a[0],0):api->null();
    if(first.type==V_ARRAY) {
        double *m=NULL; size_t r=0,c=0;
        if(!matrix_read(a[0],&m,&r,&c)) return api->null();
        size_t d=r<c?r:c;
        double *v=d?(double*)malloc(d*sizeof(double)):NULL;
        if(d&&!v){free(m);return api->null();}
        for(size_t i=0;i<d;++i)v[i]=m[i*c+i];
        GSValue out=number_array(v,d);free(v);free(m);return out;
    }
    double *v=NULL; size_t count=0;
    if(!array_numbers(a[0],&v,&count) || !count ||
       count>GS_SCI_MAX_ELEMENTS/count) { free(v); return api->null(); }
    double *m=(double*)calloc(count*count,sizeof(double));
    if(!m){free(v);return api->null();}
    for(size_t i=0;i<count;++i)m[i*count+i]=v[i];
    GSValue out=matrix_value(m,count,count);
    free(v);free(m);return out;
}
static GSValue fn_eye(GSValue *a, size_t n) {
    return fn_identity(a,n);
}

static GSValue fn_array_max(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { free(v); return api->null(); }
    double result=v[0];
    for(size_t i=1;i<count;++i) if(v[i]>result) result=v[i];
    free(v); return num(result);
}
static GSValue fn_array_min(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { free(v); return api->null(); }
    double result=v[0];
    for(size_t i=1;i<count;++i) if(v[i]<result) result=v[i];
    free(v); return num(result);
}
static GSValue fn_argmax(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { free(v); return api->null(); }
    size_t best=0;
    for(size_t i=1;i<count;++i) if(v[i]>v[best]) best=i;
    free(v); return api->number((double)best);
}
static GSValue fn_argmin(GSValue *a, size_t n) {
    double *v=NULL; size_t count=0;
    if(n<1 || !array_numbers(a[0],&v,&count) || !count) { free(v); return api->null(); }
    size_t best=0;
    for(size_t i=1;i<count;++i) if(v[i]<v[best]) best=i;
    free(v); return api->number((double)best);
}

static GSValue fn_info(GSValue *a, size_t n) {
    (void)a; (void)n;
    GSValue out=api->object();
    api->object_set(&out,"name",api->string("gs_compute"));
    api->object_set(&out,"version",api->string("2.1.0"));
    api->object_set(&out,"backend",api->string("native C CPU"));
    api->object_set(&out,"numeric_type",api->string("IEEE-754 double"));
    api->object_set(&out,"status",api->string("NumPy-inspired native numerical API: array construction and shape utilities, elementwise math, reductions, sorting, statistics, vectors, matrix algebra, linear systems, numerical calculus, unit conversion, and reproducible random sampling"));
    return out;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION) return (GSValue){0};
    api=native_api;
    GSValue m=api->object();
    api->object_set(&m,"info",api->native(fn_info));
    api->object_set(&m,"percent",api->native(fn_percent));
    api->object_set(&m,"percent_change",api->native(fn_percent_change));
    api->object_set(&m,"discount",api->native(fn_discount));
    api->object_set(&m,"tax",api->native(fn_tax));
    api->object_set(&m,"tip",api->native(fn_tip));
    api->object_set(&m,"compound",api->native(fn_compound));
    api->object_set(&m,"loan_payment",api->native(fn_loan_payment));
    api->object_set(&m,"clamp",api->native(fn_clamp));
    api->object_set(&m,"lerp",api->native(fn_lerp));
    api->object_set(&m,"map_range",api->native(fn_map_range));
    api->object_set(&m,"stats",api->native(fn_stats));
    api->object_set(&m,"sum",api->native(fn_sum));
    api->object_set(&m,"quadratic",api->native(fn_quadratic));
    api->object_set(&m,"convert",api->native(fn_convert));
    api->object_set(&m,"mean",api->native(fn_mean));
    api->object_set(&m,"variance",api->native(fn_variance));
    api->object_set(&m,"dot",api->native(fn_dot));
    api->object_set(&m,"vector_add",api->native(fn_vector_add));
    api->object_set(&m,"vector_sub",api->native(fn_vector_sub));
    api->object_set(&m,"vector_scale",api->native(fn_vector_scale));
    api->object_set(&m,"norm",api->native(fn_norm));
    api->object_set(&m,"matrix_add",api->native(fn_matrix_add));
    api->object_set(&m,"matrix_sub",api->native(fn_matrix_sub));
    api->object_set(&m,"matrix_determinant",api->native(fn_matrix_determinant));
    api->object_set(&m,"matrix_inverse",api->native(fn_matrix_inverse));
    api->object_set(&m,"matrix_vector",api->native(fn_matrix_vector));
    api->object_set(&m,"is_close",api->native(fn_is_close));
    api->object_set(&m,"is_null",api->native(fn_is_null));
    api->object_set(&m,"benchmark_stats",api->native(fn_benchmark_stats));
    api->object_set(&m,"transpose",api->native(fn_transpose));
    api->object_set(&m,"matmul",api->native(fn_matmul));
    api->object_set(&m,"zeros",api->native(fn_zeros));
    api->object_set(&m,"identity",api->native(fn_identity));
    api->object_set(&m,"solve",api->native(fn_solve));
    api->object_set(&m,"integrate",api->native(fn_integrate));
    api->object_set(&m,"differentiate",api->native(fn_differentiate));
    api->object_set(&m,"linspace",api->native(fn_linspace));
    api->object_set(&m,"random_seed",api->native(fn_random_seed));
    api->object_set(&m,"random",api->native(fn_random));
    api->object_set(&m,"random_array",api->native(fn_random_array));
    api->object_set(&m,"shape",api->native(fn_shape));
    api->object_set(&m,"flatten",api->native(fn_flatten));
    api->object_set(&m,"reshape",api->native(fn_reshape));
    api->object_set(&m,"full",api->native(fn_full));
    api->object_set(&m,"ones",api->native(fn_ones));
    api->object_set(&m,"arange",api->native(fn_arange));
    api->object_set(&m,"abs",api->native(fn_abs));
    api->object_set(&m,"sqrt",api->native(fn_sqrt));
    api->object_set(&m,"exp",api->native(fn_exp));
    api->object_set(&m,"log",api->native(fn_log));
    api->object_set(&m,"log10",api->native(fn_log10));
    api->object_set(&m,"sin",api->native(fn_sin));
    api->object_set(&m,"cos",api->native(fn_cos));
    api->object_set(&m,"tan",api->native(fn_tan));
    api->object_set(&m,"floor",api->native(fn_floor));
    api->object_set(&m,"ceil",api->native(fn_ceil));
    api->object_set(&m,"round",api->native(fn_round));
    api->object_set(&m,"negative",api->native(fn_negative));
    api->object_set(&m,"add",api->native(fn_add));
    api->object_set(&m,"subtract",api->native(fn_subtract));
    api->object_set(&m,"multiply",api->native(fn_multiply));
    api->object_set(&m,"divide",api->native(fn_divide));
    api->object_set(&m,"power",api->native(fn_power));
    api->object_set(&m,"maximum",api->native(fn_maximum));
    api->object_set(&m,"minimum",api->native(fn_minimum));
    api->object_set(&m,"cumsum",api->native(fn_cumsum));
    api->object_set(&m,"product",api->native(fn_product));
    api->object_set(&m,"std",api->native(fn_std));
    api->object_set(&m,"sort",api->native(fn_sort));
    api->object_set(&m,"clip",api->native(fn_clip));
    api->object_set(&m,"matrix_trace",api->native(fn_matrix_trace));
    api->object_set(&m,"matrix_scale",api->native(fn_matrix_scale));
    api->object_set(&m,"diag",api->native(fn_diag));
    api->object_set(&m,"eye",api->native(fn_eye));
    api->object_set(&m,"array_max",api->native(fn_array_max));
    api->object_set(&m,"array_min",api->native(fn_array_min));
    api->object_set(&m,"argmax",api->native(fn_argmax));
    api->object_set(&m,"argmin",api->native(fn_argmin));
    api->object_set(&m,"matrix_multiply",api->native(fn_matmul));
    api->object_set(&m,"prod",api->native(fn_product));
    api->object_set(&m,"var",api->native(fn_variance));
    return m;
}
