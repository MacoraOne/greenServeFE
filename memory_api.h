#ifndef GSFE_MEMORY_API_H
#define GSFE_MEMORY_API_H
#include <stddef.h>
#include <stdint.h>
#include "value.h"
#define GSFE_MEMORY_API_VERSION 1u
typedef int (*GSMemoryValueVisitor)(GSValue value, void *user_data);
typedef struct GSMemoryAPI {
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
} GSMemoryAPI;
#endif
