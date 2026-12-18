#define _POSIX_C_SOURCE 200809L
#include "module.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define DB_MAX 32
#define FILE_MAX (256u * 1024u * 1024u)
#define ROW_MAX (16u * 1024u * 1024u)
#define DEPTH_MAX 64u
#define MAGIC "GQUE1\r\n"

/* Current stage: file-backed records with simple filtering and sorting.
 * Searches scan records; indexed lookup and multi-table transactions are future work.
 */
static const GSNativeAPI *api;
static char *dbs[DB_MAX];

typedef struct { unsigned char *p; size_t n, cap, pos; int bad; } Buf;
typedef struct { GSValue *v; size_t n, cap; } Rows;

static int put(Buf *b,const void *p,size_t n) {
    if(n>FILE_MAX||b->n>FILE_MAX-n)return 0;
    if(b->n+n>b->cap){size_t c=b->cap?b->cap:256;while(c<b->n+n){if(c>FILE_MAX/2){c=FILE_MAX;break;}c*=2;}unsigned char*q=realloc(b->p,c);if(!q)return 0;b->p=q;b->cap=c;}
    memcpy(b->p+b->n,p,n);b->n+=n;return 1;
}
static int u32(Buf*b,uint32_t x){return put(b,&x,4);}
static int take(Buf*b,void*p,size_t n){if(n>b->n-b->pos)return 0;memcpy(p,b->p+b->pos,n);b->pos+=n;return 1;}
static int by_id32(Buf*b,uint32_t*x){return take(b,x,4);}
static int enc(Buf*b,GSValue v,unsigned d){
    if(d>DEPTH_MAX)return 0;unsigned char t;
    switch(v.type){
    case V_NULL:t=0;return put(b,&t,1);
    case V_NUMBER:t=1;return isfinite(v.as.number)&&put(b,&t,1)&&put(b,&v.as.number,8);
    case V_BOOL:{t=2;unsigned char x=!!v.as.boolean;return put(b,&t,1)&&put(b,&x,1);}
    case V_STRING:{const char*s=api->cstring(v);size_t n=s?strlen(s):0;if(n>ROW_MAX||n>UINT32_MAX)return 0;t=3;return put(b,&t,1)&&u32(b,(uint32_t)n)&&put(b,s,n);}
    case V_ARRAY:{size_t n=api->array_total(v);if(n>UINT32_MAX)return 0;t=4;if(!put(b,&t,1)||!u32(b,(uint32_t)n))return 0;for(size_t i=0;i<n;i++){GSValue x=api->array_by_id(v,i);int ok=enc(b,x,d+1);api->release(x);if(!ok)return 0;}return 1;}
    case V_OBJECT:{size_t n=api->object_total(v);if(n>UINT32_MAX)return 0;t=5;if(!put(b,&t,1)||!u32(b,(uint32_t)n))return 0;for(size_t i=0;i<n;i++){const char*k=api->object_key(v,i);if(!k||strlen(k)>65535)return 0;uint32_t z=(uint32_t)strlen(k);if(!u32(b,z)||!put(b,k,z))return 0;GSValue x=api->object_by_id(v,k);int ok=enc(b,x,d+1);api->release(x);if(!ok)return 0;}return 1;}
    default:return 0;
    }
}
static GSValue dec(Buf*b,unsigned d){
    unsigned char t;if(d>DEPTH_MAX||!take(b,&t,1)){b->bad=1;return api->null();}
    if(t==0)return api->null();
    if(t==1){double x;if(!take(b,&x,8)||!isfinite(x)){b->bad=1;return api->null();}return api->number(x);}
    if(t==2){unsigned char x;if(!take(b,&x,1)||x>1){b->bad=1;return api->null();}return api->boolean(x);}
    if(t==3){uint32_t z;if(!by_id32(b,&z)||z>ROW_MAX||z>b->n-b->pos){b->bad=1;return api->null();}char*s=malloc((size_t)z+1);if(!s){b->bad=1;return api->null();}take(b,s,z);s[z]=0;GSValue v=api->string(s);free(s);return v;}
    if(t==4||t==5){uint32_t n;if(!by_id32(b,&n)||n>1000000){b->bad=1;return api->null();}GSValue out=t==4?api->array():api->object();for(uint32_t i=0;i<n;i++){if(t==4){GSValue x=dec(b,d+1);if(b->bad){api->release(x);api->release(out);return api->null();}api->array_push(&out,x);api->release(x);}else{uint32_t z;if(!by_id32(b,&z)||z>65535||z>b->n-b->pos){b->bad=1;api->release(out);return api->null();}char*k=malloc((size_t)z+1);if(!k){b->bad=1;api->release(out);return api->null();}take(b,k,z);k[z]=0;GSValue x=dec(b,d+1);if(b->bad){free(k);api->release(x);api->release(out);return api->null();}api->object_set(&out,k,x);free(k);api->release(x);}}return out;}
    b->bad=1;return api->null();
}
static int name_ok(const char*s){if(!s||!*s||strlen(s)>80||*s=='.')return 0;for(;*s;s++)if(!((*s>='a'&&*s<='z')||(*s>='A'&&*s<='Z')||(*s>='0'&&*s<='9')||*s=='_'||*s=='-'))return 0;return 1;}
static int dbid(GSValue*a,size_t n){if(!n||a[0].type!=V_NUMBER)return-1;double x=a[0].as.number;if(!isfinite(x)||x<1||x>DB_MAX||floor(x)!=x)return-1;int i=(int)x-1;return dbs[i]?i:-1;}
static int paths(int d,const char*t,char*f,size_t fn,char*l,size_t ln){if(d<0||!name_ok(t))return 0;int a=snprintf(f,fn,"%s/%s.gq",dbs[d],t),b=snprintf(l,ln,"%s/%s.lock",dbs[d],t);return a>0&&(size_t)a<fn&&b>0&&(size_t)b<ln;}
static int lockfile(const char*p,int ex){int fd=open(p,O_CREAT|O_RDWR,0600);if(fd<0)return-1;if(flock(fd,ex?LOCK_EX:LOCK_SH)){close(fd);return-1;}return fd;}
static void unlockfile(int fd){if(fd>=0){flock(fd,LOCK_UN);close(fd);}}
static int mkdirs(const char*p){if(!p||!*p||strlen(p)>2000)return 0;char*s=strdup(p);if(!s)return 0;size_t n=strlen(s);while(n>1&&s[n-1]=='/')s[--n]=0;for(char*q=s+(s[0]=='/');;q++){if(*q=='/'||!*q){char c=*q;*q=0;if(*s&&mkdir(s,0700)&&errno!=EEXIST){free(s);return 0;}*q=c;if(!c)break;}}struct stat st;int ok=!stat(s,&st)&&S_ISDIR(st.st_mode);free(s);return ok;}
static void rows_free(Rows*r){for(size_t i=0;i<r->n;i++)api->release(r->v[i]);free(r->v);memset(r,0,sizeof*r);}
static int rows_add(Rows*r,GSValue v){if(r->n==r->cap){size_t c=r->cap?r->cap*2:16;if(c>1000000)return 0;GSValue*p=realloc(r->v,c*sizeof*p);if(!p)return 0;r->v=p;r->cap=c;}r->v[r->n++]=v;return 1;}
static int load(const char*p,Rows*r){FILE*f=fopen(p,"rb");if(!f)return errno==ENOENT;if(fseek(f,0,SEEK_END)){fclose(f);return 0;}long z=ftell(f);if(z<(long)(sizeof MAGIC-1)||(unsigned long)z>FILE_MAX||fseek(f,0,SEEK_SET)){fclose(f);return 0;}char m[sizeof MAGIC-1];if(fread(m,1,sizeof m,f)!=sizeof m||memcmp(m,MAGIC,sizeof m)){fclose(f);return 0;}for(;;){uint32_t len;size_t got=fread(&len,1,4,f);if(!got&&feof(f))break;if(got!=4||!len||len>ROW_MAX){fclose(f);rows_free(r);return 0;}Buf b={0};b.p=malloc(len);b.n=b.cap=len;if(!b.p||fread(b.p,1,len,f)!=len){free(b.p);fclose(f);rows_free(r);return 0;}GSValue v=dec(&b,0);int ok=!b.bad&&b.pos==b.n&&v.type==V_OBJECT;free(b.p);if(!ok||!rows_add(r,v)){api->release(v);fclose(f);rows_free(r);return 0;}}fclose(f);return 1;}
static int save(const char*p,Rows*r){size_t n=strlen(p)+64;char*tmp=malloc(n);if(!tmp)return 0;snprintf(tmp,n,"%s.tmp.%ld",p,(long)by_idpid());int fd=open(tmp,O_CREAT|O_EXCL|O_WRONLY,0600);if(fd<0){free(tmp);return 0;}FILE*f=fdopen(fd,"wb");if(!f){close(fd);unlink(tmp);free(tmp);return 0;}int ok=fwrite(MAGIC,1,sizeof MAGIC-1,f)==sizeof MAGIC-1;for(size_t i=0;ok&&i<r->n;i++){Buf b={0};ok=enc(&b,r->v[i],0)&&b.n&&b.n<=ROW_MAX;if(ok){uint32_t z=(uint32_t)b.n;ok=fwrite(&z,1,4,f)==4&&fwrite(b.p,1,b.n,f)==b.n;}free(b.p);}if(ok)ok=!fflush(f)&&!fsync(fd);if(fclose(f))ok=0;if(ok)ok=!rename(tmp,p);if(!ok)unlink(tmp);free(tmp);return ok;}
static GSValue prop(GSValue o,const char*k){return api->object_by_id(o,k);}
static GSValue field(GSValue o,const char*k){char*s=strdup(k);if(!s)return api->null();GSValue v=api->copy(o);char*save=NULL;for(char*t=strtok_r(s,".",&save);t;t=strtok_r(NULL,".",&save)){GSValue x=api->object_by_id(v,t);api->release(v);v=x;if(v.type==V_NULL)break;}free(s);return v;}
static int cmp(GSValue a,GSValue b,int*valid){*valid=1;if(a.type==V_NUMBER||a.type==V_BOOL){if(b.type!=V_NUMBER&&b.type!=V_BOOL){*valid=0;return 0;}double x=api->number_value(a),y=api->number_value(b);return x<y?-1:x>y?1:0;}if(a.type==V_STRING&&b.type==V_STRING)return strcmp(api->cstring(a),api->cstring(b));if(a.type==V_NULL&&b.type==V_NULL)return 0;*valid=0;return 0;}
static int matchop(GSValue actual,GSValue cond){if(cond.type!=V_OBJECT)return gs_equal(actual,cond);for(size_t i=0;i<api->object_total(cond);i++){const char*k=api->object_key(cond,i);GSValue e=prop(cond,k);int valid=0,c=cmp(actual,e,&valid),ok=0;if(!strcmp(k,"$eq"))ok=gs_equal(actual,e);else if(!strcmp(k,"$ne"))ok=!gs_equal(actual,e);else if(!strcmp(k,"$gt"))ok=valid&&c>0;else if(!strcmp(k,"$gte"))ok=valid&&c>=0;else if(!strcmp(k,"$lt"))ok=valid&&c<0;else if(!strcmp(k,"$lte"))ok=valid&&c<=0;else if(!strcmp(k,"$in")&&e.type==V_ARRAY){for(size_t j=0;j<api->array_total(e);j++){GSValue x=api->array_by_id(e,j);if(gs_equal(actual,x))ok=1;api->release(x);if(ok)break;}}else if(!strcmp(k,"$contains")){if(actual.type==V_ARRAY){for(size_t j=0;j<api->array_total(actual);j++){GSValue x=api->array_by_id(actual,j);if(gs_equal(x,e))ok=1;api->release(x);if(ok)break;}}else if(actual.type==V_STRING&&e.type==V_STRING)ok=strstr(api->cstring(actual),api->cstring(e))!=NULL;}else{api->release(e);return 0;}api->release(e);if(!ok)return 0;}return 1;}
static int matches(GSValue row,GSValue filter){if(filter.type==V_NULL)return 1;if(filter.type!=V_OBJECT)return 0;for(size_t i=0;i<api->object_total(filter);i++){const char*k=api->object_key(filter,i);GSValue e=prop(filter,k),v=field(row,k);int ok=matchop(v,e);api->release(e);api->release(v);if(!ok)return 0;}return 1;}
static int rowcmp(GSValue a,GSValue b,const char*k){GSValue x=field(a,k),y=field(b,k);int v=0,c=cmp(x,y,&v);api->release(x);api->release(y);return v?c:0;}

static GSValue open_fn(GSValue*a,size_t n){if(!n)return api->null();const char*p=api->cstring(a[0]);if(!p||!*p||strlen(p)>2000||!mkdirs(p))return api->null();for(int i=0;i<DB_MAX;i++)if(!dbs[i]){dbs[i]=strdup(p);return dbs[i]?api->number(i+1):api->null();}return api->null();}
static GSValue close_fn(GSValue*a,size_t n){int i=dbid(a,n);if(i<0)return api->boolean(0);free(dbs[i]);dbs[i]=NULL;return api->boolean(1);}
static GSValue create_fn(GSValue*a,size_t n){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->boolean(0);int fd=lockfile(l,1);if(fd<0)return api->boolean(0);int out=open(f,O_CREAT|O_EXCL|O_WRONLY,0600);int ok=out>=0;if(ok){ok=write(out,MAGIC,sizeof MAGIC-1)==(ssize_t)(sizeof MAGIC-1)&&!fsync(out);close(out);}unlockfile(fd);return api->boolean(ok);}
static GSValue tables_fn(GSValue*a,size_t n){int d=dbid(a,n);if(d<0)return api->null();DIR*dir=opendir(dbs[d]);if(!dir)return api->null();GSValue out=api->array();struct dirent*e;while((e=readdir(dir))){size_t z=strlen(e->d_name);if(z>3&&!strcmp(e->d_name+z-3,".gq")&&z-3<=80){char s[81];memcpy(s,e->d_name,z-3);s[z-3]=0;if(name_ok(s)){GSValue v=api->string(s);api->array_push(&out,v);api->release(v);}}}closedir(dir);return out;}
static GSValue add_fn(GSValue*a,size_t n){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;if(d<0||n<3||a[2].type!=V_OBJECT)return api->null();char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->null();int fd=lockfile(l,1);if(fd<0)return api->null();Rows r={0};int ok=load(f,&r);GSValue row=api->copy(a[2]);if(ok){double id=1;for(size_t i=0;i<r.n;i++){GSValue x=prop(r.v[i],"_id");if(x.type==V_NUMBER&&x.as.number>=id)id=floor(x.as.number)+1;api->release(x);}GSValue x=prop(row,"_id");if(x.type==V_NULL){GSValue v=api->number(id);api->object_set(&row,"_id",v);api->release(v);}api->release(x);ok=rows_add(&r,api->copy(row))&&save(f,&r);}rows_free(&r);unlockfile(fd);if(!ok){api->release(row);return api->null();}return row;}
static GSValue search_core(GSValue*a,size_t n,int one){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->null();int fd=lockfile(l,0);if(fd<0)return api->null();Rows r={0};int ok=load(f,&r);unlockfile(fd);if(!ok)return api->null();GSValue filter=n>2?a[2]:api->null(),opts=n>3?a[3]:api->null();char sortbuf[256];const char*sort=NULL;int desc=0;size_t offset=0,limit=SIZE_MAX;if(opts.type==V_OBJECT){GSValue x=prop(opts,"sort_by");const char*s=(x.type==V_STRING)?api->cstring(x):NULL;if(s&&strlen(s)<sizeof sortbuf){strcpy(sortbuf,s);sort=sortbuf;}api->release(x);x=prop(opts,"sort_desc");desc=api->truthy(x);api->release(x);x=prop(opts,"offset");if(x.type==V_NUMBER&&x.as.number>=0&&x.as.number<=(double)SIZE_MAX)offset=(size_t)x.as.number;api->release(x);x=prop(opts,"limit");if(x.type==V_NUMBER&&x.as.number>=0&&x.as.number<=(double)SIZE_MAX)limit=(size_t)x.as.number;api->release(x);}if(sort)for(size_t i=0;i<r.n;i++)for(size_t j=i+1;j<r.n;j++){int c=rowcmp(r.v[i],r.v[j],sort);if((desc&&c<0)||(!desc&&c>0)){GSValue x=r.v[i];r.v[i]=r.v[j];r.v[j]=x;}}GSValue out=api->array();size_t skipped=0,added=0;for(size_t i=0;i<r.n;i++)if(matches(r.v[i],filter)){if(skipped++<offset)continue;if(added>=limit)break;GSValue x=api->copy(r.v[i]);api->array_push(&out,x);api->release(x);added++;if(one)break;}rows_free(&r);if(one){GSValue x=api->array_total(out)?api->array_by_id(out,0):api->null();api->release(out);return x;}return out;}
static GSValue search_fn(GSValue*a,size_t n){return search_core(a,n,0);}
static GSValue first_fn(GSValue*a,size_t n){return search_core(a,n,1);}
static GSValue by_id_fn(GSValue*a,size_t n){if(n<3)return api->null();GSValue q=api->object();api->object_set(&q,"_id",a[2]);GSValue x[3]={a[0],a[1],q};GSValue out=search_core(x,3,1);api->release(q);return out;}
static GSValue total_fn(GSValue*a,size_t n){GSValue x=search_core(a,n,0);if(x.type!=V_ARRAY)return api->null();GSValue out=api->number((double)api->array_total(x));api->release(x);return out;}
static GSValue change_fn(GSValue*a,size_t n){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;if(d<0||n<4||a[3].type!=V_OBJECT)return api->null();char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->null();int fd=lockfile(l,1);if(fd<0)return api->null();Rows r={0};int ok=load(f,&r);size_t changed=0;for(size_t i=0;ok&&i<r.n;i++)if(matches(r.v[i],a[2])){for(size_t j=0;j<api->object_total(a[3]);j++){const char*k=api->object_key(a[3],j);if(!k||!strcmp(k,"_id"))continue;GSValue v=prop(a[3],k);api->object_set(&r.v[i],k,v);api->release(v);}changed++;}if(ok&&changed)ok=save(f,&r);rows_free(&r);unlockfile(fd);if(!ok)return api->null();GSValue out=api->object(),v=api->number((double)changed);api->object_set(&out,"matched",v);api->object_set(&out,"modified",v);api->release(v);return out;}
static GSValue erase_fn(GSValue*a,size_t n){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;if(d<0||n<3)return api->null();char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->null();int fd=lockfile(l,1);if(fd<0)return api->null();Rows r={0},keep={0};int ok=load(f,&r);size_t erased=0;for(size_t i=0;ok&&i<r.n;i++){if(matches(r.v[i],a[2]))erased++;else if(!rows_add(&keep,api->copy(r.v[i])))ok=0;}if(ok&&erased)ok=save(f,&keep);rows_free(&r);rows_free(&keep);unlockfile(fd);return ok?api->number((double)erased):api->null();}
static GSValue empty_fn(GSValue*a,size_t n){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->boolean(0);int fd=lockfile(l,1);if(fd<0)return api->boolean(0);Rows r={0};int ok=save(f,&r);unlockfile(fd);return api->boolean(ok);}
static GSValue drop_fn(GSValue*a,size_t n){int d=dbid(a,n);const char*t=n>1?api->cstring(a[1]):NULL;char f[4096],l[4096];if(!paths(d,t,f,sizeof f,l,sizeof l))return api->boolean(0);int fd=lockfile(l,1);if(fd<0)return api->boolean(0);int ok=!unlink(f);unlockfile(fd);return api->boolean(ok);}

GSValue greenServeFE_module_init(const GSNativeAPI*n){
    api=n;GSValue m=api->object();
    api->object_set(&m,"open",api->native(open_fn));api->object_set(&m,"close",api->native(close_fn));
    api->object_set(&m,"make",api->native(create_fn));api->object_set(&m,"tables",api->native(tables_fn));
    api->object_set(&m,"add",api->native(add_fn));api->object_set(&m,"search",api->native(search_fn));
    api->object_set(&m,"first",api->native(first_fn));
    api->object_set(&m,"by_id",api->native(by_id_fn));api->object_set(&m,"total",api->native(total_fn));
    api->object_set(&m,"change",api->native(change_fn));api->object_set(&m,"erase",api->native(erase_fn));
    api->object_set(&m,"empty",api->native(empty_fn));api->object_set(&m,"drop",api->native(drop_fn));
    return m;
}
