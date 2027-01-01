#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "module.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define FS_COPY_CHUNK (64u * 1024u)

static GSNativeAPI api;

/* The filesystem module copies the native API table; use its allocator
 * only when the complete optional memory extension is available. */
static int module_memory_ready(void) {
    return api.memory.abi_version == GSFE_MEMORY_API_VERSION &&
        api.memory.struct_size >= offsetof(GSMemoryAPI, deallocate) + sizeof(api.memory.deallocate) &&
        api.memory.allocate && api.memory.reallocate && api.memory.deallocate;
}
static void *module_alloc(size_t size) {
    return module_memory_ready() ? api.memory.allocate(size) : malloc(size);
}
static void *module_realloc(void *ptr, size_t size) {
    return module_memory_ready() ? api.memory.reallocate(ptr, size) : realloc(ptr, size);
}
static void module_free(void *ptr) {
    if (!ptr) return;
    if (module_memory_ready()) api.memory.deallocate(ptr);
    else free(ptr);
}
static char *module_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *copy = module_alloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}


/* Keep a private copy of the ABI table: the VM passes its table by value
   during initialization and native callbacks may run after that call. */
static const char *path_arg(GSValue *a, size_t n, size_t i) {
    return i < n ? api.cstring(a[i]) : NULL;
}
static double number_arg(GSValue *a, size_t n, size_t i, double fallback) {
    return i < n && a[i].type == V_NUMBER ? api.number_value(a[i]) : fallback;
}
static mode_t mode_arg(GSValue *a, size_t n, size_t i, mode_t fallback) {
    double x = number_arg(a, n, i, (double)fallback);
    if (x < 0 || x > 07777) return fallback;
    return (mode_t)x;
}
static GSValue boolean(int ok) { return api.boolean(ok != 0); }
static GSValue error_object(const char *operation) {
    GSValue out = api.object();
    api.object_set(&out, "ok", api.boolean(0));
    api.object_set(&out, "operation", api.string(operation));
    api.object_set(&out, "error", api.string(strerror(errno)));
    api.object_set(&out, "errno", api.number((double)errno));
    return out;
}
static int grow_buffer(char **buf, size_t *cap, size_t need) {
    if (need <= *cap) return 1;
    size_t next = *cap ? *cap : 4096;
    while (next < need) {
        if (next > SIZE_MAX / 2) { next = need; break; }
        next *= 2;
    }
    char *p = module_realloc(*buf, next);
    if (!p) return 0;
    *buf = p; *cap = next;
    return 1;
}
static int write_all(int fd, const unsigned char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return 0;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 1;
}
static int copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return 0;
    struct stat st;
    if (fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
        int saved = errno ? errno : EINVAL; close(in); errno = saved; return 0;
    }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (out < 0) { int saved = errno; close(in); errno = saved; return 0; }
    unsigned char buf[FS_COPY_CHUNK];
    int ok = 1;
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { ok = 0; break; }
        if (r == 0) break;
        if (!write_all(out, buf, (size_t)r)) { ok = 0; break; }
    }
    if (close(in) != 0) ok = 0;
    if (close(out) != 0) ok = 0;
    return ok;
}
static int mkdirs_path(const char *path, mode_t mode) {
    if (!path || !*path) { errno = EINVAL; return 0; }
    char *copy = module_strdup(path);
    if (!copy) return 0;
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/') copy[--len] = 0;
    for (char *p = copy + (copy[0] == '/' ? 1 : 0); ; p++) {
        if (*p == '/' || *p == 0) {
            char saved = *p; *p = 0;
            if (*copy && mkdir(copy, mode) != 0 && errno != EEXIST) {
                module_free(copy); return 0;
            }
            if (*copy) {
                struct stat st;
                if (stat(copy, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    if (errno == 0) errno = ENOTDIR;
                    module_free(copy); return 0;
                }
            }
            *p = saved;
            if (!saved) break;
        }
    }
    module_free(copy);
    return 1;
}
static GSValue exists_fn(GSValue *a, size_t n) {
    const char *p = path_arg(a,n,0); struct stat st;
    return boolean(p && stat(p,&st)==0);
}
static GSValue is_file_fn(GSValue *a, size_t n) {
    const char *p=path_arg(a,n,0); struct stat st;
    return boolean(p && stat(p,&st)==0 && S_ISREG(st.st_mode));
}
static GSValue is_dir_fn(GSValue *a, size_t n) {
    const char *p=path_arg(a,n,0); struct stat st;
    return boolean(p && stat(p,&st)==0 && S_ISDIR(st.st_mode));
}
static GSValue is_symlink_fn(GSValue *a, size_t n) {
    const char *p=path_arg(a,n,0); struct stat st;
    return boolean(p && lstat(p,&st)==0 && S_ISLNK(st.st_mode));
}
static GSValue access_fn(GSValue *a, size_t n) {
    const char *p=path_arg(a,n,0); const char *m=path_arg(a,n,1);
    if (!p || !m) return boolean(0);
    int mode=F_OK;
    if (!strcmp(m,"read")) mode=R_OK;
    else if (!strcmp(m,"write")) mode=W_OK;
    else if (!strcmp(m,"execute")) mode=X_OK;
    else if (strcmp(m,"exists")) return boolean(0);
    return boolean(access(p,mode)==0);
}
static void add_stat_fields(GSValue *out, const struct stat *st) {
    const char *kind=S_ISREG(st->st_mode)?"file":S_ISDIR(st->st_mode)?"directory":
        S_ISLNK(st->st_mode)?"symlink":S_ISCHR(st->st_mode)?"character":
        S_ISBLK(st->st_mode)?"block":S_ISFIFO(st->st_mode)?"fifo":
        S_ISSOCK(st->st_mode)?"socket":"unknown";
    api.object_set(out,"ok",api.boolean(1));
    api.object_set(out,"type",api.string(kind));
    api.object_set(out,"size",api.number((double)st->st_size));
    api.object_set(out,"mode",api.number((double)(st->st_mode & 07777)));
    api.object_set(out,"permissions",api.number((double)(st->st_mode & 07777)));
    api.object_set(out,"uid",api.number((double)st->st_uid));
    api.object_set(out,"gid",api.number((double)st->st_gid));
    api.object_set(out,"inode",api.number((double)st->st_ino));
    api.object_set(out,"device",api.number((double)st->st_dev));
    api.object_set(out,"links",api.number((double)st->st_nlink));
    api.object_set(out,"blocks",api.number((double)st->st_blocks));
    api.object_set(out,"atime",api.number((double)st->st_atime));
    api.object_set(out,"mtime",api.number((double)st->st_mtime));
    api.object_set(out,"ctime",api.number((double)st->st_ctime));
}
static GSValue stat_common(GSValue *a,size_t n,int follow) {
    const char *p=path_arg(a,n,0); struct stat st;
    if (!p) { errno=EINVAL; return error_object(follow?"stat":"lstat"); }
    if ((follow?stat(p,&st):lstat(p,&st))!=0) return error_object(follow?"stat":"lstat");
    GSValue out=api.object(); add_stat_fields(&out,&st); return out;
}
static GSValue stat_fn(GSValue*a,size_t n){return stat_common(a,n,1);}
static GSValue lstat_fn(GSValue*a,size_t n){return stat_common(a,n,0);}
static GSValue list_fn(GSValue*a,size_t n) {
    const char *p=path_arg(a,n,0); if(!p){errno=EINVAL;return error_object("list");}
    DIR*d=opendir(p); if(!d)return error_object("list");
    GSValue out=api.array(); struct dirent *e;
    errno=0;
    while((e=readdir(d))!=NULL) {
        if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;
        api.array_push(&out,api.string(e->d_name));
    }
    int saved=errno; if(closedir(d)!=0 && !saved)saved=errno;
    if(saved){api.release(out);errno=saved;return error_object("list");}
    return out;
}
static GSValue mkdir_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); mode_t m=mode_arg(a,n,1,0755);
    return boolean(p && mkdir(p,m)==0);
}
static GSValue mkdirs_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); mode_t m=mode_arg(a,n,1,0755);
    return boolean(p && mkdirs_path(p,m));
}
static GSValue rmdir_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); return boolean(p && rmdir(p)==0);
}
static GSValue unlink_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); return boolean(p && unlink(p)==0);
}
static GSValue remove_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); return boolean(p && remove(p)==0);
}
static GSValue rename_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0),*q=path_arg(a,n,1);
    return boolean(p&&q&&rename(p,q)==0);
}
static GSValue copy_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0),*q=path_arg(a,n,1);
    return boolean(p&&q&&copy_file(p,q));
}
static GSValue move_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0),*q=path_arg(a,n,1);
    if(!p||!q)return boolean(0);
    if(rename(p,q)==0)return boolean(1);
    if(errno!=EXDEV)return boolean(0);
    struct stat st;
    if(lstat(p,&st)!=0||!S_ISREG(st.st_mode)){errno=ENOTSUP;return boolean(0);}
    if(!copy_file(p,q))return boolean(0);
    return boolean(unlink(p)==0);
}
static GSValue chmod_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); mode_t m=mode_arg(a,n,1,0);
    return boolean(p&&n>1&&chmod(p,m)==0);
}
static GSValue touch_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); if(!p)return boolean(0);
    int fd=open(p,O_WRONLY|O_CREAT,0666); if(fd<0)return boolean(0);
    int ok=close(fd)==0; if(ok)ok=utimensat(AT_FDCWD,p,NULL,0)==0;
    return boolean(ok);
}
static GSValue truncate_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); double z=number_arg(a,n,1,-1);
    if(!p||n<2||z<0||z>(double)INT64_MAX)return boolean(0);
    return boolean(truncate(p,(off_t)z)==0);
}
static GSValue read_text_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0); if(!p)return api.null();
    int fd=open(p,O_RDONLY); if(fd<0)return api.null();
    char *buf=NULL; size_t len=0,cap=0; unsigned char chunk[FS_COPY_CHUNK];
    for(;;) {
        ssize_t r=read(fd,chunk,sizeof chunk);
        if(r<0&&errno==EINTR)continue;
        if(r<0){module_free(buf);close(fd);return api.null();}
        if(r==0)break;
        if ((size_t)r > SIZE_MAX - len - 1) { module_free(buf); close(fd); errno = EOVERFLOW; return api.null(); }
        if (!grow_buffer(&buf, &cap, len + (size_t)r + 1)) { module_free(buf); close(fd); return api.null(); }
        memcpy(buf+len,chunk,(size_t)r);len+=(size_t)r;
    }
    if(close(fd)!=0){module_free(buf);return api.null();}
    if(!buf){buf=module_alloc(1);if(!buf)return api.null();}
    buf[len]=0; GSValue out=api.string(buf);module_free(buf);return out;
}
static GSValue write_text_common(GSValue*a,size_t n,int append) {
    const char*p=path_arg(a,n,0),*s=path_arg(a,n,1);
    if(!p||!s)return boolean(0);
    int flags=O_WRONLY|O_CREAT|(append?O_APPEND:O_TRUNC);
    int fd=open(p,flags,0666); if(fd<0)return boolean(0);
    size_t z=strlen(s); int ok=write_all(fd,(const unsigned char*)s,z);
    if(fsync(fd)!=0)ok=0; if(close(fd)!=0)ok=0; return boolean(ok);
}
static GSValue write_text_fn(GSValue*a,size_t n){return write_text_common(a,n,0);}
static GSValue append_text_fn(GSValue*a,size_t n){return write_text_common(a,n,1);}
static GSValue read_hex_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0);if(!p)return api.null();
    int fd=open(p,O_RDONLY);if(fd<0)return api.null();
    size_t cap=4096,len=0;unsigned char *buf=module_alloc(cap);if(!buf){close(fd);return api.null();}
    for(;;){
        if(len==cap){
            if(cap>SIZE_MAX/2){module_free(buf);close(fd);errno=EOVERFLOW;return api.null();}
            size_t nc=cap*2;unsigned char*t=module_realloc(buf,nc);
            if(!t){module_free(buf);close(fd);return api.null();}buf=t;cap=nc;
        }
        ssize_t r=read(fd,buf+len,cap-len);if(r<0&&errno==EINTR)continue;
        if(r<0){module_free(buf);close(fd);return api.null();}if(!r)break;
        if((size_t)r>SIZE_MAX-len){module_free(buf);close(fd);errno=EOVERFLOW;return api.null();}
        len+=(size_t)r;
    }
    close(fd);if(len>(SIZE_MAX-1)/2){module_free(buf);return api.null();}
    char *hex=module_alloc(len*2+1);if(!hex){module_free(buf);return api.null();}
    static const char h[]="0123456789abcdef";for(size_t i=0;i<len;i++){hex[i*2]=h[buf[i]>>4];hex[i*2+1]=h[buf[i]&15];}hex[len*2]=0;
    GSValue out=api.string(hex);module_free(hex);module_free(buf);return out;
}
static int hex_value(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;}
static GSValue write_hex_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0),*s=path_arg(a,n,1);if(!p||!s)return boolean(0);
    size_t z=strlen(s);if((z&1))return boolean(0);
    unsigned char *buf=module_alloc(z/2?z/2:1);if(!buf)return boolean(0);
    for(size_t i=0;i<z;i+=2){int hi=hex_value(s[i]),lo=hex_value(s[i+1]);if(hi<0||lo<0){module_free(buf);return boolean(0);}buf[i/2]=(unsigned char)((hi<<4)|lo);}
    int fd=open(p,O_WRONLY|O_CREAT|O_TRUNC,0666);if(fd<0){module_free(buf);return boolean(0);}
    int ok=write_all(fd,buf,z/2);if(fsync(fd)!=0)ok=0;if(close(fd)!=0)ok=0;module_free(buf);return boolean(ok);
}
static GSValue readlink_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0);if(!p)return api.null();
    size_t cap=256;for(;;){if(cap==SIZE_MAX)return api.null();char*b=module_alloc(cap+1);if(!b)return api.null();ssize_t z=readlink(p,b,cap);if(z<0){module_free(b);return api.null();}if((size_t)z<cap){b[z]=0;GSValue out=api.string(b);module_free(b);return out;}module_free(b);if(cap>SIZE_MAX/2)return api.null();cap*=2;}
}
static GSValue symlink_fn(GSValue*a,size_t n) {
    const char*target=path_arg(a,n,0),*linkpath=path_arg(a,n,1);
    return boolean(target&&linkpath&&symlink(target,linkpath)==0);
}
static GSValue realpath_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0);if(!p)return api.null();
    char*b=realpath(p,NULL);if(!b)return api.null();GSValue out=api.string(b);free(b);return out;
}
static GSValue cwd_fn(GSValue*a,size_t n) {
    (void)a;(void)n;size_t cap=256;
    for(;;){char*b=module_alloc(cap);if(!b)return api.null();if(getcwd(b,cap)){GSValue out=api.string(b);module_free(b);return out;}int e=errno;module_free(b);if(e!=ERANGE||cap>SIZE_MAX/2)return api.null();cap*=2;}
}
static GSValue chdir_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0);return boolean(p&&chdir(p)==0);
}
static GSValue file_size_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0);struct stat st;
    return p&&stat(p,&st)==0?api.number((double)st.st_size):api.null();
}
static GSValue disk_usage_fn(GSValue*a,size_t n) {
    const char*p=path_arg(a,n,0);struct statvfs st;
    if(!p||statvfs(p,&st)!=0)return error_object("disk_usage");
    unsigned long long total=(unsigned long long)st.f_blocks*st.f_frsize;
    unsigned long long freeb=(unsigned long long)st.f_bfree*st.f_frsize;
    unsigned long long avail=(unsigned long long)st.f_bavail*st.f_frsize;
    GSValue out=api.object();api.object_set(&out,"ok",api.boolean(1));
    api.object_set(&out,"total",api.number((double)total));
    api.object_set(&out,"free",api.number((double)freeb));
    api.object_set(&out,"available",api.number((double)avail));
    api.object_set(&out,"used",api.number((double)(total-freeb)));
    api.object_set(&out,"block_size",api.number((double)st.f_frsize));
    api.object_set(&out,"blocks",api.number((double)st.f_blocks));
    api.object_set(&out,"free_blocks",api.number((double)st.f_bfree));
    return out;
}
static GSValue temp_dir_fn(GSValue*a,size_t n) {
    (void)a;(void)n;const char*p=getenv("TMPDIR");return api.string(p&&*p?p:"/tmp");
}
static GSValue info_fn(GSValue*a,size_t n) {
    (void)a;(void)n;GSValue out=api.object();
    api.object_set(&out,"name",api.string("filesystem"));
    api.object_set(&out,"version",api.string("1.0.2"));
    api.object_set(&out,"platform",api.string("Linux/POSIX"));
    api.object_set(&out,"max_data_bytes",api.number(-1));
    api.object_set(&out,"storage_limit",api.string("No module-imposed file-size limit; constrained by OS, filesystem, process memory, and available resources"));
    api.object_set(&out,"io_model",api.string("chunked system calls; read_text/read_bytes materialize results in memory"));
    api.object_set(&out,"binary_encoding",api.string("lowercase hexadecimal"));
    return out;
}
GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if(!native_api || native_api->abi_version!=GSFE_MODULE_ABI_VERSION)return (GSValue){0};
    api=*native_api;
    GSValue m=api.object();
#define EXPORT(name,fn) api.object_set(&m,name,api.native(fn))
    EXPORT("info",info_fn);
    EXPORT("exists",exists_fn); EXPORT("is_file",is_file_fn);
    EXPORT("is_dir",is_dir_fn); EXPORT("is_symlink",is_symlink_fn);
    EXPORT("access",access_fn); EXPORT("stat",stat_fn); EXPORT("lstat",lstat_fn);
    EXPORT("list",list_fn);
    EXPORT("mkdir",mkdir_fn); EXPORT("mkdirs",mkdirs_fn);
    EXPORT("rmdir",rmdir_fn); EXPORT("unlink",unlink_fn); EXPORT("remove",remove_fn);
    EXPORT("rename",rename_fn); EXPORT("move",move_fn); EXPORT("copy",copy_fn);
    EXPORT("chmod",chmod_fn); EXPORT("touch",touch_fn); EXPORT("truncate",truncate_fn);
    EXPORT("read_text",read_text_fn); EXPORT("write_text",write_text_fn);
    EXPORT("append_text",append_text_fn);
    EXPORT("read_bytes",read_hex_fn); EXPORT("write_bytes",write_hex_fn);
    EXPORT("read_hex",read_hex_fn); EXPORT("write_hex",write_hex_fn);
    EXPORT("readlink",readlink_fn); EXPORT("symlink",symlink_fn);
    EXPORT("realpath",realpath_fn); EXPORT("cwd",cwd_fn); EXPORT("chdir",chdir_fn);
    EXPORT("file_size",file_size_fn); EXPORT("disk_usage",disk_usage_fn);
    EXPORT("temp_dir",temp_dir_fn);
#undef EXPORT
    return m;
}
