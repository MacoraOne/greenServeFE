#include "module_api.h"

#include <stdlib.h>
#include <string.h>

static const GSNativeAPI *gs_api;

static const char *value_type_name(GSValue value) {
    switch (value.type) {
        case V_NULL: return "null";
        case V_NUMBER: return "number";
        case V_BOOL: return "boolean";
        case V_STRING: return "string";
        case V_ARRAY: return "array";
        case V_OBJECT: return "object";
        case V_FUNCTION: return "function";
        case V_NATIVE: return "native";
        case V_ITER: return "iterator";
        default: return "unknown";
    }
}

static GSValue native_version(GSValue *args, size_t count) {
    (void)args;
    (void)count;
    return gs_api->string("1.0.0");
}

static GSValue native_abi_version(GSValue *args, size_t count) {
    (void)args;
    (void)count;
    return gs_api->number((double)GSFE_MODULE_ABI_VERSION);
}

static GSValue native_echo(GSValue *args, size_t count) {
    if (count < 1) return gs_api->null();
    return gs_api->copy(args[0]);
}

static GSValue native_type_of(GSValue *args, size_t count) {
    if (count < 1) return gs_api->null();
    return gs_api->string(value_type_name(args[0]));
}

static GSValue native_sum(GSValue *args, size_t count) {
    double total = 0.0;

    for (size_t i = 0; i < count; ++i) {
        if (args[i].type != V_NUMBER) return gs_api->null();
        total += gs_api->number_value(args[i]);
    }

    return gs_api->number(total);
}

static GSValue native_object_keys(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_OBJECT) return gs_api->array();

    GSValue keys = gs_api->array();
    size_t length = gs_api->object_count(args[0]);

    for (size_t i = 0; i < length; ++i) {
        const char *key = gs_api->object_key(args[0], i);
        if (key) {
            GSValue item = gs_api->string(key);
            gs_api->array_push(&keys, item);
            gs_api->release(item);
        }
    }

    return keys;
}

static GSValue native_inspect(GSValue *args, size_t count) {
    if (count < 1) return gs_api->null();

    GSValue result = gs_api->object();
    GSValue type = gs_api->string(value_type_name(args[0]));
    GSValue truthy = gs_api->boolean(gs_api->truthy(args[0]));

    gs_api->object_set(&result, "type", type);
    gs_api->object_set(&result, "truthy", truthy);
    gs_api->release(type);
    gs_api->release(truthy);

    if (args[0].type == V_NUMBER) {
        GSValue number = gs_api->number(gs_api->number_value(args[0]));
        gs_api->object_set(&result, "number", number);
        gs_api->release(number);
    } else if (args[0].type == V_STRING) {
        const char *text = gs_api->cstring(args[0]);
        GSValue length = gs_api->number(text ? (double)strlen(text) : 0.0);
        gs_api->object_set(&result, "string_length", length);
        gs_api->release(length);
    } else if (args[0].type == V_ARRAY) {
        GSValue length = gs_api->number((double)gs_api->array_count(args[0]));
        gs_api->object_set(&result, "length", length);
        gs_api->release(length);
    } else if (args[0].type == V_OBJECT) {
        GSValue length = gs_api->number((double)gs_api->object_count(args[0]));
        gs_api->object_set(&result, "property_count", length);
        gs_api->release(length);
    }

    return result;
}

static GSValue native_array_copy(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_ARRAY) return gs_api->null();

    GSValue result = gs_api->array();
    size_t length = gs_api->array_count(args[0]);

    for (size_t i = 0; i < length; ++i) {
        GSValue item = gs_api->array_get(args[0], i);
        gs_api->array_push(&result, item);
        gs_api->release(item);
    }

    return result;
}

GSValue greenServeFE_module_init(const GSNativeAPI *api) {
    if (!api || api->abi_version != GSFE_MODULE_ABI_VERSION) {
        return api && api->null ? api->null() : (GSValue){0};
    }

    gs_api = api;

    GSValue module = gs_api->object();

    gs_api->object_set(&module, "version", gs_api->native(native_version));
    gs_api->object_set(&module, "abi_version", gs_api->native(native_abi_version));
    gs_api->object_set(&module, "echo", gs_api->native(native_echo));
    gs_api->object_set(&module, "type_of", gs_api->native(native_type_of));
    gs_api->object_set(&module, "sum", gs_api->native(native_sum));
    gs_api->object_set(&module, "object_keys", gs_api->native(native_object_keys));
    gs_api->object_set(&module, "inspect", gs_api->native(native_inspect));
    gs_api->object_set(&module, "array_copy", gs_api->native(native_array_copy));

    return module;
}
