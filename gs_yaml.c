#include "module.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static const GSNativeAPI *api;
static char *trim(char *s){while(isspace((unsigned char)*s))s++;char*e=s+strlen(s);while(e>s&&isspace((unsigned char)e[-1]))*--e=0;return s;}
static GSValue scalar(char *s){s=trim(s);size_t n=strlen(s);if(n>=2&&((s[0]=='"'&&s[n-1]=='"')||(s[0]=='\''&&s[n-1]=='\''))){s[n-1]=0;return api->string(s+1);}if(!strcmp(s,"true"))return api->boolean(1);if(!strcmp(s,"false"))return api->boolean(0);if(!strcmp(s,"null")||!strcmp(s,"~"))return api->null();char*end;double d=strtod(s,&end);if(n&&end!=s&&!*end)return api->number(d);return api->string(s);}
static GSValue yaml_parse(GSValue*a,size_t n){if(!n)return api->null();const char*src=api->cstring(a[0]);if(!src)return api->null();char*copy=strdup(src);if(!copy)return api->null();GSValue obj=api->object();char*save=NULL;for(char*line=strtok_r(copy,"\n",&save);line;line=strtok_r(NULL,"\n",&save)){char*t=trim(line);if(!*t||*t=='#'||*t=='-'||*t=='['||*t=='{')continue;char*colon=strchr(t,':');if(!colon)continue;*colon=0;char*k=trim(t);char*v=trim(colon+1);if(!*k)continue;char*comment=strstr(v," #");if(comment)*comment=0;api->object_set(&obj,k,scalar(v));}free(copy);return obj;}
static GSValue yaml_stringify(GSValue*a,size_t n){if(!n)return api->null();GSValue o=a[0];size_t count=api->object_count(o);size_t cap=128+count*640;char*out=calloc(cap,1);if(!out)return api->null();size_t used=0;for(size_t i=0;i<count;i++){const char*k=api->object_key(o,i);if(!k)continue;GSValue v=api->object_get(o,k);char val[512];const char*s=api->cstring(v);if(s)snprintf(val,sizeof val,"%s",s);else snprintf(val,sizeof val,"%.15g",api->number_value(v));int z=snprintf(out+used,cap-used,"%s: %s\n",k,val);if(z<0||(size_t)z>=cap-used)break;used+=(size_t)z;}GSValue r=api->string(out);free(out);return r;}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){api=native_api;GSValue m=api->object();api->object_set(&m,"parse",api->native(yaml_parse));api->object_set(&m,"stringify",api->native(yaml_stringify));return m;}
