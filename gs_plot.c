#include "module.h"
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

static const GSNativeAPI *api;
static GSValue line_svg(GSValue*a,size_t n){if(!n)return api->null();GSValue arr=a[0];size_t count=api->array_count(arr);if(count<2||count>1000)return api->null();double*v=calloc(count,sizeof(double));if(!v)return api->null();double lo=INFINITY,hi=-INFINITY;for(size_t i=0;i<count;i++){v[i]=api->number_value(api->array_get(arr,i));if(!isfinite(v[i])){free(v);return api->null();}if(v[i]<lo)lo=v[i];if(v[i]>hi)hi=v[i];}if(hi==lo)hi=lo+1;size_t cap=512+count*48;char*out=malloc(cap);if(!out){free(v);return api->null();}size_t p=(size_t)snprintf(out,cap,"<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"640\" height=\"360\" viewBox=\"0 0 640 360\"><rect width=\"640\" height=\"360\" fill=\"white\"/><path d=\"M40 20V320H620\" fill=\"none\" stroke=\"#333\"/><path d=\"");for(size_t i=0;i<count;i++){double x=40+580.0*i/(count-1),y=320-280.0*(v[i]-lo)/(hi-lo);int z=snprintf(out+p,cap-p,"%s%.2f,%.2f",i?" L":"M",x,y);if(z<0||(size_t)z>=cap-p)break;p+=(size_t)z;}snprintf(out+p,cap-p,"\" fill=\"none\" stroke=\"#1769aa\" stroke-width=\"3\"/></svg>");GSValue r=api->string(out);free(out);free(v);return r;}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){api=native_api;GSValue m=api->object();api->object_set(&m,"line_svg",api->native(line_svg));return m;}
