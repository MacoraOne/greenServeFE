#include "module.h"
#include <string.h>

static const GSNativeAPI *api;
static GSValue version(GSValue*a,size_t n){(void)a;(void)n;return api->string("1.0.0");}
static GSValue abi(GSValue*a,size_t n){(void)a;(void)n;return api->number(GSFE_MODULE_ABI_VERSION);}
static GSValue has(GSValue*a,size_t n){if(n<1)return api->boolean(0);const char*s=api->cstring(a[0]);if(!s)return api->boolean(0);static const char*names[]={"numbers","strings","arrays","objects","native_modules","json","regex","xml","yaml","plot","statistics","testing"};for(size_t i=0;i<sizeof(names)/sizeof(names[0]);i++)if(!strcmp(s,names[i]))return api->boolean(1);return api->boolean(0);}
static GSValue info(GSValue*a,size_t n){(void)a;(void)n;GSValue o=api->object();api->object_set(&o,"module",api->string("gs_compat"));api->object_set(&o,"version",api->string("1.0.0"));api->object_set(&o,"module_abi",api->number(GSFE_MODULE_ABI_VERSION));api->object_set(&o,"runtime",api->string("greenServeFE"));return o;}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){api=native_api;GSValue m=api->object();api->object_set(&m,"version",api->native(version));api->object_set(&m,"abi_version",api->native(abi));api->object_set(&m,"has_feature",api->native(has));api->object_set(&m,"info",api->native(info));return m;}
