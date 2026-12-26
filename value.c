#include "value.h"
#include "bytecode.h"
#include "lexer.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct GSContainerNode { int type; void *ptr; size_t incoming; int marked; struct GSContainerNode *next; } GSContainerNode;
#define GS_GC_ENV 100
static GSContainerNode *gs_containers;
static int gs_sweeping;
static void gs_track_container(int type, void *ptr);
static void gs_untrack_container(int type, void *ptr);
static GSContainerNode *gs_find_container(int type, void *ptr);
/* Duplicate a C string and stop on allocation failure. */
static char * sd(const char * s) {
    char * p = strdup(s ? s:"");
    if (!p)exit(2);
    return p;
}
/* Map an internal value tag to its public type name. */
const char * gs_type_name(GSValueType t) {
    switch (t) {
        case V_NULL:return "null";
        case V_NUMBER:return "number";
        case V_BOOL:return "bool";
        case V_STRING:return "string";
        case V_ARRAY:return "array";
        case V_OBJECT:return "object";
        case V_FUNCTION:return "function";
        case V_NATIVE:return "native function";
        case V_ITER:return "iterator";
        default:return "unknown";
    }
}
/* Value constructors initialize each supported runtime value. */
GSValue gs_null(void) {
    return(GSValue) {
        .type = V_NULL
    };
}
GSValue gs_number(double n) {
    return(GSValue) {
        .type = V_NUMBER, .as.number = n
    };
}
GSValue gs_bool(int b) {
    return(GSValue) {
        .type = V_BOOL, .as.boolean = !!b
    };
}
/* Allocate an owned string and initialize its reference count. */
GSValue gs_string(const char * s) {
    GSValue v =  {
        .type = V_STRING
    };
    v.as.string.data = sd(s);
    v.as.string.refs = malloc(sizeof *v.as.string.refs);
    if (!v.as.string.refs) exit(2);
    *v.as.string.refs = 1;
    return v;
}
/* Allocate an empty reference-counted array. */
GSValue gs_array(void) {
    GSValue v =  {
        .type = V_ARRAY
    };
    v.as.array = calloc(1, sizeof * v.as.array);
    if (!v.as.array)exit(2);
    v.as.array->refs = 1;
    gs_track_container(V_ARRAY, v.as.array);
    return v;
}
/* Allocate an empty reference-counted object. */
GSValue gs_object(void) {
    GSValue v =  {
        .type = V_OBJECT
    };
    v.as.object = calloc(1, sizeof * v.as.object);
    if (!v.as.object)exit(2);
    v.as.object->refs = 1;
    gs_track_container(V_OBJECT, v.as.object);
    return v;
}
/* Wrap a native C callback in a runtime value. */
GSValue gs_native(GSNativeFn f) {
    return(GSValue) {
        .type = V_NATIVE, .as.native = f
    };
}
/* Create an iterator retaining a copy of its source value. */
GSValue gs_iterator(GSValue v) {
    GSValue x =  {
        .type = V_ITER
    };
    x.as.iter = calloc(1, sizeof * x.as.iter);
    if (!x.as.iter)exit(2);
    x.as.iter->refs = 1;
    x.as.iter->iterable = gs_copy(v);
    gs_track_container(V_ITER, x.as.iter);
    return x;
}
/* Create a function value retaining bytecode and its closure. */
GSValue gs_function(GSCode * c, GSEnvironment * e) {
    GSValue v =  {
        .type = V_FUNCTION
    };
    v.as.function.code = c;
    v.as.function.closure = e;
    code_retain(c);
    env_retain(e);
    return v;
}
/* Increase ownership references for heap-backed values. */
void gs_retain(GSValue v) {
    switch (v.type) {
        case V_STRING:if(v.as.string.refs)(*v.as.string.refs)++;
        break;
        case V_ARRAY:v.as.array->refs++;
        break;
        case V_OBJECT:v.as.object->refs++;
        break;
        case V_FUNCTION:code_retain(v.as.function.code);
        env_retain(v.as.function.closure);
        break;
        case V_ITER:v.as.iter->refs++;
        break;
        default:break;
    }
}
/* Release a value and recursively free data at the final reference. */
void gs_release(GSValue v) {
    switch (v.type) {
        case V_STRING:if (v.as.string.data && v.as.string.refs && --(*v.as.string.refs) == 0) { free(v.as.string.data); free(v.as.string.refs); }
        break;
        case V_ARRAY:if (gs_sweeping) { GSContainerNode *n=gs_find_container(V_ARRAY,v.as.array); if(n&&n->marked&&v.as.array->refs)v.as.array->refs--; break; }
        if (--v.as.array->refs == 0) {
            gs_untrack_container(V_ARRAY, v.as.array);
            for (size_t i = 0; i < v.as.array->count; i++)gs_release(v.as.array->items[i]);
            free(v.as.array->items);
            free(v.as.array);
        }
        break;
        case V_OBJECT:if (gs_sweeping) { GSContainerNode *n=gs_find_container(V_OBJECT,v.as.object); if(n&&n->marked&&v.as.object->refs)v.as.object->refs--; break; }
        if (--v.as.object->refs == 0) {
            gs_untrack_container(V_OBJECT, v.as.object);
            for (size_t i = 0; i < v.as.object->count; i++) {
                free(v.as.object->items[i].key);
                gs_release(v.as.object->items[i].value);
            }
            free(v.as.object->items);
            free(v.as.object);
        }
        break;
        case V_FUNCTION:code_release(v.as.function.code);
        env_release(v.as.function.closure);
        break;
        case V_ITER:if (gs_sweeping) { GSContainerNode *n=gs_find_container(V_ITER,v.as.iter); if(n&&n->marked&&v.as.iter->refs)v.as.iter->refs--; break; }
        if (--v.as.iter->refs == 0) { gs_untrack_container(V_ITER,v.as.iter); gs_release(v.as.iter->iterable); free(v.as.iter); }
        break;
        default:break;
    }
}
/* Copy a value while retaining shared heap-backed storage. */
GSValue gs_copy(GSValue v) {
    gs_retain(v);
    return v;
}
/* Append a retained element, expanding storage when required. */
void gs_array_push(GSValue * a, GSValue v) {
    if (!a || a->type != V_ARRAY)return;
    GSArray * x = a->as.array;
    if (x->count == x->capacity) {
        size_t c = x->capacity ? x->capacity * 2:8;
        x->items = realloc(x->items, c * sizeof * x->items);
        if (!x->items)exit(2);
        x->capacity = c;
    }
    x->items[x->count++] = gs_copy(v);
}
/* Return the array length, or zero for a non-array value. */
size_t gs_array_count(GSValue v) {
    return v.type == V_ARRAY ? v.as.array->count:0;
}
/* Read an element as a retained copy; return null when out of range. */
GSValue gs_array_get(GSValue v, size_t index) {
    if (v.type != V_ARRAY || index >= v.as.array->count)return gs_null();
    return gs_copy(v.as.array->items[index]);
}
/* Replace or extend an array slot while releasing its old value. */
int gs_array_set(GSValue * v, size_t index, GSValue value) {
    if (!v || v->type != V_ARRAY)return 0;
    while (index >= v->as.array->count)gs_array_push(v, gs_null());
    gs_release(v->as.array->items[index]);
    v->as.array->items[index] = gs_copy(value);
    return 1;
}
/* Remove and return the last element, transferring its ownership. */
GSValue gs_array_pop(GSValue * v) {
    if (!v || v->type != V_ARRAY || v->as.array->count == 0)return gs_null();
    GSArray * a = v->as.array;
    GSValue out = a->items[--a->count];
    a->items[a->count] = gs_null();
    return out;
}
/* Implement indexed reads for arrays, strings, and objects. */
GSValue gs_index(GSValue o, GSValue i) {
    if (o.type == V_ARRAY) {
        long n = (long)gs_number_value(i);
        if (n >= 0 && (size_t)n < o.as.array->count)return gs_copy(o.as.array->items[n]);
    }
    if (o.type == V_STRING) {
        long n = (long)gs_number_value(i);
        size_t z = strlen(o.as.string.data);
        if (n >= 0 && (size_t)n < z) {
            char b[2] =  {
                o.as.string.data[n], 0
            };
            return gs_string(b);
        }
    }
    if (o.type == V_OBJECT)return gs_object_get(o, gs_cstring(i));
    return gs_null();
}
/* Implement indexed writes for arrays and objects. */
int gs_set_index(GSValue o, GSValue i, GSValue v) {
    if (o.type == V_ARRAY) {
        long n = (long)gs_number_value(i);
        if (n < 0)return 0;
        while ((size_t)n >= o.as.array->count)gs_array_push(&o, gs_null());
        gs_release(o.as.array->items[n]);
        o.as.array->items[n] = gs_copy(v);
        return 1;
    }
    if (o.type == V_OBJECT) {
        gs_object_set(&o, gs_cstring(i), v);
        return 1;
    }
    return 0;
}
/* Insert or replace a property while preserving value ownership. */
void gs_object_set(GSValue * o, const char * k, GSValue v) {
    if (!o || o->type != V_OBJECT || !k)return;
    GSObject * x = o->as.object;
    for (size_t i = 0; i < x->count; i++)if (!strcmp(x->items[i].key, k)) {
        gs_release(x->items[i].value);
        x->items[i].value = gs_copy(v);
        return;
    }
    if (x->count == x->capacity) {
        size_t c = x->capacity ? x->capacity * 2:8;
        x->items = realloc(x->items, c * sizeof * x->items);
        if (!x->items)exit(2);
        x->capacity = c;
    }
    x->items[x->count].key = sd(k);
    x->items[x->count++].value = gs_copy(v);
}
/* Find a property and return its value as a retained copy. */
GSValue gs_object_get(GSValue o, const char * k) {
    if (o.type != V_OBJECT || !k)return gs_null();
    for (size_t i = 0; i < o.as.object->count; i++)if (!strcmp(o.as.object->items[i].key, k))return gs_copy(o.as.object->items[i].value);
    return gs_null();
}
/* Return the number of properties in an object. */
size_t gs_object_count(GSValue v) {
    return v.type == V_OBJECT ? v.as.object->count:0;
}
/* Return a property key by index, or NULL for an invalid index. */
const char * gs_object_key(GSValue v, size_t index) {
    if (v.type != V_OBJECT || index >= v.as.object->count)return NULL;
    return v.as.object->items[index].key;
}
/* Create a lexical scope and retain its parent scope. */
GSEnvironment * env_new(GSEnvironment * p) {
    GSEnvironment * e = calloc(1, sizeof * e);
    if (!e)exit(2);
    e->refs = 1;
    gs_track_container(GS_GC_ENV, e);
    e->parent = p;
    if (p)env_retain(p);
    return e;
}
/* Retain an environment shared by closures or nested scopes. */
void env_retain(GSEnvironment * e) {
    if (e)e->refs++;
}
/* Free bindings and release the parent when the scope is unreferenced. */
void env_clear(GSEnvironment *e) {
    if(!e)return;
    GSBinding*b=e->bindings;e->bindings=NULL;
    while(b){GSBinding*next=b->next;free(b->name);gs_release(b->value);free(b);b=next;}
}
void env_release(GSEnvironment * e) {
    if (!e) return;
    if (gs_sweeping) { GSContainerNode *n=gs_find_container(GS_GC_ENV,e); if(n&&n->marked&&e->refs)e->refs--; return; }
    if (--e->refs)return;
    gs_untrack_container(GS_GC_ENV, e);
    GSEnvironment * p = e->parent;
    env_clear(e);
    free(e);
    env_release(p);
}
/* Add a new name/value binding to the current scope. */
void env_define(GSEnvironment * e, const char * n, GSValue v) {
    GSBinding * b = calloc(1, sizeof * b);
    if (!b)exit(2);
    b->name = sd(n);
    b->value = gs_copy(v);
    b->next = e->bindings;
    e->bindings = b;
}
/* Update the nearest matching binding in the scope chain. */
int env_set(GSEnvironment * e, const char * n, GSValue v) {
    for (GSEnvironment * x = e; x; x = x->parent)for (GSBinding * b = x->bindings; b; b = b->next)if (!strcmp(b->name, n)) {
        gs_release(b->value);
        b->value = gs_copy(v);
        return 1;
    }
    return 0;
}
/* Search parent scopes and return a retained copy of a binding. */
int env_get(GSEnvironment * e, const char * n, GSValue * out) {
    for (GSEnvironment * x = e; x; x = x->parent)for (GSBinding * b = x->bindings; b; b = b->next)if (!strcmp(b->name, n)) {
         * out = gs_copy(b->value);
        return 1;
    }
    return 0;
}
/* Apply the language's truthiness rules to a runtime value. */
int gs_truthy(GSValue v) {
    switch (v.type) {
        case V_NULL:return 0;
        case V_BOOL:return v.as.boolean;
        case V_NUMBER:return v.as.number != 0;
        case V_STRING:return v.as.string.data[0] != 0;
        case V_ARRAY:return v.as.array->count != 0;
        case V_OBJECT:return v.as.object->count != 0;
        default:return 1;
    }
}
/* Convert numeric values, booleans, and numeric strings to double. */
double gs_number_value(GSValue v) {
    if (v.type == V_NUMBER)return v.as.number;
    if (v.type == V_BOOL)return v.as.boolean;
    if (v.type == V_STRING)return strtod(v.as.string.data, NULL);
    return 0;
}
/* Convert a runtime value to its C-string representation. */
const char * gs_cstring(GSValue v) {
    static char buf[128];
    switch (v.type) {
        case V_STRING:return v.as.string.data;
        case V_NULL:return "null";
        case V_BOOL:return v.as.boolean ? "true":"false";
        case V_NUMBER:snprintf(buf, sizeof buf, "%.15g", v.as.number);
        return buf;
        case V_ARRAY:return "[array]";
        case V_OBJECT:return "[object]";
        case V_FUNCTION:return "[function]";
        case V_NATIVE:return "[native function]";
        case V_ITER:return "[iterator]";
    }
    return "null";
}
/* Print arrays and objects recursively and scalar values directly. */
void gs_print(FILE * f, GSValue v) {
    switch (v.type) {
        case V_ARRAY:fputc('[', f);
        for (size_t i = 0; i < v.as.array->count; i++) {
            if (i)fputs(", ", f);
            gs_print(f, v.as.array->items[i]);
        }
        fputc(']', f);
        break;
        case V_OBJECT:fputc('{', f);
        for (size_t i = 0; i < v.as.object->count; i++) {
            if (i)fputs(", ", f);
            fprintf(f, "%s: ", v.as.object->items[i].key);
            gs_print(f, v.as.object->items[i].value);
        }
        fputc('}', f);
        break;
        default:fputs(gs_cstring(v), f);
    }
}
/* Compare scalar values and use identity for reference-backed values. */
int gs_equal(GSValue a, GSValue b) {
    if ((a.type == V_NUMBER && b.type == V_BOOL) || (a.type == V_BOOL && b.type == V_NUMBER))return gs_number_value(a) == gs_number_value(b);
    if (a.type != b.type)return 0;
    switch (a.type) {
        case V_NULL:return 1;
        case V_NUMBER:return a.as.number == b.as.number;
        case V_BOOL:return a.as.boolean == b.as.boolean;
        case V_STRING:return!strcmp(a.as.string.data, b.as.string.data);
        case V_ARRAY:return a.as.array == b.as.array;
        case V_OBJECT:return a.as.object == b.as.object;
        case V_ITER:return a.as.iter == b.as.iter;
        default:return a.as.function.code == b.as.function.code && a.as.function.closure == b.as.function.closure;
    }
}
/* Evaluate a supported binary operator and return its result. */
GSValue gs_binary(int op, GSValue a, GSValue b) {
    if (op == TOK_EQUAL_EQUAL)return gs_bool(gs_equal(a, b));
    if (op == TOK_BANG_EQUAL)return gs_bool(!gs_equal(a, b));
    if (op == TOK_LESS)return gs_bool(gs_number_value(a) < gs_number_value(b));
    if (op == TOK_LESS_EQUAL)return gs_bool(gs_number_value(a) <= gs_number_value(b));
    if (op == TOK_GREATER)return gs_bool(gs_number_value(a) > gs_number_value(b));
    if (op == TOK_GREATER_EQUAL)return gs_bool(gs_number_value(a) >= gs_number_value(b));
    if (op == TOK_PLUS && (a.type == V_STRING || b.type == V_STRING)) {
        const char * x = gs_cstring(a),  * y = gs_cstring(b);
        size_t n = strlen(x) + strlen(y) + 1;
        char * s = malloc(n);
        if (!s)exit(2);
        snprintf(s, n, "%s%s", x, y);
        GSValue v = gs_string(s);
        free(s);
        return v;
    }
    double x = gs_number_value(a), y = gs_number_value(b);
    switch (op) {
        case TOK_PLUS:return gs_number(x + y);
        case TOK_MINUS:return gs_number(x - y);
        case TOK_STAR:return gs_number(x * y);
        case TOK_SLASH:return y == 0 ? gs_null():gs_number(x / y);
        case TOK_PERCENT:return y == 0 ? gs_null():gs_number(fmod(x, y));
        default:return gs_null();
    }
}


static void gs_track_container(int type, void *ptr) {
    GSContainerNode *n=malloc(sizeof *n); if(!n) abort();
    n->type=type;n->ptr=ptr;n->incoming=0;n->marked=0;n->next=gs_containers;gs_containers=n;
    static size_t allocations_since_collection;
    if (++allocations_since_collection >= 256) { allocations_since_collection=0; (void)gs_collect_cycles(); }
}
static GSContainerNode *gs_find_container(int type, void *ptr) {
    for(GSContainerNode*n=gs_containers;n;n=n->next)if(n->type==type&&n->ptr==ptr)return n;
    return NULL;
}
static void gs_untrack_container(int type, void *ptr) {
    GSContainerNode**link=&gs_containers;
    while(*link){GSContainerNode*n=*link;if(n->type==type&&n->ptr==ptr){*link=n->next;free(n);return;}link=&n->next;}
}
static void gs_gc_env_edge(GSEnvironment *env,int mark,int*changed) {
    if(!env)return;
    GSContainerNode*n=gs_find_container(GS_GC_ENV,env);if(!n)return;
    if(mark){if(!n->marked){n->marked=1;*changed=1;}}else n->incoming++;
}
static void gs_gc_edge(GSValue v,int mark,int*changed) {
    void*p=NULL;int type=0;
    if(v.type==V_ARRAY){p=v.as.array;type=V_ARRAY;}
    else if(v.type==V_OBJECT){p=v.as.object;type=V_OBJECT;}
    else if(v.type==V_ITER){p=v.as.iter;type=V_ITER;}
    else if(v.type==V_FUNCTION){p=v.as.function.closure;type=GS_GC_ENV;}
    else return;
    GSContainerNode*n=gs_find_container(type,p);if(!n)return;
    if(mark){if(!n->marked){n->marked=1;*changed=1;}}else n->incoming++;
}
static void gs_gc_visit(GSContainerNode*n,int mark,int*changed) {
    if(n->type==V_ARRAY){GSArray*a=n->ptr;for(size_t i=0;i<a->count;i++)gs_gc_edge(a->items[i],mark,changed);}
    else if(n->type==V_OBJECT){GSObject*o=n->ptr;for(size_t i=0;i<o->count;i++)gs_gc_edge(o->items[i].value,mark,changed);}
    else if(n->type==V_ITER)gs_gc_edge(((GSIterator*)n->ptr)->iterable,mark,changed);
    else {
        GSEnvironment*e=n->ptr;
        gs_gc_env_edge(e->parent,mark,changed);
        for(GSBinding*b=e->bindings;b;b=b->next)gs_gc_edge(b->value,mark,changed);
    }
}
static size_t gs_gc_refs(GSContainerNode*n) {
    if(n->type==V_ARRAY)return ((GSArray*)n->ptr)->refs;
    if(n->type==V_OBJECT)return ((GSObject*)n->ptr)->refs;
    if(n->type==V_ITER)return ((GSIterator*)n->ptr)->refs;
    return ((GSEnvironment*)n->ptr)->refs;
}
static void gs_gc_release_edges(GSContainerNode*n) {
    if(n->type==V_ARRAY){GSArray*a=n->ptr;for(size_t i=0;i<a->count;i++)gs_release(a->items[i]);}
    else if(n->type==V_OBJECT){GSObject*o=n->ptr;for(size_t i=0;i<o->count;i++)gs_release(o->items[i].value);}
    else if(n->type==V_ITER)gs_release(((GSIterator*)n->ptr)->iterable);
    else {
        GSEnvironment*e=n->ptr;
        if(e->parent)env_release(e->parent);
        for(GSBinding*b=e->bindings;b;b=b->next)gs_release(b->value);
    }
}
/* Trial-deletion collector for cyclic arrays, objects, iterators and lexical
   environments. External references seed marking; unreachable cycles sweep. */
size_t gs_collect_cycles(void) {
    if(gs_sweeping)return 0;
    for(GSContainerNode*n=gs_containers;n;n=n->next){n->incoming=0;n->marked=0;}
    for(GSContainerNode*n=gs_containers;n;n=n->next)gs_gc_visit(n,0,NULL);
    for(GSContainerNode*n=gs_containers;n;n=n->next)
        if(gs_gc_refs(n)>n->incoming)n->marked=1;
    int changed=1;
    while(changed){changed=0;for(GSContainerNode*n=gs_containers;n;n=n->next)if(n->marked)gs_gc_visit(n,1,&changed);}
    size_t collected=0;gs_sweeping=1;
    for(GSContainerNode*n=gs_containers;n;n=n->next)if(!n->marked)gs_gc_release_edges(n);
    GSContainerNode**link=&gs_containers;
    while(*link){
        GSContainerNode*n=*link;
        if(n->marked){link=&n->next;continue;}
        *link=n->next;
        if(n->type==V_ARRAY){GSArray*a=n->ptr;free(a->items);free(a);}
        else if(n->type==V_OBJECT){GSObject*o=n->ptr;for(size_t i=0;i<o->count;i++)free(o->items[i].key);free(o->items);free(o);}
        else if(n->type==V_ITER)free(n->ptr);
        else {
            GSEnvironment*e=n->ptr;
            GSBinding*b=e->bindings;
            while(b){GSBinding*next=b->next;free(b->name);free(b);b=next;}
            free(e);
        }
        free(n);collected++;
    }
    gs_sweeping=0;return collected;
}
size_t gs_memory_tracked_count(void){size_t n=0;for(GSContainerNode*x=gs_containers;x;x=x->next)n++;return n;}
void *gs_memory_allocate(size_t n){return malloc(n?n:1);}
void *gs_memory_reallocate(void*p,size_t n){return realloc(p,n?n:1);}
void gs_memory_deallocate(void*p){free(p);}
