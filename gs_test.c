#include "module.h"
#include <math.h>
#include <string.h>

static const GSNativeAPI *api;
static GSValue assert_true(GSValue*a,size_t n){return api->boolean(n>0&&api->truthy(a[0]));}
static GSValue assert_equal(GSValue*a,size_t n){if(n<2)return api->boolean(0);if(api->number_value(a[0])==api->number_value(a[1]))return api->boolean(1);const char*x=api->cstring(a[0]),*y=api->cstring(a[1]);return api->boolean(x&&y&&!strcmp(x,y));}
static GSValue assert_near(GSValue*a,size_t n){if(n<3)return api->boolean(0);double x=api->number_value(a[0]),y=api->number_value(a[1]),t=fabs(api->number_value(a[2]));return api->boolean(isfinite(x)&&isfinite(y)&&isfinite(t)&&t>=0&&fabs(x-y)<=t);}
static GSValue assert_not_null(GSValue*a,size_t n){if(!n)return api->boolean(0);return api->boolean(api->truthy(a[0]));}
static GSValue result(GSValue*a,size_t n){GSValue o=api->object();api->object_set(&o,"passed",api->boolean(n>0&&api->truthy(a[0])));api->object_set(&o,"message",n>1?api->copy(a[1]):api->string("assertion"));return o;}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){api=native_api;GSValue m=api->object();api->object_set(&m,"assert_true",api->native(assert_true));api->object_set(&m,"assert_equal",api->native(assert_equal));api->object_set(&m,"assert_near",api->native(assert_near));api->object_set(&m,"assert_not_null",api->native(assert_not_null));api->object_set(&m,"result",api->native(result));return m;}
