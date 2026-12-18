#define _POSIX_C_SOURCE 200809L
#include "module.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* greenServeFE document module 1.0.0.
 * Converters are executed with fork/execvp, never through a shell.
 * Runtime tools: img2pdf, Poppler pdftoppm, wkhtmltopdf, Pandoc.
 */
static const GSNativeAPI *api;

static const char *arg(GSValue *a,size_t n,size_t i){return i<n?api->cstring(a[i]):NULL;}
static GSValue error_result(const char *s){
    GSValue o=api->object();
    api->object_set(&o,"ok",api->boolean(0));
    api->object_set(&o,"error",api->string(s?s:"document conversion failed"));
    return o;
}
static GSValue success_result(const char *op,const char *in,const char *out){
    GSValue o=api->object();
    api->object_set(&o,"ok",api->boolean(1));
    api->object_set(&o,"operation",api->string(op));
    api->object_set(&o,"input",api->string(in));
    api->object_set(&o,"output",api->string(out));
    api->object_set(&o,"version",api->string("1.0.0"));
    return o;
}
static int run_process(char *const argv[]){
    pid_t pid=fork();
    if(pid<0)return -1;
    if(pid==0){execvp(argv[0],argv);_exit(errno==ENOENT?127:126);}
    int status=0;
    while(waitpid(pid,&status,0)<0)if(errno!=EINTR)return -1;
    if(WIFEXITED(status))return WEXITSTATUS(status);
    if(WIFSIGNALED(status))return 128+WTERMSIG(status);
    return -1;
}
static int paths_ok(const char *in,const char *out){
    if(!in||!*in||!out||!*out||strlen(in)>=PATH_MAX||strlen(out)>=PATH_MAX)return 0;
    if(!strcmp(in,out))return 0;
    return access(in,R_OK)==0;
}
static GSValue process_error(const char *tool,int status){
    char b[320];
    if(status==127)snprintf(b,sizeof(b),"required converter '%s' is missing; install document dependencies",tool);
    else if(status==126)snprintf(b,sizeof(b),"converter '%s' could not be executed",tool);
    else snprintf(b,sizeof(b),"converter '%s' failed with exit status %d; check input and output paths",tool,status);
    return error_result(b);
}
static GSValue module_info(GSValue *a,size_t n){
    (void)a;(void)n;
    GSValue o=api->object();
    api->object_set(&o,"name",api->string("document"));
    api->object_set(&o,"version",api->string("1.0.0"));
    api->object_set(&o,"backend",api->string("img2pdf, Poppler, wkhtmltopdf, Pandoc"));
    api->object_set(&o,"status",api->string("ready"));
    return o;
}
static GSValue document_info(GSValue *a,size_t n){
    (void)a;(void)n;
    GSValue o=module_info(NULL,0);
    api->object_set(&o,"operations",api->string("image_to_pdf, images_to_pdf, merge_pdfs, pdf_to_image, html_to_pdf, markdown_to_pdf"));
    api->object_set(&o,"execution",api->string("local command-line converters; no remote service"));
    return o;
}

/* document.image_to_pdf(image_path, output_pdf_path) */
static GSValue image_to_pdf(GSValue *a,size_t n){
    const char *in=arg(a,n,0),*out=arg(a,n,1);
    if(n<2||!paths_ok(in,out))return error_result("image_to_pdf(image_path, output_pdf_path) requires a readable image and a different output path");
    char *v[]={"img2pdf",(char*)in,"-o",(char*)out,NULL};
    int rc=run_process(v);
    if(rc)return process_error("img2pdf",rc);
    if(access(out,R_OK))return error_result("img2pdf finished but the PDF output was not created");
    return success_result("image_to_pdf",in,out);
}


/* Build a bounded argv vector from a greenServeFE array of paths.
 * The array is passed directly to execvp; no shell expansion is involved.
 * A generous explicit ceiling prevents unbounded allocation while supporting
 * thousands of input files in one conversion.
 */
#define DOCUMENT_MAX_INPUTS 8192u
static GSValue many_files_to_pdf(GSValue *a,size_t n,const char *tool,const char *operation){
    if(n<2 || a[0].type!=V_ARRAY)
        return error_result("expected an array of input paths and an output path");
    size_t count=api->array_count(a[0]);
    const char *out=arg(a,n,1);
    if(count==0 || count>DOCUMENT_MAX_INPUTS || !out || !*out || strlen(out)>=PATH_MAX)
        return error_result("input array must contain between 1 and 8192 paths and output path must be valid");
    if(count > (SIZE_MAX / sizeof(char *)) - 4)
        return error_result("too many input files");
    char **v=(char**)calloc(count+4,sizeof(char*));
    if(!v)return error_result("not enough memory to prepare document conversion");
    v[0]=(char*)tool;
    for(size_t i=0;i<count;i++){
        GSValue item=api->array_get(a[0],i);
        const char *path=api->cstring(item);
        if(!path || !*path || strlen(path)>=PATH_MAX || access(path,R_OK)!=0 || !strcmp(path,out)){
            free(v);
            return error_result("every input must be a readable path and must differ from the output path");
        }
        v[i+1]=(char*)path;
    }
    if(!strcmp(tool,"img2pdf")){
        v[count+1]="-o";
        v[count+2]=(char*)out;
    }else{
        v[count+1]=(char*)out;
    }
    int rc=run_process(v);
    free(v);
    if(rc)return process_error(tool,rc);
    if(access(out,R_OK)!=0)return error_result("converter finished but the PDF output was not created");
    char label[64];
    snprintf(label,sizeof(label),"%zu input files",count);
    GSValue result=success_result(operation,label,out);
    api->object_set(&result,"input_count",api->number((double)count));
    return result;
}

/* document.images_to_pdf(image_paths_array, output_pdf_path)
 * Each image becomes a page. Input order is preserved.
 */
static GSValue images_to_pdf(GSValue *a,size_t n){
    return many_files_to_pdf(a,n,"img2pdf","images_to_pdf");
}

/* document.merge_pdfs(pdf_paths_array, output_pdf_path)
 * Joins source PDFs in array order; each source retains all its pages.
 */
static GSValue merge_pdfs(GSValue *a,size_t n){
    return many_files_to_pdf(a,n,"pdfunite","merge_pdfs");
}

/* document.pdf_to_image(pdf_path, output_prefix[, format[, dpi]])
 * Creates prefix-1.png, prefix-2.png, ... (or .jpg) for every PDF page.
 */
static GSValue pdf_to_image(GSValue *a,size_t n){
    const char *in=arg(a,n,0),*prefix=arg(a,n,1),*fmt=n>2?arg(a,n,2):"png";
    int dpi=150;
    if(n>3){
        if(a[3].type!=V_NUMBER)return error_result("dpi must be a whole number from 36 to 600");
        double x=api->number_value(a[3]);
        if(!isfinite(x)||x<36||x>600||floor(x)!=x)return error_result("dpi must be a whole number from 36 to 600");
        dpi=(int)x;
    }
    if(!paths_ok(in,prefix))return error_result("pdf_to_image(pdf_path, output_prefix[, format[, dpi]]) requires a readable PDF and a different output prefix");
    int jpeg=fmt&&(!strcmp(fmt,"jpg")||!strcmp(fmt,"jpeg"));
    if(!fmt||(!jpeg&&strcmp(fmt,"png")))return error_result("format must be png, jpg, or jpeg");
    char resolution[16];snprintf(resolution,sizeof(resolution),"%d",dpi);
    char *png[]={"pdftoppm","-r",resolution,"-png",(char*)in,(char*)prefix,NULL};
    char *jpg[]={"pdftoppm","-r",resolution,"-jpeg",(char*)in,(char*)prefix,NULL};
    int rc=run_process(jpeg?jpg:png);
    if(rc)return process_error("pdftoppm",rc);
    GSValue o=success_result("pdf_to_image",in,prefix);
    api->object_set(&o,"format",api->string(jpeg?"jpeg":"png"));
    api->object_set(&o,"dpi",api->number((double)dpi));
    api->object_set(&o,"output_pattern",api->string(jpeg?"prefix-1.jpg, prefix-2.jpg, ...":"prefix-1.png, prefix-2.png, ..."));
    return o;
}

/* document.html_to_pdf(html_path, output_pdf_path) */
static GSValue html_to_pdf(GSValue *a,size_t n){
    const char *in=arg(a,n,0),*out=arg(a,n,1);
    if(n<2||!paths_ok(in,out))return error_result("html_to_pdf(html_path, output_pdf_path) requires a readable HTML file and a different output path");
    char *v[]={"wkhtmltopdf","--quiet","--enable-local-file-access",(char*)in,(char*)out,NULL};
    int rc=run_process(v);
    if(rc)return process_error("wkhtmltopdf",rc);
    if(access(out,R_OK))return error_result("wkhtmltopdf finished but the PDF output was not created");
    return success_result("html_to_pdf",in,out);
}

/* document.markdown_to_pdf(markdown_path, output_pdf_path) */
static GSValue markdown_to_pdf(GSValue *a,size_t n){
    const char *in=arg(a,n,0),*out=arg(a,n,1);
    if(n<2||!paths_ok(in,out))return error_result("markdown_to_pdf(markdown_path, output_pdf_path) requires a readable Markdown file and a different output path");
    char *v[]={"pandoc","--from=gfm","--standalone",(char*)in,"--output",(char*)out,"--pdf-engine=wkhtmltopdf",NULL};
    int rc=run_process(v);
    if(rc)return process_error("pandoc",rc);
    if(access(out,R_OK))return error_result("pandoc finished but the PDF output was not created");
    return success_result("markdown_to_pdf",in,out);
}

static void export_fn(GSValue *m,GSValue *ns,const char *name,GSNativeFn fn){
    GSValue f=api->native(fn);
    api->object_set(m,name,f);api->object_set(ns,name,f);api->release(f);
}
GSValue greenServeFE_module_init(const GSNativeAPI *native_api){
    if(!native_api||native_api->abi_version!=GSFE_MODULE_ABI_VERSION)
        return native_api&&native_api->null?native_api->null():(GSValue){0};
    api=native_api;
    GSValue m=api->object(),ns=api->object(),v=api->string("1.0.0"),info=api->native(module_info);
    api->object_set(&m,"version",v);api->object_set(&m,"module_info",info);
    api->object_set(&ns,"module_info",info);api->release(v);api->release(info);
    export_fn(&m,&ns,"info",document_info);
    export_fn(&m,&ns,"image_to_pdf",image_to_pdf);
    export_fn(&m,&ns,"images_to_pdf",images_to_pdf);
    export_fn(&m,&ns,"merge_pdfs",merge_pdfs);
    export_fn(&m,&ns,"pdf_to_image",pdf_to_image);
    export_fn(&m,&ns,"html_to_pdf",html_to_pdf);
    export_fn(&m,&ns,"markdown_to_pdf",markdown_to_pdf);
    api->object_set(&m,"document",ns);api->release(ns);
    return m;
}
