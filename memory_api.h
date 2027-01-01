#ifndef GSFE_MEMORY_API_H
#define GSFE_MEMORY_API_H
#include <stddef.h>
#include <stdint.h>
#include "value.h"

/* Release 1.1.1 extends the v1 ABI by appending optional fields. */
#define GSFE_MEMORY_API_VERSION 1u
#define GSFE_MEMORY_API_RELEASE "1.1.1"

typedef enum GSMemoryCategory {
    GS_MEMORY_CATEGORY_VALUE = 0,
    GS_MEMORY_CATEGORY_VM_RUNTIME,
    GS_MEMORY_CATEGORY_BYTECODE,
    GS_MEMORY_CATEGORY_COMPILER,
    GS_MEMORY_CATEGORY_PARSER,
    GS_MEMORY_CATEGORY_LEXER,
    GS_MEMORY_CATEGORY_PROFILER,
    GS_MEMORY_CATEGORY_NATIVE_MODULE,
    GS_MEMORY_CATEGORY_OTHER,
    GS_MEMORY_CATEGORY_COUNT
} GSMemoryCategory;

typedef struct GSMemoryCategoryStats {
    size_t current_bytes;
    size_t peak_bytes;
    uint64_t allocations;
    uint64_t deallocations;
    uint64_t reallocations;
} GSMemoryCategoryStats;

typedef struct GSMemoryStats {
    size_t current_allocated_bytes;
    size_t peak_allocated_bytes;
    uint64_t allocation_count;
    uint64_t deallocation_count;
    uint64_t reallocation_count;
    size_t tracked_allocation_count;
    GSMemoryCategoryStats categories[GS_MEMORY_CATEGORY_COUNT];
} GSMemoryStats;

typedef struct GSGCStats {
    uint64_t collection_count;
    uint64_t total_duration_ns;
    uint64_t last_duration_ns;
    size_t total_collected_objects;
    size_t last_collected_objects;
    size_t tracked_objects;
} GSGCStats;

typedef int (*GSMemoryValueVisitor)(GSValue value, void *user_data);

/*
 * Memory API ownership rules:
 * visit_roots/visit_references pass values by borrowed copy to the visitor;
 * visitors must not release them. register_root stores a borrowed GSValue*
 * address and does not retain the value. The caller must keep both the
 * address and its normal owned value valid until unregister_root().
 * copy() returns a new owned reference; retain() adds one owned reference;
 * release() consumes one owned reference. Allocation functions return
 * memory owned by the caller and must be paired with deallocate/reallocate.
 *
 * GSMemoryStats describes allocations routed through the greenServeFE
 * allocator wrappers. It is not process RSS and cannot include allocations
 * made directly by libc, the OS, or modules that bypass these wrappers.
 */

typedef struct GSMemoryAPI {
    /* ABI v1 prefix: preserve field order for existing native modules. */
    uint32_t abi_version;
    size_t struct_size;
    void *context;
    int (*visit_roots)(void *, GSMemoryValueVisitor, void *);
    int (*visit_references)(GSValue, GSMemoryValueVisitor, void *);
    void *(*register_root)(void *, GSValue *);
    void (*unregister_root)(void *, void *);
    GSValue (*copy)(GSValue);
    void (*retain)(GSValue);
    void (*release)(GSValue);
    size_t (*collect)(void);
    size_t (*tracked_count)(void);
    void *(*allocate)(size_t);
    void *(*reallocate)(void *, size_t);
    void (*deallocate)(void *);

    /* Optional v1.1.1 extension. Check struct_size before using these. */
    int (*get_stats)(GSMemoryStats *);
    int (*get_gc_stats)(GSGCStats *);
    void *(*allocate_category)(uint32_t, size_t);
    void *(*calloc_category)(uint32_t, size_t, size_t);
    void *(*reallocate_category)(uint32_t, void *, size_t);
} GSMemoryAPI;

/* Core allocator hooks used by the VM translation units. */
void *gs_memory_allocate_category(uint32_t category, size_t size);
void *gs_memory_callocate_category(uint32_t category, size_t count, size_t size);
void *gs_memory_reallocate_category(uint32_t category, void *ptr, size_t size);
char *gs_memory_strdup_category(uint32_t category, const char *text);
void gs_memory_deallocate(void *ptr);
int gs_memory_get_stats(GSMemoryStats *out);
int gs_memory_get_gc_stats(GSGCStats *out);
void gs_memory_record_gc(size_t collected, uint64_t duration_ns, size_t tracked);
const char *gs_memory_category_name(uint32_t category);

#endif
