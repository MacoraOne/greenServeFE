#ifndef GSFE_MODULE_H
#define GSFE_MODULE_H

#include <stddef.h>
#include <stdint.h>
#include "value.h"
#include "memory_api.h"

#define GSFE_MODULE_ABI_VERSION 1u
#define GSFE_MODULE_INIT_SYMBOL "greenServeFE_module_init"

/*
 * Native ownership contract:
 * - A GSNativeFn's args array and each argument value are borrowed for the
 *   duration of the call. Do not release them. Use api->copy/retain if a
 *   value must outlive the call.
 * - A native callback returns one owned GSValue; ownership transfers to the
 *   VM. Return gs_null()/api->null() when there is no result.
 * - Constructors, copy(), array_get(), and object_get() return owned values.
 *   release() consumes one owned reference. retain() creates one additional
 *   owned reference. array_push/set and object_set retain their input values.
 * - cstring() and object_key() return borrowed pointers. Do not keep them
 *   after the source value is released or mutated.
 * - Root registration borrows the address of a GSValue, not the value itself;
 *   keep that address stable until unregister_root() and keep the value's
 *   ordinary ownership reference alive.
 */

typedef struct GSNativeAPI {
    uint32_t abi_version;
    GSValue (*null)(void);
    GSValue (*number)(double);
    GSValue (*boolean)(int);
    GSValue (*string)(const char *);
    GSValue (*object)(void);
    GSValue (*array)(void);
    GSValue (*native)(GSNativeFn);
    GSValue (*copy)(GSValue);
    void (*retain)(GSValue);
    void (*release)(GSValue);
    void (*array_push)(GSValue *, GSValue);
    size_t (*array_count)(GSValue);
    GSValue (*array_get)(GSValue, size_t);
    int (*array_set)(GSValue *, size_t, GSValue);
    size_t (*object_count)(GSValue);
    const char *(*object_key)(GSValue, size_t);
    void (*object_set)(GSValue *, const char *, GSValue);
    GSValue (*object_get)(GSValue, const char *);
    const char *(*cstring)(GSValue);
    int (*truthy)(GSValue);
    double (*number_value)(GSValue);
    void (*print)(FILE *, GSValue);
    void *context;
    int (*call)(void *, GSValue, GSValue *, size_t, GSValue *);

    /* Versioned optional extension; appended after the ABI v1 prefix. */
    GSMemoryAPI memory;
} GSNativeAPI;

typedef GSValue (*GSModuleInit)(const GSNativeAPI *api);

#endif
