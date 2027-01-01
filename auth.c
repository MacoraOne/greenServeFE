#define _POSIX_C_SOURCE 200809L
#include "module.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AUTH_VERSION "1.0.1"
#define AUTH_DEFAULT_ITERATIONS 310000
#define AUTH_MIN_ITERATIONS 100000
#define AUTH_MAX_ITERATIONS 2000000
#define AUTH_SALT_BYTES 16
#define AUTH_KEY_BYTES 32
#define AUTH_MAX_TOKEN_BYTES 65536
#define AUTH_MAX_PASSWORD_BYTES (1024u * 1024u)
#define AUTH_MAX_HASH_TEXT_BYTES 256u
#define AUTH_MAX_MESSAGE_BYTES (1024u * 1024u)

static const GSNativeAPI *api;

static const char HEX[] = "0123456789abcdef";
static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/*
 * Native-module memory integration.
 *
 * The VM memory API is an optional, size-checked extension to the stable
 * native ABI prefix. Scratch buffers use the VM-provided allocator when
 * available and always return to the matching deallocator. Secret-bearing
 * buffers are cleansed by their callers before they are released.
 */
/*
 * Keep the allocator that created each scratch allocation beside the block.
 * This prevents a later API-pointer change from pairing VM memory with free()
 * (or vice versa). Auth scratch blocks are short-lived and never contain
 * GC-managed GSValue containers.
 */
typedef union {
    struct {
        void (*deallocate)(void *);
    } owner;
    max_align_t alignment;
} AuthAllocationHeader;

static int auth_memory_field_available(size_t offset, size_t field_size) {
    if (!api || api->abi_version < GSFE_MODULE_ABI_VERSION ||
        api->memory.abi_version < GSFE_MEMORY_API_VERSION)
        return 0;
    return offset <= api->memory.struct_size &&
           field_size <= api->memory.struct_size - offset;
}

static int auth_memory_api_ready(void) {
    return auth_memory_field_available(
               offsetof(GSMemoryAPI, allocate),
               sizeof(api->memory.allocate)) &&
           auth_memory_field_available(
               offsetof(GSMemoryAPI, deallocate),
               sizeof(api->memory.deallocate)) &&
           api->memory.allocate && api->memory.deallocate;
}

static int auth_root_api_ready(void) {
    return auth_memory_field_available(
               offsetof(GSMemoryAPI, unregister_root),
               sizeof(api->memory.unregister_root)) &&
           api->memory.context && api->memory.register_root &&
           api->memory.unregister_root;
}

static int auth_tracked_count_api_ready(void) {
    return auth_memory_field_available(
               offsetof(GSMemoryAPI, tracked_count),
               sizeof(api->memory.tracked_count)) &&
           api->memory.tracked_count;
}

static void *auth_alloc(size_t size) {
    size_t payload = size ? size : 1;
    if (payload > SIZE_MAX - sizeof(AuthAllocationHeader)) return NULL;
    size_t total = sizeof(AuthAllocationHeader) + payload;
    int use_vm_allocator = auth_memory_api_ready();
    void *raw = use_vm_allocator
        ? api->memory.allocate(total)
        : malloc(total);
    if (!raw) return NULL;
    AuthAllocationHeader *header = (AuthAllocationHeader *)raw;
    header->owner.deallocate = use_vm_allocator
        ? api->memory.deallocate
        : free;
    return (void *)(header + 1);
}

static void auth_free(void *pointer) {
    if (!pointer) return;
    AuthAllocationHeader *header =
        ((AuthAllocationHeader *)pointer) - 1;
    void (*deallocate)(void *) = header->owner.deallocate;
    OPENSSL_cleanse(header, sizeof(*header));
    if (deallocate) deallocate(header);
}

static char *auth_strdup(const char *source) {
    if (!source) return NULL;
    size_t length = strlen(source);
    if (length == SIZE_MAX) return NULL;
    char *copy = auth_alloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, source, length + 1);
    return copy;
}

static void *auth_register_root(GSValue *value) {
    if (!value || !auth_root_api_ready()) return NULL;
    return api->memory.register_root(api->memory.context, value);
}

static void auth_unregister_root(void *root) {
    if (root && auth_root_api_ready())
        api->memory.unregister_root(api->memory.context, root);
}


static char *hex_encode(const unsigned char *data, size_t length) {
    if (length > (SIZE_MAX - 1) / 2) return NULL;
    char *out = auth_alloc(length * 2 + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < length; i++) {
        out[i * 2] = HEX[data[i] >> 4];
        out[i * 2 + 1] = HEX[data[i] & 15];
    }
    out[length * 2] = 0;
    return out;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static unsigned char *hex_decode(const char *text, size_t *length) {
    size_t n = strlen(text);
    if ((n & 1u) || n / 2 > AUTH_MAX_TOKEN_BYTES) return NULL;
    unsigned char *out = auth_alloc(n / 2 ? n / 2 : 1);
    if (!out) return NULL;
    for (size_t i = 0; i < n; i += 2) {
        int hi = hex_value(text[i]), lo = hex_value(text[i + 1]);
        if (hi < 0 || lo < 0) {
            OPENSSL_cleanse(out, n / 2);
            auth_free(out);
            return NULL;
        }
        out[i / 2] = (unsigned char)((hi << 4) | lo);
    }
    *length = n / 2;
    return out;
}

static char *base64url_encode(const unsigned char *data, size_t length) {
    if (length > (SIZE_MAX - 2) / 4 * 3) return NULL;
    size_t out_length = (length / 3) * 4 + (length % 3 ? length % 3 + 1 : 0);
    char *out = auth_alloc(out_length + 1);
    if (!out) return NULL;
    size_t i = 0, j = 0;
    while (i + 3 <= length) {
        uint32_t v = ((uint32_t)data[i] << 16) |
                     ((uint32_t)data[i + 1] << 8) | data[i + 2];
        out[j++] = B64[(v >> 18) & 63];
        out[j++] = B64[(v >> 12) & 63];
        out[j++] = B64[(v >> 6) & 63];
        out[j++] = B64[v & 63];
        i += 3;
    }
    if (length - i == 1) {
        uint32_t v = (uint32_t)data[i] << 16;
        out[j++] = B64[(v >> 18) & 63];
        out[j++] = B64[(v >> 12) & 63];
    } else if (length - i == 2) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8);
        out[j++] = B64[(v >> 18) & 63];
        out[j++] = B64[(v >> 12) & 63];
        out[j++] = B64[(v >> 6) & 63];
    }
    out[j] = 0;
    return out;
}

static int base64url_value(char c) {
    const char *p = strchr(B64, c);
    return p ? (int)(p - B64) : -1;
}

static unsigned char *base64url_decode(const char *text, size_t *length) {
    size_t n = strlen(text);
    if (n % 4 == 1 || n > AUTH_MAX_TOKEN_BYTES * 2) return NULL;
    size_t capacity = (n / 4) * 3 + (n % 4 ? n % 4 - 1 : 0);
    unsigned char *out = auth_alloc(capacity ? capacity : 1);
    if (!out) return NULL;
    size_t i = 0, j = 0;
    while (i + 4 <= n) {
        int a = base64url_value(text[i]), b = base64url_value(text[i + 1]);
        int c = base64url_value(text[i + 2]), d = base64url_value(text[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0) {
            OPENSSL_cleanse(out, capacity);
            auth_free(out);
            return NULL;
        }
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
                     ((uint32_t)c << 6) | (uint32_t)d;
        out[j++] = (unsigned char)(v >> 16);
        out[j++] = (unsigned char)(v >> 8);
        out[j++] = (unsigned char)v;
        i += 4;
    }
    if (n - i == 2) {
        int a = base64url_value(text[i]), b = base64url_value(text[i + 1]);
        if (a < 0 || b < 0 || (b & 15)) {
            OPENSSL_cleanse(out, capacity);
            auth_free(out);
            return NULL;
        }
        out[j++] = (unsigned char)((a << 2) | (b >> 4));
    } else if (n - i == 3) {
        int a = base64url_value(text[i]), b = base64url_value(text[i + 1]);
        int c = base64url_value(text[i + 2]);
        if (a < 0 || b < 0 || c < 0 || (c & 3)) {
            OPENSSL_cleanse(out, capacity);
            auth_free(out);
            return NULL;
        }
        out[j++] = (unsigned char)((a << 2) | (b >> 4));
        out[j++] = (unsigned char)((b << 4) | (c >> 2));
    }
    *length = j;
    return out;
}

static GSValue auth_password_hash(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_STRING) return api->null();
    const char *password = api->cstring(args[0]);
    if (!password) return api->null();
    size_t password_length = strlen(password);
    if (password_length > AUTH_MAX_PASSWORD_BYTES || password_length > INT_MAX)
        return api->null();

    int iterations = AUTH_DEFAULT_ITERATIONS;
    if (count > 1 && args[1].type == V_NUMBER) {
        double requested = api->number_value(args[1]);
        if (requested < AUTH_MIN_ITERATIONS || requested > AUTH_MAX_ITERATIONS ||
            requested != (double)(int)requested) return api->null();
        iterations = (int)requested;
    }

    unsigned char salt[AUTH_SALT_BYTES], derived[AUTH_KEY_BYTES];
    if (RAND_bytes(salt, sizeof salt) != 1 ||
        PKCS5_PBKDF2_HMAC(password, (int)password_length, salt, sizeof salt,
                          iterations, EVP_sha256(), sizeof derived, derived) != 1) {
        OPENSSL_cleanse(salt, sizeof salt);
        OPENSSL_cleanse(derived, sizeof derived);
        return api->null();
    }

    char *salt_hex = hex_encode(salt, sizeof salt);
    char *hash_hex = hex_encode(derived, sizeof derived);
    char *encoded = NULL;
    if (salt_hex && hash_hex) {
        size_t needed = strlen(salt_hex) + strlen(hash_hex) + 64;
        encoded = auth_alloc(needed);
        if (encoded)
            snprintf(encoded, needed, "pbkdf2-sha256$%d$%s$%s",
                     iterations, salt_hex, hash_hex);
    }
    GSValue result = encoded ? api->string(encoded) : api->null();
    auth_free(salt_hex);
    auth_free(hash_hex);
    auth_free(encoded);
    OPENSSL_cleanse(salt, sizeof salt);
    OPENSSL_cleanse(derived, sizeof derived);
    return result;
}

static GSValue auth_password_verify(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->boolean(0);
    const char *password = api->cstring(args[0]);
    const char *encoded = api->cstring(args[1]);
    if (!password || !encoded) return api->boolean(0);

    size_t password_length = strlen(password);
    size_t encoded_length = strlen(encoded);
    if (password_length > AUTH_MAX_PASSWORD_BYTES || password_length > INT_MAX ||
        encoded_length == 0 || encoded_length > AUTH_MAX_HASH_TEXT_BYTES)
        return api->boolean(0);

    char *copy = auth_strdup(encoded);
    if (!copy) return api->boolean(0);
    char *save = NULL;
    char *scheme = strtok_r(copy, "$", &save);
    char *rounds = strtok_r(NULL, "$", &save);
    char *salt_text = strtok_r(NULL, "$", &save);
    char *hash_text = strtok_r(NULL, "$", &save);
    int valid_format = scheme && rounds && salt_text && hash_text &&
                       !strcmp(scheme, "pbkdf2-sha256") &&
                       strtok_r(NULL, "$", &save) == NULL;
    char *end = NULL;
    long iterations = valid_format ? strtol(rounds, &end, 10) : 0;
    if (!valid_format || !end || *end || iterations < AUTH_MIN_ITERATIONS ||
        iterations > AUTH_MAX_ITERATIONS) {
        auth_free(copy);
        return api->boolean(0);
    }

    size_t salt_length = 0, expected_length = 0;
    unsigned char *salt = hex_decode(salt_text, &salt_length);
    unsigned char *expected = hex_decode(hash_text, &expected_length);
    unsigned char actual[AUTH_KEY_BYTES];
    int ok = salt && expected && salt_length == AUTH_SALT_BYTES &&
             expected_length == AUTH_KEY_BYTES &&
             PKCS5_PBKDF2_HMAC(password, (int)password_length, salt,
                               (int)salt_length, (int)iterations, EVP_sha256(),
                               sizeof actual, actual) == 1 &&
             CRYPTO_memcmp(actual, expected, sizeof actual) == 0;
    if (salt) { OPENSSL_cleanse(salt, salt_length); auth_free(salt); }
    if (expected) { OPENSSL_cleanse(expected, expected_length); auth_free(expected); }
    OPENSSL_cleanse(actual, sizeof actual);
    auth_free(copy);
    return api->boolean(ok);
}

static GSValue auth_random_token(GSValue *args, size_t count) {
    size_t length = 32;
    if (count && args[0].type == V_NUMBER) {
        double requested = api->number_value(args[0]);
        if (requested < 16 || requested > 128 || requested != (double)(size_t)requested)
            return api->null();
        length = (size_t)requested;
    }
    unsigned char *bytes = auth_alloc(length);
    char *encoded = NULL;
    if (!bytes) return api->null();
    if (RAND_bytes(bytes, (int)length) == 1) encoded = hex_encode(bytes, length);
    GSValue result = encoded ? api->string(encoded) : api->null();
    OPENSSL_cleanse(bytes, length);
    auth_free(bytes);
    auth_free(encoded);
    return result;
}

static GSValue auth_hmac_sha256(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->null();
    const char *secret = api->cstring(args[0]);
    const char *message = api->cstring(args[1]);
    if (!secret || !message) return api->null();
    size_t secret_length = strlen(secret);
    size_t message_length = strlen(message);
    if (secret_length > INT_MAX || message_length > AUTH_MAX_MESSAGE_BYTES)
        return api->null();
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (!HMAC(EVP_sha256(), secret, (int)secret_length,
              (const unsigned char *)message, message_length, digest, &length)) {
        OPENSSL_cleanse(digest, sizeof digest);
        return api->null();
    }
    char *hex = hex_encode(digest, length);
    GSValue result = hex ? api->string(hex) : api->null();
    auth_free(hex);
    OPENSSL_cleanse(digest, sizeof digest);
    return result;
}

static GSValue auth_constant_time_equal(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->boolean(0);
    const char *left = api->cstring(args[0]);
    const char *right = api->cstring(args[1]);
    if (!left || !right) return api->boolean(0);
    size_t a = strlen(left), b = strlen(right);
    if (a > AUTH_MAX_MESSAGE_BYTES || b > AUTH_MAX_MESSAGE_BYTES || a != b)
        return api->boolean(0);
    return api->boolean(CRYPTO_memcmp(left, right, a) == 0);
}

static GSValue auth_jwt_sign(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->null();
    const char *payload = api->cstring(args[0]);
    const char *secret = api->cstring(args[1]);
    if (!payload || !secret || !*secret || strlen(secret) > INT_MAX)
        return api->null();
    size_t payload_length = strlen(payload);
    if (payload_length > AUTH_MAX_TOKEN_BYTES / 2)
        return api->null();

    static const char header[] = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";
    char *header64 = base64url_encode((const unsigned char *)header, strlen(header));
    char *payload64 = base64url_encode((const unsigned char *)payload, strlen(payload));
    if (!header64 || !payload64) { auth_free(header64); auth_free(payload64); return api->null(); }

    size_t input_size = strlen(header64) + strlen(payload64) + 2;
    char *input = auth_alloc(input_size);
    if (!input) { auth_free(header64); auth_free(payload64); return api->null(); }
    snprintf(input, input_size, "%s.%s", header64, payload64);

    unsigned char signature[EVP_MAX_MD_SIZE];
    unsigned int signature_length = 0;
    int ok = HMAC(EVP_sha256(), secret, (int)strlen(secret),
                  (const unsigned char *)input, strlen(input),
                  signature, &signature_length) != NULL;
    char *signature64 = ok ? base64url_encode(signature, signature_length) : NULL;
    size_t token_size = strlen(input) + (signature64 ? strlen(signature64) : 0) + 2;
    char *token = signature64 ? auth_alloc(token_size) : NULL;
    if (token) snprintf(token, token_size, "%s.%s", input, signature64);

    GSValue result = token ? api->string(token) : api->null();
    OPENSSL_cleanse(signature, sizeof signature);
    auth_free(header64); auth_free(payload64); auth_free(input); auth_free(signature64); auth_free(token);
    return result;
}

static GSValue auth_jwt_verify(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->boolean(0);
    const char *token = api->cstring(args[0]);
    const char *secret = api->cstring(args[1]);
    if (!token || !secret || !*secret || strlen(secret) > INT_MAX)
        return api->boolean(0);
    size_t token_length = strlen(token);
    if (token_length == 0 || token_length > AUTH_MAX_TOKEN_BYTES)
        return api->boolean(0);

    char *copy = auth_strdup(token);
    if (!copy) return api->boolean(0);
    char *first = strchr(copy, '.');
    if (!first) { auth_free(copy); return api->boolean(0); }
    *first++ = 0;
    char *second = strchr(first, '.');
    if (!second || strchr(second + 1, '.')) { auth_free(copy); return api->boolean(0); }
    *second++ = 0;

    size_t header_length = 0, payload_length = 0, supplied_length = 0;
    unsigned char *header = base64url_decode(copy, &header_length);
    unsigned char *payload = base64url_decode(first, &payload_length);
    unsigned char *supplied = base64url_decode(second, &supplied_length);
    static const char expected_header[] = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";
    unsigned char expected[EVP_MAX_MD_SIZE];
    unsigned int expected_length = 0;
    char *signed_data = NULL;
    size_t signed_length = strlen(copy) + strlen(first) + 2;
    signed_data = auth_alloc(signed_length);
    if (signed_data) snprintf(signed_data, signed_length, "%s.%s", copy, first);

    int signature_ok = header && payload && supplied && signed_data &&
        header_length == sizeof expected_header - 1 &&
        CRYPTO_memcmp(header, expected_header, sizeof expected_header - 1) == 0 &&
        HMAC(EVP_sha256(), secret, (int)strlen(secret),
             (const unsigned char *)signed_data, strlen(signed_data),
             expected, &expected_length) != NULL &&
        supplied_length == expected_length &&
        CRYPTO_memcmp(supplied, expected, expected_length) == 0;

    GSValue result = api->boolean(signature_ok);
    OPENSSL_cleanse(expected, sizeof expected);
    if (header) { OPENSSL_cleanse(header, header_length); auth_free(header); }
    if (payload) { OPENSSL_cleanse(payload, payload_length); auth_free(payload); }
    if (supplied) { OPENSSL_cleanse(supplied, supplied_length); auth_free(supplied); }
    auth_free(signed_data);
    auth_free(copy);
    return result;
}

static GSValue auth_info(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue info = api->object();
    int root_api_available = auth_root_api_ready();
    void *root = root_api_available ? auth_register_root(&info) : NULL;
    if (root_api_available && !root) {
        api->release(info);
        return api->null();
    }
    GSValue value = api->string("auth");
    api->object_set(&info, "name", value);
    api->release(value);
    value = api->string(AUTH_VERSION);
    api->object_set(&info, "version", value);
    api->release(value);
    value = api->string("OpenSSL-backed authentication primitives with bounded input handling");
    api->object_set(&info, "description", value);
    api->release(value);
    value = api->string("OpenSSL");
    api->object_set(&info, "backend", value);
    api->release(value);
    value = api->string("PBKDF2-HMAC-SHA256");
    api->object_set(&info, "password_hash", value);
    api->release(value);
    value = api->string("HS256");
    api->object_set(&info, "jwt_algorithm", value);
    api->release(value);

    value = api->boolean(auth_memory_api_ready());
    api->object_set(&info, "vm_memory_api", value);
    api->release(value);
    value = api->boolean(auth_root_api_ready());
    api->object_set(&info, "gc_root_registration", value);
    api->release(value);
    if (auth_tracked_count_api_ready()) {
        value = api->number((double)api->memory.tracked_count());
        api->object_set(&info, "vm_tracked_objects", value);
        api->release(value);
    }

    auth_unregister_root(root);
    return info;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    api = native_api;
    GSValue module = api->object();
#define AUTH_ADD(name, function) do { \
    GSValue fn = api->native(function); \
    api->object_set(&module, name, fn); \
    api->release(fn); \
} while (0)
    AUTH_ADD("password_hash", auth_password_hash);
    AUTH_ADD("password_verify", auth_password_verify);
    AUTH_ADD("random_token", auth_random_token);
    AUTH_ADD("hmac_sha256", auth_hmac_sha256);
    AUTH_ADD("constant_time_equal", auth_constant_time_equal);
    AUTH_ADD("jwt_sign", auth_jwt_sign);
    AUTH_ADD("jwt_verify", auth_jwt_verify);
    AUTH_ADD("info", auth_info);
#undef AUTH_ADD
    GSValue version = api->string(AUTH_VERSION);
    api->object_set(&module, "version", version);
    api->release(version);
    return module;
}
