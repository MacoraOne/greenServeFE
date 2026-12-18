#include "module.h"
#include <stdlib.h>
#include <math.h>

static const GSNativeAPI *api;
static int read_values(GSValue v,double **out,size_t *count){size_t n=api->array_count(v);if(!n||n>1000000)return 0;double*p=malloc(n*sizeof(double));if(!p)return 0;for(size_t i=0;i<n;i++){p[i]=api->number_value(api->array_get(v,i));if(!isfinite(p[i])){free(p);return 0;}}*out=p;*count=n;return 1;}
static GSValue sum_fn(GSValue*a,size_t n){double*p;size_t z;if(!n||!read_values(a[0],&p,&z))return api->null();double s=0;for(size_t i=0;i<z;i++)s+=p[i];free(p);return isfinite(s)?api->number(s):api->null();}
static GSValue mean_fn(GSValue*a,size_t n){double*p;size_t z;if(!n||!read_values(a[0],&p,&z))return api->null();double s=0;for(size_t i=0;i<z;i++)s+=p[i];free(p);return api->number(s/z);}
static int cmp(const void*x,const void*y){double a=*(const double*)x,b=*(const double*)y;return(a>b)-(a<b);}
static GSValue median_fn(GSValue*a,size_t n){double*p;size_t z;if(!n||!read_values(a[0],&p,&z))return api->null();qsort(p,z,sizeof(double),cmp);double m=z%2?p[z/2]:(p[z/2-1]+p[z/2])/2;free(p);return api->number(m);}
static GSValue variance_fn(GSValue*a,size_t n){double*p;size_t z;if(!n||!read_values(a[0],&p,&z))return api->null();double m=0;for(size_t i=0;i<z;i++)m+=p[i];m/=z;double s=0;for(size_t i=0;i<z;i++){double d=p[i]-m;s+=d*d;}free(p);return api->number(s/z);}
static GSValue minmax(GSValue*a,size_t n,int max){double*p;size_t z;if(!n||!read_values(a[0],&p,&z))return api->null();double x=p[0];for(size_t i=1;i<z;i++)if(max?p[i]>x:p[i]<x)x=p[i];free(p);return api->number(x);}
static GSValue min_fn(GSValue*a,size_t n){return minmax(a,n,0);}static GSValue max_fn(GSValue*a,size_t n){return minmax(a,n,1);}
static GSValue stddev_fn(GSValue*a,size_t n){GSValue v=variance_fn(a,n);double x=api->number_value(v);return x>=0?api->number(sqrt(x)):api->null();}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){api=native_api;GSValue m=api->object();api->object_set(&m,"sum",api->native(sum_fn));api->object_set(&m,"mean",api->native(mean_fn));api->object_set(&m,"median",api->native(median_fn));api->object_set(&m,"variance",api->native(variance_fn));api->object_set(&m,"stddev",api->native(stddev_fn));api->object_set(&m,"min",api->native(min_fn));api->object_set(&m,"max",api->native(max_fn));return m;}
