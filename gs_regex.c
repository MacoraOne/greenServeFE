#include "module.h"
#include <regex.h>
#include <stdlib.h>
#include <string.h>

static const GSNativeAPI *api;
static GSValue regex_match(GSValue*a,size_t n){
 if(n<2)return api->null(); const char *s=api->cstring(a[0]),*p=api->cstring(a[1]); if(!s||!p)return api->null();
 regex_t re; if(regcomp(&re,p,REG_EXTENDED)!=0)return api->null(); int rc=regexec(&re,s,0,NULL,0); regfree(&re); return api->boolean(rc==0);
}
static GSValue regex_test(GSValue*a,size_t n){return regex_match(a,n);}
static GSValue regex_replace(GSValue*a,size_t n){
 if(n<3)return api->null(); const char*s=api->cstring(a[0]),*p=api->cstring(a[1]),*r=api->cstring(a[2]); if(!s||!p||!r)return api->null();
 regex_t re; if(regcomp(&re,p,REG_EXTENDED)!=0)return api->null(); regmatch_t m; int rc=regexec(&re,s,1,&m,0); if(rc||m.rm_so<0){regfree(&re);return api->string(s);}
 size_t pre=(size_t)m.rm_so, hit=(size_t)(m.rm_eo-m.rm_so), rn=strlen(r), tail=strlen(s)-(size_t)m.rm_eo, total=pre+rn+tail;
 char*out=malloc(total+1); if(!out){regfree(&re);return api->null();} memcpy(out,s,pre);memcpy(out+pre,r,rn);memcpy(out+pre+rn,s+m.rm_eo,tail);out[total]=0;
 GSValue v=api->string(out);free(out);regfree(&re);return v;
}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){api=native_api;GSValue m=api->object();api->object_set(&m,"match",api->native(regex_match));api->object_set(&m,"test",api->native(regex_test));api->object_set(&m,"replace_first",api->native(regex_replace));return m;}
