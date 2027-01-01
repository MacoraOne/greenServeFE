#define _XOPEN_SOURCE 700
#include "vm.h"
#include "profiler.h"
#include "value.h"
#include "lexer.h"
#include "parser.h"
#include "compiler.h"
#include "module.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <ctype.h>
#define GS_MEMORY_CATEGORY GS_MEMORY_CATEGORY_VM_RUNTIME
#include "memory_tracker.h"
typedef struct {
    GSCode * code;
    size_t ip, base;
    GSEnvironment * env;
}
Frame;
typedef struct {
    char * name;
    void * handle;
    GSValue value;
}
NativeModule;
typedef struct GSMemoryRoot { GSValue *value; struct GSMemoryRoot *next; } GSMemoryRoot;

/* Runtime state: operand stack, call frames, globals, loaded modules, and diagnostics. */
struct GSVM {
    GSValue * stack;
    size_t sp, stack_cap;
    Frame * frames;
    size_t fp, frame_cap;
    GSEnvironment * globals;
    NativeModule * modules;
    size_t module_count, module_capacity;
    GSMemoryRoot *memory_roots;
    int errors, trace;
    size_t gc_instruction_ticks;
};
/* Performs the operation described by this helper and manages its VM values. */
static int memory_visit_environment(GSEnvironment *env,GSMemoryValueVisitor visitor,void *user_data) {
    for(GSEnvironment*e=env;e;e=e->parent)
        for(GSBinding*b=e->bindings;b;b=b->next)
            if(visitor(b->value,user_data))return 1;
    return 0;
}
static int memory_visit_code(GSCode*code,GSMemoryValueVisitor visitor,void*user_data) {
    if(!code)return 0;
    for(size_t i=0;i<code->const_count;i++)if(visitor(code->constants[i],user_data))return 1;
    for(size_t i=0;i<code->child_count;i++)if(memory_visit_code(code->children[i],visitor,user_data))return 1;
    return 0;
}
static int memory_visit_roots(void*context,GSMemoryValueVisitor visitor,void*user_data) {
    GSVM*v=context;if(!v||!visitor)return 0;
    for(size_t i=0;i<v->sp;i++)if(visitor(v->stack[i],user_data))return 1;
    if(memory_visit_environment(v->globals,visitor,user_data))return 1;
    for(size_t i=0;i<v->fp;i++){
        if(memory_visit_environment(v->frames[i].env,visitor,user_data))return 1;
        if(memory_visit_code(v->frames[i].code,visitor,user_data))return 1;
    }
    for(size_t i=0;i<v->module_count;i++)if(visitor(v->modules[i].value,user_data))return 1;
    for(GSMemoryRoot*r=v->memory_roots;r;r=r->next)if(r->value&&visitor(*r->value,user_data))return 1;
    return 0;
}
static int memory_visit_references(GSValue value,GSMemoryValueVisitor visitor,void*user_data) {
    if(!visitor)return 0;
    switch(value.type){
        case V_ARRAY: if(value.as.array)for(size_t i=0;i<value.as.array->count;i++)if(visitor(value.as.array->items[i],user_data))return 1;break;
        case V_OBJECT: if(value.as.object)for(size_t i=0;i<value.as.object->count;i++)if(visitor(value.as.object->items[i].value,user_data))return 1;break;
        case V_ITER: if(value.as.iter&&visitor(value.as.iter->iterable,user_data))return 1;break;
        case V_FUNCTION:
            if(memory_visit_environment(value.as.function.closure,visitor,user_data))return 1;
            if(memory_visit_code(value.as.function.code,visitor,user_data))return 1;
            break;
        default:break;
    }
    return 0;
}
static void *memory_register_root(void*context,GSValue*value) {
    GSVM*v=context;if(!v||!value)return NULL;
    GSMemoryRoot*r=malloc(sizeof*r);if(!r)return NULL;
    r->value=value;r->next=v->memory_roots;v->memory_roots=r;return r;
}
static void memory_unregister_root(void*context,void*handle) {
    GSVM*v=context;if(!v||!handle)return;
    GSMemoryRoot**link=&v->memory_roots;
    while(*link){if(*link==(GSMemoryRoot*)handle){GSMemoryRoot*r=*link;*link=r->next;free(r);return;}link=&(*link)->next;}
}
static int vm_call(void * context, GSValue function, GSValue * args, size_t argc, GSValue * out);
static void push_frame(GSVM *, GSCode *, GSEnvironment *);
static int vm_execute(GSVM *, size_t, GSValue *);

/* Performs the operation described by this helper and manages its VM values. */
static void push(GSVM * v, GSValue x) {
    if(v->sp == v->stack_cap) {
        v->stack_cap *= 2;
        v->stack = realloc(v->stack, v->stack_cap * sizeof * v->stack);
        if( ! v->stack) exit(2);
    }
    v->stack[v->sp++] = x;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue popv(GSVM * v) {
    return v->sp ? v->stack[-- v->sp] : gs_null();
}
/* Performs the operation described by this helper and manages its VM values. */
static void drop(GSValue x) {
    gs_release(x);
}
#define C_RED "\033[31m"
#define C_YELLOW "\033[33m"
#define C_CYAN "\033[36m"
#define C_MAGENTA "\033[35m"
#define C_DIM "\033[2m"
#define C_RESET "\033[0m"
/* Performs the operation described by this helper and manages its VM values. */
static const char * value_kind(GSValueType t) {
    switch(t) {
        case V_NULL : return "null";
        case V_NUMBER : return "number";
        case V_BOOL : return "bool";
        case V_STRING : return "string";
        case V_ARRAY : return "array";
        case V_OBJECT : return "object";
        case V_FUNCTION : return "function";
        case V_NATIVE : return "native function";
        case V_ITER : return "iterator";
        default : return "unknown";
    }
}
/* Performs the operation described by this helper and manages its VM values. */
static int frame_line(const Frame * f) {
    if( ! f || ! f->code || ! f->code->count) return 0;
    size_t at = f->ip ? f->ip - 1 : 0;
    if(at >= f->code->count) at = f->code->count - 1;
    return f->code->code[at] .line;
}
/* Performs the operation described by this helper and manages its VM values. */
static void print_stack(const GSVM * v) {
    if( ! v || ! v->fp) return;
    fprintf(stderr, C_MAGENTA "stack trace" C_RESET ":\n");
    for(size_t i = v->fp;
    i > 0;
    i--) {
        const Frame * f = & v->frames[i - 1];
        fprintf(stderr, "  " C_DIM "at" C_RESET " %s:%d\n", f->code->name, frame_line(f));
    }
}
/* Performs the operation described by this helper and manages its VM values. */
static void runtime(GSVM * v, Frame * f, const char * m) {
    int line = frame_line(f);
    fprintf(stderr, C_RED "Something went wrong while running your program" C_RESET " " C_YELLOW "[RUN001]" C_RESET " at %s:%d\n", f && f->code ? f->code->name : "<unknown>", line);
    fprintf(stderr, "  " C_YELLOW "%s" C_RESET "\n", m);
    print_stack(v);
    if(v) v->errors++;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_print(GSValue * a, size_t n) {
    for(size_t i = 0;
    i < n;
    i++) {
        if(i) putchar(' ');
        gs_print(stdout, a[i]);
    }
    putchar('\n');
    return gs_null();
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_interact(GSValue * a, size_t n) {
    if(n > 0) {
        fputs(gs_cstring(a[0]), stdout);
        fflush(stdout);
    }
    char * line = NULL;
    size_t capacity = 0;
    ssize_t length = getline(& line, & capacity, stdin);
    if(length < 0) {
        free(line);
        return gs_null();
    }
    while(length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) line[-- length] = '\0';
    GSValue result = gs_string(line);
    free(line);
    return result;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_len(GSValue * a, size_t n) {
    if( ! n) return gs_number(0);
    switch(a[0] .type) {
        case V_STRING : return gs_number((double) strlen(a[0] .as.string.data));
        case V_ARRAY : return gs_number((double) a[0] .as.array->count);
        case V_OBJECT : return gs_number((double) a[0] .as.object->count);
        default : return gs_number(0);
    }
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_str(GSValue * a, size_t n) {
    return n ? gs_string(gs_cstring(a[0])) : gs_string("");
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_num(GSValue * a, size_t n) {
    return n ? gs_number(gs_number_value(a[0])) : gs_number(0);
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_type(GSValue * a, size_t n) {
    if( ! n) return gs_string("null");
    const char * s = "null";
    switch(a[0] .type) {
        case V_NULL : s = "null";
        break;
        case V_NUMBER : s = "number";
        break;
        case V_BOOL : s = "bool";
        break;
        case V_STRING : s = "string";
        break;
        case V_ARRAY : s = "array";
        break;
        case V_OBJECT : s = "object";
        break;
        case V_FUNCTION : case V_NATIVE : s = "function";
        break;
        case V_ITER : s = "iterator";
        break;
    }
    return gs_string(s);
}
/* Core collection and iteration helpers. Native functions return owned GSValues. */
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_range(GSValue * a, size_t n) {
    double start = 0, stop = 0, step = 1;
    if(n == 1) {
        stop = gs_number_value(a[0]);
    }
    else if(n >= 2) {
        start = gs_number_value(a[0]);
        stop = gs_number_value(a[1]);
        if(n >= 3) step = gs_number_value(a[2]);
    }
    else return gs_array();
    GSValue out = gs_array();
    if(step == 0) {
        fprintf(stderr, "greenServeFE: range() step cannot be zero.\n");
        return out;
    }
    double x = start;
    size_t count = 0;
    while((step > 0 && x < stop) || (step < 0 && x > stop)) {
        if(count >= 100000) {
            fprintf(stderr, "greenServeFE: range() limit is 100000 items; returning the items generated so far.\n");
            break;
        }
        gs_array_push(& out, gs_number(x));
        count++;
        double next = x + step;
        if(next == x) break;
        x = next;
    }
    return out;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_push(GSValue * a, size_t n) {
    if(n < 2 || a[0] .type != V_ARRAY) return gs_null();
    gs_array_push(& a[0], a[1]);
    return gs_number((double) gs_array_count(a[0]));
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_pop(GSValue * a, size_t n) {
    if( ! n || a[0] .type != V_ARRAY) return gs_null();
    return gs_array_pop(& a[0]);
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_keys(GSValue * a, size_t n) {
    GSValue out = gs_array();
    if( ! n || a[0] .type != V_OBJECT) return out;
    for(size_t i = 0;
    i < gs_object_count(a[0]);
    i++) {
        const char * k = gs_object_key(a[0], i);
        GSValue x = gs_string(k ? k : "");
        gs_array_push(& out, x);
        gs_release(x);
    }
    return out;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_values(GSValue * a, size_t n) {
    GSValue out = gs_array();
    if( ! n || a[0] .type != V_OBJECT) return out;
    for(size_t i = 0;
    i < gs_object_count(a[0]);
    i++) {
        const char * k = gs_object_key(a[0], i);
        GSValue x = gs_object_get(a[0], k ? k : "");
        gs_array_push(& out, x);
        gs_release(x);
    }
    return out;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_contains(GSValue * a, size_t n) {
    if(n < 2) return gs_bool(0);
    if(a[0] .type == V_STRING) return gs_bool(strstr(a[0] .as.string.data, gs_cstring(a[1])) != NULL);
    if(a[0] .type == V_ARRAY) {
        for(size_t i = 0;
        i < gs_array_count(a[0]);
        i++) {
            GSValue x = gs_array_get(a[0], i);
            int same = gs_equal(x, a[1]);
            gs_release(x);
            if(same) return gs_bool(1);
        }
        return gs_bool(0);
    }
    if(a[0] .type == V_OBJECT) {
        const char * k = gs_cstring(a[1]);
        for(size_t i = 0;
        i < gs_object_count(a[0]);
        i++) {
            const char * x = gs_object_key(a[0], i);
            if(x && strcmp(x, k) == 0) return gs_bool(1);
        }
        return gs_bool(0);
    }
    return gs_bool(0);
}
/* Performs the operation described by this helper and manages its VM values. */
static int has_suffix(const char * s, const char * suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && ! strcmp(s + a - b, suffix);
}
/* Performs the operation described by this helper and manages its VM values. */
static int has_slash(const char * s) {
    return strchr(s, '/') != NULL;
}
/* Performs the operation described by this helper and manages its VM values. */
static void module_error(GSVM * v, Frame * f, const char * module, const char * detail) {
    fprintf(stderr, C_RED "I could not load the module" C_RESET " " C_YELLOW "[RUN001]" C_RESET " at %s:%d\n  " C_YELLOW "Module:" C_RESET " '%s'\n  " C_YELLOW "Reason:" C_RESET " %s\n", f->code->name, f->code->code[f->ip - 1] .line, module, detail);
    v->errors++;
}
/* Performs the operation described by this helper and manages its VM values. */
static int native_module_load(GSVM * v, Frame * f, const char * name, GSValue * out) {
    for(size_t i = 0;
    i < v->module_count;
    i++) if( ! strcmp(v->modules[i] .name, name)) { * out = gs_copy(v->modules[i] .value);
        return 1;
    }
    const char * envpath = getenv("GREENSERVE_MODULE_PATH");
    char candidates[64][4096];
    size_t count = 0;
    if(has_slash(name) || has_suffix(name, ".so")) {
        snprintf(candidates[count++], sizeof candidates[0], "%s", name);
    }
    else {
        snprintf(candidates[count++], sizeof candidates[0], "./%s.so", name);
        snprintf(candidates[count++], sizeof candidates[0], "./modules/%s.so", name);
        snprintf(candidates[count++], sizeof candidates[0], "%s.so", name);
        if (count < 64) snprintf(candidates[count++], sizeof candidates[0], "/usr/local/lib/modules/%s.so", name);
        if(envpath && * envpath) {
            const char * p = envpath;
            while( * p && count < 64) {
                const char * q = strchr(p, ':');
                size_t n = q ?(size_t)(q - p) : strlen(p);
                if(n > 0 && n + 1 + strlen(name) + 3 < sizeof candidates[0]) {
                    memcpy(candidates[count], p, n);
                    candidates[count][n] = '/';
                    snprintf(candidates[count] + n + 1, sizeof candidates[0] - n - 1, "%s.so", name);
                    count++;
                }
                if( ! q) break;
                p = q + 1;
            }
        }
    }
    void * h = NULL;
    const char * last_error = "file not found";
    for(size_t i = 0;
    i < count;
    i++) {
        dlerror();
        h = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if(h) break;
        const char * e = dlerror();
        if(e) last_error = e;
    }
    if( ! h) {
        module_error(v, f, name, last_error);
        return 0;
    }
    dlerror();
    GSModuleInit init = (GSModuleInit) dlsym(h, GSFE_MODULE_INIT_SYMBOL);
    const char * e = dlerror();
    if(e || ! init) {
        module_error(v, f, name, e ? e : "missing module initializer");
        dlclose(h);
        return 0;
    }
    GSNativeAPI native_api = {
        GSFE_MODULE_ABI_VERSION, gs_null, gs_number, gs_bool, gs_string,
        gs_object, gs_array, gs_native, gs_copy, gs_retain, gs_release,
        gs_array_push, gs_array_count, gs_array_get, gs_array_set,
        gs_object_count, gs_object_key, gs_object_set, gs_object_get,
        gs_cstring, gs_truthy, gs_number_value, gs_print, v, vm_call,
        { GSFE_MEMORY_API_VERSION, sizeof(GSMemoryAPI), v,
          memory_visit_roots, memory_visit_references,
          memory_register_root, memory_unregister_root,
          gs_copy, gs_retain, gs_release,
          gs_collect_cycles, gs_memory_tracked_count,
          gs_memory_allocate, gs_memory_reallocate, gs_memory_deallocate,
          gs_memory_get_stats, gs_memory_get_gc_stats,
          gs_memory_allocate_category, gs_memory_callocate_category, gs_memory_reallocate_category }
    };
    GSValue module = init(& native_api);
    if(module.type != V_OBJECT) {
        module_error(v, f, name, "initializer did not return an object");
        gs_release(module);
        dlclose(h);
        return 0;
    }
    if(v->module_count == v->module_capacity) {
        size_t c = v->module_capacity ? v->module_capacity * 2 : 8;
        NativeModule * m = realloc(v->modules, c * sizeof * v->modules);
        if( ! m) exit(2);
        v->modules = m;
        v->module_capacity = c;
    }
    v->modules[v->module_count] .name = strdup(name);
    if( ! v->modules[v->module_count] .name) exit(2);
    v->modules[v->module_count] .handle = h;
    v->modules[v->module_count] .value = gs_copy(module);
    v->module_count++; * out = module;
    return 1;
}

/* Resolve a script module beside its importer, in ./modules, or in the
   configured module path. Dotted names map to directory components. */
static int resolve_script_module(Frame *f, const char *name, char *out, size_t cap) {
    char rel[2048], base[4096], candidate[4096];
    size_t n = strlen(name);
    if (!has_suffix(name, ".gsve")) return 0;
    n -= 5;
    if (n + 6 >= sizeof rel) return 0;
    if (has_slash(name)) {
        size_t full = strlen(name);
        if (full + 1 > sizeof rel) return 0;
        memcpy(rel, name, full + 1);
    } else {
        for (size_t i=0; i<n; i++) rel[i] = name[i] == '.' ? '/' : name[i];
        memcpy(rel+n, ".gsve", 6);
    }
    if (name[0] == '/') return realpath(name, out) != NULL && strlen(out) < cap;
    const char *src = f && f->code ? f->code->name : NULL;
    if (src && src[0] && src[0] != '<') {
        snprintf(base, sizeof base, "%s", src);
        char *slash = strrchr(base, '/');
        if (slash) {
            *slash = 0;
            snprintf(candidate, sizeof candidate, "%s/%s", base, rel);
            if (realpath(candidate, out) && strlen(out) < cap) return 1;
        }
    }
    snprintf(candidate, sizeof candidate, "./%s", rel);
    if (realpath(candidate, out) && strlen(out) < cap) return 1;
    snprintf(candidate, sizeof candidate, "./modules/%s", rel);
    if (realpath(candidate, out) && strlen(out) < cap) return 1;
    const char *paths = getenv("GREENSERVE_MODULE_PATH");
    while (paths && *paths) {
        const char *end = strchr(paths, ':');
        size_t len = end ? (size_t)(end-paths) : strlen(paths);
        if (len && len < sizeof base) {
            memcpy(base, paths, len); base[len] = 0;
            snprintf(candidate, sizeof candidate, "%s/%s", base, rel);
            if (realpath(candidate, out) && strlen(out) < cap) return 1;
        }
        if (!end) break;
        paths = end + 1;
    }
    return 0;
}
static char *read_script_source(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) || ftell(fp) < 0) { fclose(fp); return NULL; }
    long size = ftell(fp);
    rewind(fp);
    char *src = malloc((size_t)size + 1);
    if (!src) exit(2);
    size_t got = fread(src, 1, (size_t)size, fp);
    fclose(fp); src[got] = 0;
    return src;
}

static void package_skip_ws(const char **p) {
    while (**p && isspace((unsigned char)**p)) (*p)++;
}
static int package_read_string(const char **p, char *out, size_t cap) {
    package_skip_ws(p);
    if (**p != '"' || cap == 0) return 0;
    (*p)++;
    const char *end = strchr(*p, '"');
    if (!end) return 0;
    size_t n = (size_t)(end - *p);
    if (n >= cap || memchr(*p, '\\', n)) return 0;
    memcpy(out, *p, n);
    out[n] = 0;
    *p = end + 1;
    return 1;
}
static int safe_package_name(const char *name) {
    if (!name || !*name) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (!(isalnum(*p) || *p == '_' || *p == '-')) return 0;
    return 1;
}
static int native_module_path_exists(const char *name) {
    char candidate[4096];
    if (has_slash(name) || has_suffix(name, ".so")) return access(name, R_OK) == 0;
    snprintf(candidate, sizeof candidate, "./%s.so", name);
    if (access(candidate, R_OK) == 0) return 1;
    snprintf(candidate, sizeof candidate, "./modules/%s.so", name);
    if (access(candidate, R_OK) == 0) return 1;
    snprintf(candidate, sizeof candidate, "%s.so", name);
    if (access(candidate, R_OK) == 0) return 1;
    snprintf(candidate, sizeof candidate, "/usr/local/lib/modules/%s.so", name);
    if (access(candidate, R_OK) == 0) return 1;
    const char *paths = getenv("GREENSERVE_MODULE_PATH");
    while (paths && *paths) {
        const char *end = strchr(paths, ':');
        size_t len = end ? (size_t)(end - paths) : strlen(paths);
        if (len && len + strlen(name) + 5 < sizeof candidate) {
            memcpy(candidate, paths, len);
            candidate[len] = '/';
            snprintf(candidate + len + 1, sizeof candidate - len - 1, "%s.so", name);
            if (access(candidate, R_OK) == 0) return 1;
        }
        if (!end) break;
        paths = end + 1;
    }
    return 0;
}
static int native_module_loaded(GSVM *v, const char *name) {
    for (size_t i = 0; i < v->module_count; i++)
        if (v->modules[i].handle && !strcmp(v->modules[i].name, name)) return 1;
    return 0;
}
static int run_one_install(const char *name, const char *version) {
    char spec[256];
    if (!safe_package_name(name)) return 0;
    if (version && *version && strcmp(version, "*") != 0) {
        for (const unsigned char *p = (const unsigned char *)version; *p; p++)
            if (!(isalnum(*p) || *p == '.' || *p == '-' || *p == '+' || *p == '_')) return 0;
        if (snprintf(spec, sizeof spec, "%s@%s", name, version) >= (int)sizeof spec) return 0;
    } else {
        if (snprintf(spec, sizeof spec, "%s", name) >= (int)sizeof spec) return 0;
    }
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        execlp("one", "one", "install", spec, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 0;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
static int package_in_root(const char *root, const char *relative,
                           char *out, size_t out_cap,
                           char *package_dir, size_t package_cap) {
    char dir[4096], manifest[4096], candidate[4096], canonical_dir[4096];
    if (snprintf(dir, sizeof dir, "%s/%s", root, relative) >= (int)sizeof dir) return 0;
    if (!realpath(dir, canonical_dir)) return 0;
    if (snprintf(manifest, sizeof manifest, "%s/package.json", canonical_dir) >= (int)sizeof manifest) return 0;
    char *json = read_script_source(manifest);
    if (!json) return 0;
    char main_file[1024] = "main.gsve";
    const char *main_key = strstr(json, "\"main\"");
    if (main_key) {
        main_key = strchr(main_key, ':');
        if (!main_key) { free(json); return 0; }
        main_key++;
        if (!package_read_string(&main_key, main_file, sizeof main_file)) {
            free(json);
            return 0;
        }
    }
    free(json);
    if (!*main_file || main_file[0] == '/' || strstr(main_file, "..")) return 0;
    if (snprintf(candidate, sizeof candidate, "%s/%s", canonical_dir, main_file) >= (int)sizeof candidate) return 0;
    if (!realpath(candidate, out) || strlen(out) >= out_cap || !has_suffix(out, ".gsve")) return 0;
    if (strlen(canonical_dir) >= package_cap) return 0;
    strcpy(package_dir, canonical_dir);
    return 1;
}
static int resolve_installed_script_module(const char *name, char *out, size_t cap,
                                           char *package_dir, size_t package_cap) {
    char relative[2048], root[4096];
    size_t n = strlen(name);
    if (!n || n >= sizeof relative || has_slash(name) || has_suffix(name, ".gsve")) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (!(isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) return 0;
        if (ch == '.' && (i == 0 || i + 1 == n || name[i-1] == '.')) return 0;
        relative[i] = ch == '.' ? '/' : (char)ch;
    }
    relative[n] = 0;
    const char *defaults[] = {"./modules", "/usr/local/lib/modules"};
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; i++)
        if (package_in_root(defaults[i], relative, out, cap, package_dir, package_cap)) return 1;
    const char *paths = getenv("GREENSERVE_MODULE_PATH");
    while (paths && *paths) {
        const char *end = strchr(paths, ':');
        size_t len = end ? (size_t)(end - paths) : strlen(paths);
        if (len && len < sizeof root) {
            memcpy(root, paths, len); root[len] = 0;
            if (package_in_root(root, relative, out, cap, package_dir, package_cap)) return 1;
        }
        if (!end) break;
        paths = end + 1;
    }
    return 0;
}
static int ensure_package_native_dependencies(GSVM *v, Frame *f, const char *package_dir) {
    char manifest[4096];
    if (snprintf(manifest, sizeof manifest, "%s/package.json", package_dir) >= (int)sizeof manifest) {
        module_error(v, f, package_dir, "package manifest path is too long");
        return 0;
    }
    char *json = read_script_source(manifest);
    if (!json) {
        module_error(v, f, package_dir, "installed GSVE package is missing package.json");
        return 0;
    }
    const char *p = strstr(json, "\"nativeDependencies\"");
    if (!p) { free(json); return 1; }
    p = strchr(p, ':');
    if (!p) { free(json); module_error(v, f, package_dir, "invalid nativeDependencies field in package.json"); return 0; }
    p++;
    package_skip_ws(&p);
    if (*p != '{') { free(json); module_error(v, f, package_dir, "nativeDependencies must be a JSON object"); return 0; }
    p++;
    while (*p) {
        char dependency[128], version[128] = "";
        package_skip_ws(&p);
        if (*p == '}') { p++; break; }
        if (!package_read_string(&p, dependency, sizeof dependency)) {
            free(json); module_error(v, f, package_dir, "invalid native dependency name in package.json"); return 0;
        }
        package_skip_ws(&p);
        if (*p != ':') { free(json); module_error(v, f, package_dir, "expected ':' after native dependency name"); return 0; }
        p++;
        if (!package_read_string(&p, version, sizeof version)) {
            free(json); module_error(v, f, package_dir, "native dependency versions must be JSON strings"); return 0;
        }
        if (!safe_package_name(dependency)) {
            free(json); module_error(v, f, dependency, "unsafe native dependency name in package.json"); return 0;
        }
        if (!native_module_loaded(v, dependency) && !native_module_path_exists(dependency)) {
            printf("[greenServeFE] Installing missing native dependency: %s\n", dependency);
            if (!run_one_install(dependency, version)) {
                free(json); module_error(v, f, dependency, "MacoraOne 'one install' failed or the 'one' command is unavailable"); return 0;
            }
            if (!native_module_path_exists(dependency)) {
                free(json); module_error(v, f, dependency, "one install completed, but the native .so file is not on the module search path"); return 0;
            }
        }
        package_skip_ws(&p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') { p++; break; }
        free(json); module_error(v, f, package_dir, "expected ',' or '}' in nativeDependencies"); return 0;
    }
    free(json);
    return 1;
}

static void cache_script_module(GSVM *v, const char *path, GSValue value) {
    if (v->module_count == v->module_capacity) {
        size_t cap = v->module_capacity ? v->module_capacity * 2 : 8;
        NativeModule *mods = realloc(v->modules, cap * sizeof *mods);
        if (!mods) exit(2);
        v->modules = mods; v->module_capacity = cap;
    }
    NativeModule *entry = &v->modules[v->module_count++];
    entry->name = strdup(path);
    if (!entry->name) exit(2);
    entry->handle = NULL;
    entry->value = gs_copy(value);
}
static int script_module_load(GSVM *v, Frame *f, const char *name, const char *resolved_path, const char *package_dir, GSValue *out) {
    char path[4096];
    if (resolved_path) {
        if (snprintf(path, sizeof path, "%s", resolved_path) >= (int)sizeof path) return -1;
    } else if (!resolve_script_module(f, name, path, sizeof path)) return -1;
    for (size_t i=0; i<v->module_count; i++) {
        if (!v->modules[i].handle && !strcmp(v->modules[i].name, path)) {
            *out = gs_copy(v->modules[i].value);
            return 1;
        }
    }
    if (package_dir && !ensure_package_native_dependencies(v, f, package_dir)) return 0;
    char *src = read_script_source(path);
    if (!src) { module_error(v, f, name, "could not read the .gsve file"); return 0; }
    TokenList tokens = lex_source(src);
    int failed = 0;
    for (size_t i=0; i<tokens.count; i++) if (tokens.items[i].type == TOK_ERROR) failed = 1;
    Program program = {0};
    GSCode *code = NULL;
    if (!failed) { program = parse_program(&tokens); if (program.errors) failed = 1; }
    free_tokens(&tokens);
    if (!failed) { code = compile_program(&program); if (!code) failed = 1; }
    free_program(&program);
    if (failed) {
        module_error(v, f, name, "the imported .gsve file has a syntax or compilation error");
        if (code) code_release(code);
        free(src); return 0;
    }
    free(code->name);
    code->name = strdup(path);
    if (!code->name) exit(2);
    GSValue module = gs_object();
    cache_script_module(v, path, module);
    GSEnvironment *env = env_new(v->globals);
    size_t stop = v->fp, stack_base = v->sp;
    push_frame(v, code, env);
    GSValue result = gs_null();
    int rc = vm_execute(v, stop, &result);
    while (v->fp > stop) {
        Frame old = v->frames[--v->fp];
        gsprof_leave_function();
        env_release(old.env);
    }
    while (v->sp > stack_base) drop(popv(v));
    if (result.type != V_NULL) drop(result);
    if (!rc) {
        for (GSBinding *b=env->bindings; b; b=b->next)
            gs_object_set(&module, b->name, b->value);
        for (size_t i=0; i<v->module_count; i++)
            if (!v->modules[i].handle && !strcmp(v->modules[i].name, path)) {
                drop(v->modules[i].value);
                v->modules[i].value = gs_copy(module);
                break;
            }
    }
    env_release(env);
    code_release(code);
    free(src);
    if (rc) { drop(module); return 0; }
    *out = module;
    return 1;
}
static int module_load(GSVM *v, Frame *f, const char *name, GSValue *out) {
    if (has_suffix(name, ".gsve")) {
        int rc = script_module_load(v, f, name, NULL, NULL, out);
        if (rc < 0) module_error(v, f, name, "the explicitly named .gsve source module was not found");
        return rc < 0 ? 0 : rc;
    }
    char package_path[4096], package_dir[4096];
    if (resolve_installed_script_module(name, package_path, sizeof package_path,
                                        package_dir, sizeof package_dir))
        return script_module_load(v, f, name, package_path, package_dir, out);
    return native_module_load(v, f, name, out);
}

/* Recursive value cloning keeps nested class defaults isolated between instances. */
/* Performs the operation described by this helper and manages its VM values. */
static GSValue clone_value_depth(GSValue value, unsigned depth) {
    if(depth >= 64) return gs_copy(value);
    if(value.type == V_ARRAY) {
        GSValue out = gs_array();
        for(size_t i = 0;
        i < gs_array_count(value);
        i++) {
            GSValue item = gs_array_get(value, i), copy = clone_value_depth(item, depth + 1);
            gs_array_push(& out, copy);
            gs_release(item);
            gs_release(copy);
        }
        return out;
    }
    if(value.type == V_OBJECT) {
        GSValue out = gs_object();
        for(size_t i = 0;
        i < gs_object_count(value);
        i++) {
            const char * key = gs_object_key(value, i);
            GSValue item = gs_object_get(value, key), copy = clone_value_depth(item, depth + 1);
            gs_object_set(& out, key, copy);
            gs_release(item);
            gs_release(copy);
        }
        return out;
    }
    return gs_copy(value);
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue clone_value(GSValue value) {
    return clone_value_depth(value, 0);
}
/* Performs the operation described by this helper and manages its VM values. */
static int is_class_value(GSValue value) {
    GSValue flag = gs_object_get(value, "__gs_class");
    int yes = flag.type == V_BOOL && flag.as.boolean;
    gs_release(flag);
    return yes;
}
/* class(fields, methods, optional_parent) creates a lightweight class descriptor.
   Methods receive the instance explicitly as their first parameter. */
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_class(GSValue * a, size_t n) {
    GSValue fields = gs_object(), methods = gs_object(), parent = gs_null();
    if(n >= 3 && is_class_value(a[2])) {
        parent = gs_copy(a[2]);
        GSValue pf = gs_object_get(a[2], "fields"), pm = gs_object_get(a[2], "methods");
        if(pf.type == V_OBJECT) {
            gs_release(fields);
            fields = clone_value(pf);
        }
        if(pm.type == V_OBJECT) {
            gs_release(methods);
            methods = clone_value(pm);
        }
        gs_release(pf);
        gs_release(pm);
    }
    if(n >= 1 && a[0] .type == V_OBJECT) {
        for(size_t i = 0;
        i < gs_object_count(a[0]);
        i++) {
            const char * k = gs_object_key(a[0], i);
            GSValue v = gs_object_get(a[0], k);
            gs_object_set(& fields, k, v);
            gs_release(v);
        }
    }
    if(n >= 2 && a[1] .type == V_OBJECT) {
        for(size_t i = 0;
        i < gs_object_count(a[1]);
        i++) {
            const char * k = gs_object_key(a[1], i);
            GSValue v = gs_object_get(a[1], k);
            gs_object_set(& methods, k, v);
            gs_release(v);
        }
    }
    GSValue out = gs_object();
    gs_object_set(& out, "__gs_class", gs_bool(1));
    gs_object_set(& out, "fields", fields);
    gs_object_set(& out, "methods", methods);
    gs_object_set(& out, "parent", parent);
    gs_release(fields);
    gs_release(methods);
    gs_release(parent);
    return out;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_new(GSValue * a, size_t n) {
    if( ! n || ! is_class_value(a[0])) return gs_null();
    GSValue fields = gs_object_get(a[0], "fields"), methods = gs_object_get(a[0], "methods");
    GSValue out = fields.type == V_OBJECT ? clone_value(fields) : gs_object();
    if(methods.type == V_OBJECT) for(size_t i = 0;
    i < gs_object_count(methods);
    i++) {
        const char * k = gs_object_key(methods, i);
        GSValue v = gs_object_get(methods, k);
        gs_object_set(& out, k, v);
        gs_release(v);
    }
    gs_object_set(& out, "__class", a[0]);
    gs_release(fields);
    gs_release(methods);
    return out;
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_instanceof(GSValue * a, size_t n) {
    if(n < 2 || a[0] .type != V_OBJECT || ! is_class_value(a[1])) return gs_bool(0);
    GSValue type = gs_object_get(a[0], "__class");
    int yes = 0;
    for(unsigned depth = 0;
    depth < 256 && is_class_value(type);
    depth++) {
        if(gs_equal(type, a[1])) {
            yes = 1;
            break;
        }
        GSValue next = gs_object_get(type, "parent");
        gs_release(type);
        type = next;
    }
    gs_release(type);
    return gs_bool(yes);
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_clone(GSValue * a, size_t n) {
    return n ? clone_value(a[0]) : gs_null();
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_has(GSValue * a, size_t n) {
    if(n < 2 || a[0] .type != V_OBJECT) return gs_bool(0);
    const char * k = gs_cstring(a[1]);
    for(size_t i = 0;
    i < gs_object_count(a[0]);
    i++) {
        const char * x = gs_object_key(a[0], i);
        if(x && ! strcmp(x, k)) return gs_bool(1);
    }
    return gs_bool(0);
}
/* Performs the operation described by this helper and manages its VM values. */
static GSValue native_merge(GSValue * a, size_t n) {
    if(n < 2 || a[0] .type != V_OBJECT || a[1] .type != V_OBJECT) return n ? gs_copy(a[0]) : gs_null();
    for(size_t i = 0;
    i < gs_object_count(a[1]);
    i++) {
        const char * k = gs_object_key(a[1], i);
        GSValue v = gs_object_get(a[1], k);
        gs_object_set(& a[0], k, v);
        gs_release(v);
    }
    return gs_copy(a[0]);
}
static GSValue native_gc_collect(GSValue *a, size_t n) {
    (void)a; (void)n;
    return gs_number((double)gs_collect_cycles());
}
static GSValue native_memory_count(GSValue *a, size_t n) {
    (void)a; (void)n;
    return gs_number((double)gs_memory_tracked_count());
}
/* Performs the operation described by this helper and manages its VM values. */
static void install(GSEnvironment * g) {
    GSValue v = gs_native(native_class);
    env_define(g, "class", v);
    v = gs_native(native_new);
    env_define(g, "new", v);
    v = gs_native(native_instanceof);
    env_define(g, "instanceof", v);
    v = gs_native(native_clone);
    env_define(g, "clone", v);
    v = gs_native(native_has);
    env_define(g, "has", v);
    v = gs_native(native_merge);
    env_define(g, "merge", v);
    v = gs_native(native_print);
    env_define(g, "print", v);
    env_define(g, "show", v);
    v = gs_native(native_interact);
    env_define(g, "interact", v);
    v = gs_native(native_len);
    env_define(g, "len", v);
    v = gs_native(native_str);
    env_define(g, "str", v);
    v = gs_native(native_num);
    env_define(g, "num", v);
    v = gs_native(native_type);
    env_define(g, "type", v);
    v = gs_native(native_range);
    env_define(g, "range", v);
    v = gs_native(native_push);
    env_define(g, "push", v);
    v = gs_native(native_pop);
    env_define(g, "pop", v);
    v = gs_native(native_keys);
    env_define(g, "keys", v);
    v = gs_native(native_values);
    env_define(g, "values", v);
    v = gs_native(native_contains);
    env_define(g, "contains", v);
    v = gs_native(native_gc_collect);
    env_define(g, "gc_collect", v);
    v = gs_native(native_memory_count);
    env_define(g, "memory_count", v);
}
GSVM * vm_new(void) {
    GSVM * v = calloc(1, sizeof * v);
    if( ! v) exit(2);
    v->stack_cap = 256;
    v->stack = calloc(v->stack_cap, sizeof * v->stack);
    v->frame_cap = 64;
    v->frames = calloc(v->frame_cap, sizeof * v->frames);
    v->globals = env_new(NULL);
    install(v->globals);
    return v;
}
void vm_free(GSVM * v) {
    if( ! v) return;
    while(v->sp) drop(popv(v));
    for(size_t i=0;i<v->fp;i++) env_clear(v->frames[i].env);
    env_clear(v->globals);
    for(size_t i=0;i<v->fp;i++) env_release(v->frames[i].env);
    env_release(v->globals);
    for(size_t i = 0;
    i < v->module_count;
    i++) {
        drop(v->modules[i] .value);
        free(v->modules[i] .name);
        if(v->modules[i] .handle) dlclose(v->modules[i] .handle);
    }
    free(v->modules);
    while(v->memory_roots) {
        GSMemoryRoot *next=v->memory_roots->next;
        free(v->memory_roots);
        v->memory_roots=next;
    }
    /* Collect array/object/iterator cycles after VM roots are released. */
    gs_collect_cycles();
    free(v->stack);
    free(v->frames);
    free(v);
}
void vm_set_trace(GSVM * v, int x) {
    v->trace = x;
}
int vm_runtime_errors(const GSVM * v) {
    return v ? v->errors : 1;
}
/* Performs the operation described by this helper and manages its VM values. */
static void push_frame(GSVM * v, GSCode * c, GSEnvironment * e) {
    if(v->fp == v->frame_cap) {
        v->frame_cap *= 2;
        v->frames = realloc(v->frames, v->frame_cap * sizeof * v->frames);
        if( ! v->frames) exit(2);
    }
    v->frames[v->fp++] = (Frame) {
        c, 0, v->sp, e
    };
    env_retain(e);
    gsprof_enter_function(c ? c->name : NULL);
}
/* Performs the operation described by this helper and manages its VM values. */
static int do_call(GSVM * v, int argc, Frame * f) {
    if(v->sp < (size_t) argc + 1) {
        runtime(v, f, "stack underflow in call");
        return 0;
    }
    size_t at = v->sp - (size_t) argc - 1;
    GSValue fn = gs_copy(v->stack[at]);
    if(fn.type == V_NATIVE) {
        GSValue * rargs = & v->stack[at + 1];
        GSValue r = fn.as.native(rargs, (size_t) argc);
        gs_release(fn);
        for(size_t i = at;
        i < v->sp;
        i++) drop(v->stack[i]);
        v->sp = at;
        push(v, r);
        return 1;
    }
    if(fn.type != V_FUNCTION) {
        const char * kind = value_kind(fn.type);
        gs_release(fn);
        char msg[160];
        snprintf(msg, sizeof msg, "This value is a %s, so it cannot be called like a function. Check the value before using parentheses.", kind);
        runtime(v, f, msg);
        return 0;
    }
    GSCode * c = fn.as.function.code;
    GSEnvironment * e = env_new(fn.as.function.closure);
    for(int i = 0;
    i < c->param_count;
    i++) {
        GSValue a = i < argc ? v->stack[at + 1 + i] : gs_null();
        if(i < (int) c->name_count) env_define(e, c->names[i], a);
    }
    for(size_t i = at;
    i < v->sp;
    i++) drop(v->stack[i]);
    v->sp = at;
    push_frame(v, c, e);
    env_release(e);
    gs_release(fn);
    return 1;
}
/* Performs the operation described by this helper and manages its VM values. */
static int iter_next(GSVM * v, Frame * f, int jump) {
    if( ! v->sp) {
        runtime(v, f, "iterator stack underflow");
        return 0;
    }
    GSValue it = v->stack[v->sp - 1];
    if(it.type != V_ITER) {
        runtime(v, f, "value is not an iterator");
        return 0;
    }
    GSIterator * x = it.as.iter;
    GSValue item = gs_null();
    int ok = 0;
    if(x->iterable.type == V_ARRAY) {
        if(x->index < x->iterable.as.array->count) {
            item = gs_copy(x->iterable.as.array->items[x->index++]);
            ok = 1;
        }
    }
    else if(x->iterable.type == V_OBJECT) {
        if(x->index < x->iterable.as.object->count) {
            item = gs_string(x->iterable.as.object->items[x->index++] .key);
            ok = 1;
        }
    }
    else if(x->iterable.type == V_STRING) {
        size_t n = strlen(x->iterable.as.string.data);
        if(x->index < n) {
            char b[2] = {
                x->iterable.as.string.data[x->index++], 0
            };
            item = gs_string(b);
            ok = 1;
        }
    }
    if( ! ok) {
        f->ip = (size_t) jump;
        return 1;
    }
    push(v, item);
    return 1;
}
/* Performs the operation described by this helper and manages its VM values. */
static int vm_execute(GSVM * v, size_t stop_fp, GSValue * result) {
    while(v->fp > stop_fp) {
        Frame * f = & v->frames[v->fp - 1];
        if(f->ip >= f->code->count) {
            runtime(v, f, "instruction pointer out of range");
            return 1;
        }
        GSInstr in = f->code->code[f->ip++];
        if ((++v->gc_instruction_ticks & 1023u) == 0 && gs_memory_should_collect())
            (void)gs_collect_cycles();
        gsprof_record_instruction(f->code, (GSOp) in.op, in.line, v->sp, v->fp);
        if(in.op == OP_CALL) gsprof_record_call();
        if(v->trace) printf(C_DIM "[%s %04zu] %-18s line=%d arg=%d" C_RESET "\n", f->code->name, f->ip - 1, op_name((GSOp) in.op), in.line, in.arg);
        switch((GSOp) in.op) {
            case OP_NOP : break;
            case OP_LOAD_CONST : push(v, gs_copy(f->code->constants[in.arg]));
            break;
            case OP_LOAD_NAME : {
                GSValue x;
                if( ! env_get(f->env, f->code->names[in.arg], & x)) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "I could not find a variable named '%s'. Check the spelling, or make sure it is defined before this line.", f->code->names[in.arg]);
                    runtime(v, f, msg);
                    return 1;
                }
                push(v, x);
                break;
            }
            case OP_DEFINE_NAME : {
                if( ! v->sp) {
                    runtime(v, f, "stack underflow in define");
                    break;
                }
                env_define(f->env, f->code->names[in.arg], v->stack[v->sp - 1]);
                break;
            }
            case OP_STORE_NAME : {
                if( ! v->sp) {
                    runtime(v, f, "stack underflow in store");
                    break;
                }
                if( ! env_set(f->env, f->code->names[in.arg], v->stack[v->sp - 1])) env_define(f->env, f->code->names[in.arg], v->stack[v->sp - 1]);
                break;
            }
            case OP_POP_TOP : drop(popv(v));
            break;
            case OP_ADD : case OP_SUB : case OP_MUL : case OP_DIV : case OP_MOD : case OP_EQ : case OP_NE : case OP_LT : case OP_LE : case OP_GT : case OP_GE : case OP_AND : case OP_OR : {
                GSValue b = popv(v), a = popv(v), r;
                if(in.op == OP_AND) r = gs_bool(gs_truthy(a) && gs_truthy(b));
                else if(in.op == OP_OR) r = gs_bool(gs_truthy(a) || gs_truthy(b));
                else {
                    int tok = 0;
                    switch((GSOp) in.op) {
                        case OP_ADD : tok = TOK_PLUS;
                        break;
                        case OP_SUB : tok = TOK_MINUS;
                        break;
                        case OP_MUL : tok = TOK_STAR;
                        break;
                        case OP_DIV : tok = TOK_SLASH;
                        break;
                        case OP_MOD : tok = TOK_PERCENT;
                        break;
                        case OP_EQ : tok = TOK_EQUAL_EQUAL;
                        break;
                        case OP_NE : tok = TOK_BANG_EQUAL;
                        break;
                        case OP_LT : tok = TOK_LESS;
                        break;
                        case OP_LE : tok = TOK_LESS_EQUAL;
                        break;
                        case OP_GT : tok = TOK_GREATER;
                        break;
                        case OP_GE : tok = TOK_GREATER_EQUAL;
                        break;
                        default : break;
                    }
                    r = gs_binary(tok, a, b);
                }
                drop(a);
                drop(b);
                push(v, r);
                break;
            }
            case OP_NEG : {
                GSValue a = popv(v), r = gs_number( - gs_number_value(a));
                drop(a);
                push(v, r);
                break;
            }
            case OP_NOT : {
                GSValue a = popv(v), r = gs_bool( ! gs_truthy(a));
                drop(a);
                push(v, r);
                break;
            }
            case OP_JUMP : f->ip = (size_t) in.arg;
            break;
            case OP_JUMP_IF_FALSE : {
                GSValue a = popv(v);
                int b = ! gs_truthy(a);
                drop(a);
                if(b) f->ip = (size_t) in.arg;
                break;
            }
            case OP_JUMP_IF_TRUE : {
                GSValue a = popv(v);
                int b = gs_truthy(a);
                drop(a);
                if(b) f->ip = (size_t) in.arg;
                break;
            }
            case OP_CALL : if( ! do_call(v, in.arg, f)) return 1;
            break;
            case OP_RETURN : {
                GSValue r = popv(v);
                Frame old = * f;
                gsprof_leave_function();
                env_release(old.env);
                v->fp--;
                v->sp = old.base;
                if(v->fp == stop_fp) {
                    if(result) * result = r;
                    else drop(r);
                    return v->errors ? 1 : 0;
                }
                push(v, r);
                break;
            }
            case OP_BUILD_ARRAY : {
                size_t n = (size_t) in.arg;
                if(v->sp < n) {
                    runtime(v, f, "stack underflow in array");
                    return 1;
                }
                size_t base = v->sp - n;
                GSValue a = gs_array();
                for(size_t i = base;
                i < v->sp;
                i++) gs_array_push(& a, v->stack[i]);
                for(size_t i = base;
                i < v->sp;
                i++) drop(v->stack[i]);
                v->sp = base;
                push(v, a);
                break;
            }
            case OP_BUILD_OBJECT : {
                size_t n = (size_t) in.arg;
                if(v->sp < 2 * n) {
                    runtime(v, f, "stack underflow in object");
                    return 1;
                }
                size_t base = v->sp - 2 * n;
                GSValue o = gs_object();
                for(size_t i = 0;
                i < n;
                i++) gs_object_set(& o, gs_cstring(v->stack[base + 2 * i]), v->stack[base + 2 * i + 1]);
                for(size_t i = base;
                i < v->sp;
                i++) drop(v->stack[i]);
                v->sp = base;
                push(v, o);
                break;
            }
            case OP_GET_INDEX : {
                GSValue idx = popv(v), obj = popv(v), r = gs_index(obj, idx);
                drop(obj);
                drop(idx);
                push(v, r);
                break;
            }
            case OP_SET_INDEX : {
                GSValue val = popv(v), idx = popv(v), obj = popv(v);
                gs_set_index(obj, idx, val);
                drop(val);
                drop(idx);
                push(v, obj);
                break;
            }
            case OP_GET_MEMBER : {
                GSValue obj = popv(v), r = gs_object_get(obj, f->code->names[in.arg]);
                drop(obj);
                push(v, r);
                break;
            }
            case OP_SET_MEMBER : {
                GSValue val = popv(v), key = popv(v), obj = popv(v);
                gs_object_set(& obj, gs_cstring(key), val);
                drop(val);
                drop(key);
                push(v, obj);
                break;
            }
            case OP_MAKE_FUNCTION : push(v, gs_function(f->code->children[in.arg], f->env));
            break;
            case OP_ITER_INIT : {
                GSValue x = popv(v);
                push(v, gs_iterator(x));
                drop(x);
                break;
            }
            case OP_ITER_NEXT : if( ! iter_next(v, f, in.arg)) return 1;
            break;
            case OP_IMPORT : {
                const char * n = gs_cstring(f->code->constants[in.arg]);
                GSValue mod;
                if( ! module_load(v, f, n, & mod)) return 1;
                char *binding = strdup(n);
                if (!binding) exit(2);
                if (has_suffix(binding, ".gsve")) binding[strlen(binding) - 5] = 0;
                else if (has_suffix(binding, ".so")) binding[strlen(binding) - 3] = 0;
                char *base_name = strrchr(binding, '/');
                if (base_name) memmove(binding, base_name + 1, strlen(base_name + 1) + 1);
                for (char *ch = binding; *ch; ch++) if (*ch == '-' || *ch == '.') *ch = '_';
                env_define(f->env, binding, mod);
                free(binding);
                drop(mod);
                break;
            }
            case OP_FROM_IMPORT : {
                size_t n = (size_t) in.arg;
                if(v->sp < n + 1) {
                    runtime(v, f, "stack underflow in import");
                    return 1;
                }
                GSValue * names = calloc(n, sizeof * names);
                for(size_t i = n;
                i > 0;
                i--) names[i - 1] = popv(v);
                GSValue module_name = popv(v);
                GSValue module;
                if( ! module_load(v, f, gs_cstring(module_name), & module)) {
                    for(size_t i = 0;
                    i < n;
                    i++) drop(names[i]);
                    free(names);
                    drop(module_name);
                    return 1;
                }
                for(size_t i = 0;
                i < n;
                i++) {
                    GSValue name = names[i], val = gs_object_get(module, gs_cstring(name));
                    if(val.type == V_NULL) {
                        char msg[256];
                        snprintf(msg, sizeof msg, "The module does not export '%s'. Check the module name and the exported function or value.", gs_cstring(name));
                        runtime(v, f, msg);
                    }
                    else env_define(f->env, gs_cstring(name), val);
                    drop(val);
                    drop(name);
                }
                free(names);
                drop(module);
                drop(module_name);
                break;
            }
            case OP_HALT : return v->errors ? 1 : 0;
            default : runtime(v, f, "unknown opcode");
            return 1;
        }
    }
    return v->errors ? 1 : 0;
}
int vm_run(GSVM * v, GSCode * entry) {
    if( ! v || ! entry) return 1;
    push_frame(v, entry, v->globals);
    GSValue result = gs_null();
    int rc = vm_execute(v, 0, & result);
    for(size_t i = v->fp;
    i > 0;
    i--) gsprof_leave_function();
    if(result.type != V_NULL) gs_release(result);
    return rc;
}
/* Performs the operation described by this helper and manages its VM values. */
static int vm_call(void * context, GSValue function, GSValue * args, size_t argc, GSValue * out) {
    GSVM * v = (GSVM *) context;
    if( ! v || function.type != V_FUNCTION) return 0;
    size_t stop_fp = v->fp;
    GSEnvironment * env = env_new(function.as.function.closure);
    for(int i = 0;
    i < function.as.function.code->param_count;
    i++) {
        GSValue a = i < (int) argc ? args[i] : gs_null();
        if(i < (int) function.as.function.code->name_count) env_define(env, function.as.function.code->names[i], a);
    }
    push_frame(v, function.as.function.code, env);
    env_release(env);
    GSValue result = gs_null();
    int rc = vm_execute(v, stop_fp, & result);
    if(out) * out = result;
    else if(result.type != V_NULL) gs_release(result);
    return rc == 0;
}
