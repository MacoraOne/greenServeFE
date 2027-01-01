#define _POSIX_C_SOURCE 200809L
#include "module.h"
#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Keep a private copy: the VM currently constructs its API table during module loading. */
static GSNativeAPI api_storage;
static const GSNativeAPI *api = &api_storage;
#define ARG_PATH(i) ((i)<n ? api->cstring(a[i]) : NULL)
static GSValue result_error(const char *s){ GSValue o=api->object(); api->object_set(&o,"ok",api->boolean(0)); api->object_set(&o,"error",api->string(s?s:"archive operation failed")); return o; }
static GSValue result_ok(void){ GSValue o=api->object(); api->object_set(&o,"ok",api->boolean(1)); return o; }
static int path_safe(const char *p){ if(!p||!*p||p[0]=='/')return 0; if(strlen(p)>=PATH_MAX)return 0; const char *s=p; while(*s){while(*s=='/')s++; const char *b=s; while(*s&&*s!='/')s++; if((s-b)==2&&b[0]=='.'&&b[1]=='.')return 0;} return 1; }
static int mkdirs(const char *p){ char b[PATH_MAX]; size_t n=strlen(p); if(!n||n>=sizeof(b))return 0; memcpy(b,p,n+1); for(char *q=b+1;*q;q++)if(*q=='/'){*q=0;if(mkdir(b,0755)&&errno!=EEXIST)return 0;*q='/';} if(mkdir(b,0755)&&errno!=EEXIST)return 0; return 1; }
static GSValue arc_list(GSValue*a,size_t n){ const char *p=ARG_PATH(0); if(!p)return result_error("list(path) requires an archive path"); struct archive*r=archive_read_new(); archive_read_support_format_all(r); archive_read_support_filter_all(r); if(archive_read_open_filename(r,p,10240)!=ARCHIVE_OK){GSValue e=result_error(archive_error_string(r));archive_read_free(r);return e;} GSValue out=api->array(); struct archive_entry*en; int st; while((st=archive_read_next_header(r,&en))==ARCHIVE_OK){GSValue x=api->object(); api->object_set(&x,"path",api->string(archive_entry_pathname(en))); api->object_set(&x,"size",api->number((double)archive_entry_size(en))); api->object_set(&x,"directory",api->boolean(archive_entry_filetype(en)==AE_IFDIR)); api->object_set(&x,"mode",api->number((double)archive_entry_perm(en))); api->array_push(&out,x); api->release(x); archive_read_data_skip(r);} if(st!=ARCHIVE_EOF){api->release(out);GSValue e=result_error(archive_error_string(r));archive_read_free(r);return e;} archive_read_free(r); return out; }
static GSValue arc_verify(GSValue*a,size_t n){const char*p=ARG_PATH(0);if(!p)return result_error("verify(path) requires an archive path");struct archive*r=archive_read_new();archive_read_support_format_all(r);archive_read_support_filter_all(r);if(archive_read_open_filename(r,p,10240)!=ARCHIVE_OK){GSValue e=result_error(archive_error_string(r));archive_read_free(r);return e;}struct archive_entry*en;int st;long count=0;while((st=archive_read_next_header(r,&en))==ARCHIVE_OK){count++;if(archive_read_data_skip(r)!=ARCHIVE_OK)break;}archive_read_free(r);if(st!=ARCHIVE_EOF)return result_error("archive validation failed or archive is truncated");GSValue o=result_ok();api->object_set(&o,"entries",api->number(count));return o;}
static GSValue arc_create(GSValue*a,size_t n){const char*out=ARG_PATH(0);if(!out||n<2||a[1].type!=V_ARRAY)return result_error("create(path, files[, format]) requires an array of file paths");const char*fmt=n>2?ARG_PATH(2):NULL;struct archive*w=archive_write_new();if(fmt&&strcmp(fmt,"tar")==0)archive_write_set_format_pax_restricted(w);else if(fmt&&strcmp(fmt,"tar.gz")==0){archive_write_set_format_pax_restricted(w);archive_write_add_filter_gzip(w);}else archive_write_set_format_zip(w);if(archive_write_open_filename(w,out)!=ARCHIVE_OK){GSValue e=result_error(archive_error_string(w));archive_write_free(w);return e;}size_t count=api->array_count(a[1]);char buf[65536];for(size_t i=0;i<count;i++){GSValue v=api->array_get(a[1],i);const char*src=api->cstring(v);if(!src){api->release(v);archive_write_close(w);archive_write_free(w);return result_error("files must contain source path strings");}FILE*f=fopen(src,"rb");if(!f){api->release(v);archive_write_close(w);archive_write_free(w);return result_error("cannot open input file");}struct stat sb;if(fstat(fileno(f),&sb)){fclose(f);api->release(v);archive_write_close(w);archive_write_free(w);return result_error("cannot stat input file");}struct archive_entry*e=archive_entry_new();const char *base=strrchr(src,'/'); archive_entry_set_pathname(e,base?base+1:src);api->release(v);archive_entry_set_size(e,sb.st_size);archive_entry_set_filetype(e,AE_IFREG);archive_entry_set_perm(e,sb.st_mode&0777);archive_entry_set_mtime(e,sb.st_mtime,0);if(archive_write_header(w,e)!=ARCHIVE_OK){archive_entry_free(e);fclose(f);archive_write_close(w);archive_write_free(w);return result_error(archive_error_string(w));}size_t got;while((got=fread(buf,1,sizeof(buf),f))>0)if(archive_write_data(w,buf,got)<0){archive_entry_free(e);fclose(f);archive_write_close(w);archive_write_free(w);return result_error(archive_error_string(w));}archive_entry_free(e);fclose(f);}int st=archive_write_close(w);const char*err=archive_error_string(w);GSValue o=st==ARCHIVE_OK?result_ok():result_error(err);api->object_set(&o,"entries",api->number((double)count));archive_write_free(w);return o;}
static GSValue arc_extract(GSValue*a,size_t n){const char*src=ARG_PATH(0),*dest=ARG_PATH(1);if(!src||!dest)return result_error("extract(archive, destination) requires two paths");if(!mkdirs(dest))return result_error("cannot create destination directory");struct archive*r=archive_read_new();archive_read_support_format_all(r);archive_read_support_filter_all(r);if(archive_read_open_filename(r,src,10240)!=ARCHIVE_OK){GSValue e=result_error(archive_error_string(r));archive_read_free(r);return e;}struct archive*w=archive_write_disk_new();archive_write_disk_set_options(w,ARCHIVE_EXTRACT_TIME|ARCHIVE_EXTRACT_PERM|ARCHIVE_EXTRACT_SECURE_NODOTDOT|ARCHIVE_EXTRACT_SECURE_SYMLINKS);struct archive_entry*en;int st;long count=0;char full[PATH_MAX];while((st=archive_read_next_header(r,&en))==ARCHIVE_OK){const char*name=archive_entry_pathname(en);if(!path_safe(name)){st=ARCHIVE_FATAL;break;}if(snprintf(full,sizeof(full),"%s/%s",dest,name)>=(int)sizeof(full)){st=ARCHIVE_FATAL;break;}archive_entry_set_pathname(en,full);if(archive_write_header(w,en)!=ARCHIVE_OK){st=ARCHIVE_FATAL;break;}const void*blk;size_t sz;la_int64_t off;int data_status; while((data_status=archive_read_data_block(r,&blk,&sz,&off))==ARCHIVE_OK){if(archive_write_data_block(w,blk,sz,off)!=ARCHIVE_OK){st=ARCHIVE_FATAL;break;}} if(st==ARCHIVE_FATAL)break; if(data_status!=ARCHIVE_EOF){st=ARCHIVE_FATAL;break;} st=ARCHIVE_OK;if(archive_write_finish_entry(w)!=ARCHIVE_OK){st=ARCHIVE_FATAL;break;}count++;}archive_write_close(w);archive_write_free(w);archive_read_close(r);archive_read_free(r);if(st!=ARCHIVE_EOF)return result_error("extraction failed; unsafe path or corrupt archive");GSValue o=result_ok();api->object_set(&o,"entries",api->number((double)count));return o;}
static GSValue archive_module_info(GSValue*a,size_t n){(void)a;(void)n;GSValue o=api->object();api->object_set(&o,"name",api->string("archive"));api->object_set(&o,"version",api->string("1.0.1"));api->object_set(&o,"backend",api->string("libarchive"));api->object_set(&o,"status",api->string("ready"));return o;}
GSValue greenServeFE_module_init(const GSNativeAPI*native_api){
    if(!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION ||
       !native_api->null || !native_api->number || !native_api->boolean ||
       !native_api->string || !native_api->object || !native_api->array ||
       !native_api->native || !native_api->copy || !native_api->retain ||
       !native_api->release || !native_api->array_push ||
       !native_api->array_count || !native_api->array_get ||
       !native_api->object_set || !native_api->cstring) {
        return native_api && native_api->null ? native_api->null() : (GSValue){0};
    }

    /*
     * The memory API is an optional append-only ABI extension. This module
     * does not keep GSValue objects or roots between callbacks, so the VM's
     * normal reference counting and cycle collector can manage every value.
     * If the extension is present, reject an incompatible/truncated table.
     */
    if(native_api->memory.struct_size != 0 &&
       (native_api->memory.abi_version != GSFE_MEMORY_API_VERSION ||
        native_api->memory.struct_size < offsetof(GSMemoryAPI, deallocate) + sizeof(native_api->memory.deallocate))) {
        return native_api->null();
    }

    api_storage = *native_api;
    api = &api_storage;
    GSValue m=api->object(),ns=api->object();api->object_set(&m,"version",api->string("1.0.1"));api->object_set(&m,"module_info",api->native(archive_module_info));api->object_set(&ns,"module_info",api->native(archive_module_info));api->object_set(&m,"list",api->native(arc_list));api->object_set(&ns,"list",api->native(arc_list));api->object_set(&m,"create",api->native(arc_create));api->object_set(&ns,"create",api->native(arc_create));api->object_set(&m,"extract",api->native(arc_extract));api->object_set(&ns,"extract",api->native(arc_extract));api->object_set(&m,"verify",api->native(arc_verify));api->object_set(&ns,"verify",api->native(arc_verify));api->object_set(&m,"archive",ns);return m;}
