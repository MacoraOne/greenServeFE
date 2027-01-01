#include "module.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const GSNativeAPI *api;
static const char B[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Module-owned temporary allocations use the VM allocator when its complete
 * optional memory extension is present; libc remains the compatibility fallback. */
static int module_memory_ready(void) {
    return api && api->memory.abi_version == GSFE_MEMORY_API_VERSION &&
        api->memory.struct_size >= offsetof(GSMemoryAPI, deallocate) + sizeof(api->memory.deallocate) &&
        api->memory.allocate && api->memory.reallocate && api->memory.deallocate;
}
static void *module_alloc(size_t size) {
    return module_memory_ready() ? api->memory.allocate(size) : malloc(size);
}
static void *module_realloc(void *ptr, size_t size) {
    return module_memory_ready() ? api->memory.reallocate(ptr, size) : realloc(ptr, size);
}
static void module_free(void *ptr) {
    if (!ptr) return;
    if (module_memory_ready()) api->memory.deallocate(ptr);
    else free(ptr);
}
static void *module_calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    size_t bytes = count * size;
    void *ptr = module_alloc(bytes);
    if (ptr) memset(ptr, 0, bytes);
    return ptr;
}
static char *module_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *copy = module_alloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}


static GSValue enc(GSValue *a, size_t n) {
    if (n < 1) return api->null();
    const char *s = api->cstring(a[0]);
    if (!s) return api->null();
    size_t z = strlen(s);
    if (z > SIZE_MAX - 2) return api->null();
    size_t groups = (z + 2) / 3;
    if (groups > (SIZE_MAX - 1) / 4) return api->null();
    size_t out_size = groups * 4;
    char *out = module_alloc(out_size + 1);
    if (!out) return api->null();
    size_t j = 0;
    for (size_t i = 0; i < z; i += 3) {
        unsigned x = (unsigned char)s[i] << 16;
        if (i + 1 < z) x |= (unsigned char)s[i + 1] << 8;
        if (i + 2 < z) x |= (unsigned char)s[i + 2];
        out[j++] = B[(x >> 18) & 63];
        out[j++] = B[(x >> 12) & 63];
        out[j++] = i + 1 < z ? B[(x >> 6) & 63] : '=';
        out[j++] = i + 2 < z ? B[x & 63] : '=';
    }
    out[j] = 0;
    GSValue value = api->string(out);
    module_free(out);
    return value;
}
static int val(char c) {
    const char *p = strchr(B, c);
    return p ? (int)(p - B) : -1;
}
static GSValue dec(GSValue *a, size_t n) {
    if (n < 1) return api->null();
    const char *s = api->cstring(a[0]);
    if (!s) return api->null();
    size_t z = strlen(s);
    char *out = module_alloc(z + 1);
    if (!out) return api->null();
    size_t o = 0;
    for (size_t i = 0; i + 3 < z; i += 4) {
        int a1 = val(s[i]), a2 = val(s[i + 1]);
        if (a1 < 0 || a2 < 0) { module_free(out); return api->null(); }
        int a3 = s[i + 2] == '=' ? -1 : val(s[i + 2]);
        int a4 = s[i + 3] == '=' ? -1 : val(s[i + 3]);
        if ((a3 < 0 && s[i + 2] != '=') || (a4 < 0 && s[i + 3] != '=')) {
            module_free(out); return api->null();
        }
        unsigned x = ((unsigned)a1 << 18) | ((unsigned)a2 << 12);
        out[o++] = (char)(x >> 16);
        if (a3 >= 0) {
            x |= (unsigned)a3 << 6;
            out[o++] = (char)(x >> 8);
            if (a4 >= 0) { x |= (unsigned)a4; out[o++] = (char)x; }
        }
    }
    out[o] = 0;
    GSValue value = api->string(out);
    module_free(out);
    return value;
}
GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION) return (GSValue){0};
    api = native_api;
    GSValue module = api->object();
    GSValue version = api->string("1.0.1");
    api->object_set(&module, "version", version);
    api->release(version);
    GSValue encode = api->native(enc), decode = api->native(dec);
    api->object_set(&module, "encode", encode);
    api->object_set(&module, "decode", decode);
    api->release(encode);
    api->release(decode);
    return module;
}
