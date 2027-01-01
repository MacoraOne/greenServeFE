#define _POSIX_C_SOURCE 200809L
#include "module.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CACHE_DEFAULT_MAX_ENTRIES 1024u
#define CACHE_HARD_MAX_ENTRIES 65536u
#define CACHE_MIN_BUCKETS 16u

static const GSNativeAPI *A;
typedef struct CacheEntry CacheEntry;

struct CacheEntry {
    char *key;
    uint64_t hash;
    GSValue value;
    uint64_t expires_at;
    CacheEntry *bucket_next;
    CacheEntry *lru_prev;
    CacheEntry *lru_next;
};

static CacheEntry **buckets;
static size_t bucket_count;
static size_t entry_capacity = CACHE_DEFAULT_MAX_ENTRIES;
static size_t entry_count;
static CacheEntry *lru_head;
static CacheEntry *lru_tail;
static uint64_t hit_count, miss_count, eviction_count;

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t hash_key(const char *key) {
    uint64_t hash = UINT64_C(1469598103934665603);
    while (*key) {
        hash ^= (unsigned char)*key++;
        hash *= UINT64_C(1099511628211);
    }
    return hash ? hash : 1;
}

static size_t required_bucket_count(size_t capacity) {
    size_t needed = capacity * 2;
    size_t count = CACHE_MIN_BUCKETS;
    while (count < needed) count *= 2;
    return count;
}

static size_t bucket_index(uint64_t hash) {
    return (size_t)(hash & (uint64_t)(bucket_count - 1));
}

static void lru_unlink(CacheEntry *entry) {
    if (entry->lru_prev) entry->lru_prev->lru_next = entry->lru_next;
    else lru_head = entry->lru_next;
    if (entry->lru_next) entry->lru_next->lru_prev = entry->lru_prev;
    else lru_tail = entry->lru_prev;
    entry->lru_prev = entry->lru_next = NULL;
}

static void lru_touch(CacheEntry *entry) {
    if (lru_head == entry) return;
    if (entry->lru_prev || entry->lru_next || lru_tail == entry)
        lru_unlink(entry);
    entry->lru_prev = NULL;
    entry->lru_next = lru_head;
    if (lru_head) lru_head->lru_prev = entry;
    else lru_tail = entry;
    lru_head = entry;
}

static CacheEntry *find_entry(const char *key, uint64_t hash) {
    if (!buckets || !bucket_count) return NULL;
    for (CacheEntry *e = buckets[bucket_index(hash)]; e; e = e->bucket_next)
        if (e->hash == hash && strcmp(e->key, key) == 0) return e;
    return NULL;
}

static void hash_insert(CacheEntry *entry) {
    size_t index = bucket_index(entry->hash);
    entry->bucket_next = buckets[index];
    buckets[index] = entry;
}

static void hash_remove(CacheEntry *entry) {
    size_t index = bucket_index(entry->hash);
    CacheEntry **cursor = &buckets[index];
    while (*cursor && *cursor != entry) cursor = &(*cursor)->bucket_next;
    if (*cursor) *cursor = entry->bucket_next;
    entry->bucket_next = NULL;
}

static void entry_release(CacheEntry *entry) {
    if (!entry) return;
    hash_remove(entry);
    lru_unlink(entry);
    free(entry->key);
    A->release(entry->value);
    free(entry);
    if (entry_count) entry_count--;
}

static int is_expired(const CacheEntry *entry, uint64_t now) {
    return entry->expires_at && now >= entry->expires_at;
}

static void purge_expired(void) {
    uint64_t now = now_ms();
    CacheEntry *entry = lru_tail;
    while (entry) {
        CacheEntry *previous = entry->lru_prev;
        if (is_expired(entry, now)) entry_release(entry);
        entry = previous;
    }
}

static void evict_lru(void) {
    if (lru_tail) {
        entry_release(lru_tail);
        eviction_count++;
    }
}

static GSValue cache_set(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_STRING || !A->cstring(args[0]))
        return A->boolean(0);
    const char *key = A->cstring(args[0]);
    if (!*key) return A->boolean(0);

    double ttl = count > 2 && args[2].type == V_NUMBER
        ? A->number_value(args[2]) : 0.0;
    if (!(ttl >= 0.0) || ttl > 9000000000000000.0) return A->boolean(0);

    uint64_t hash = hash_key(key);
    CacheEntry *entry = find_entry(key, hash);
    if (entry && is_expired(entry, now_ms())) {
        entry_release(entry);
        entry = NULL;
    }

    GSValue copied = A->copy(args[1]);
    if (entry) {
        A->release(entry->value);
        entry->value = copied;
        entry->expires_at = ttl > 0.0 ? now_ms() + (uint64_t)ttl : 0;
        lru_touch(entry);
        return A->boolean(1);
    }

    CacheEntry *created = calloc(1, sizeof(*created));
    if (!created) {
        A->release(copied);
        return A->boolean(0);
    }
    created->key = strdup(key);
    if (!created->key) {
        free(created);
        A->release(copied);
        return A->boolean(0);
    }
    created->hash = hash;
    created->value = copied;
    created->expires_at = ttl > 0.0 ? now_ms() + (uint64_t)ttl : 0;

    if (entry_count >= entry_capacity) evict_lru();
    hash_insert(created);
    lru_touch(created);
    entry_count++;
    return A->boolean(1);
}

static GSValue cache_get(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_STRING || !A->cstring(args[0]))
        return A->null();
    const char *key = A->cstring(args[0]);
    CacheEntry *entry = find_entry(key, hash_key(key));
    if (!entry || is_expired(entry, now_ms())) {
        if (entry) entry_release(entry);
        miss_count++;
        return A->null();
    }
    lru_touch(entry);
    hit_count++;
    return A->copy(entry->value);
}

static GSValue cache_has(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_STRING || !A->cstring(args[0]))
        return A->boolean(0);
    const char *key = A->cstring(args[0]);
    CacheEntry *entry = find_entry(key, hash_key(key));
    if (!entry) return A->boolean(0);
    if (is_expired(entry, now_ms())) {
        entry_release(entry);
        return A->boolean(0);
    }
    lru_touch(entry);
    return A->boolean(1);
}

static GSValue cache_delete(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_STRING || !A->cstring(args[0]))
        return A->boolean(0);
    const char *key = A->cstring(args[0]);
    CacheEntry *entry = find_entry(key, hash_key(key));
    if (!entry) return A->boolean(0);
    entry_release(entry);
    return A->boolean(1);
}

static GSValue cache_clear(GSValue *args, size_t count) {
    (void)args; (void)count;
    CacheEntry *entry = lru_head;
    while (entry) {
        CacheEntry *next = entry->lru_next;
        free(entry->key);
        A->release(entry->value);
        free(entry);
        entry = next;
    }
    memset(buckets, 0, bucket_count * sizeof(*buckets));
    lru_head = lru_tail = NULL;
    entry_count = 0;
    hit_count = miss_count = eviction_count = 0;
    return A->boolean(1);
}

static GSValue cache_keys(GSValue *args, size_t count) {
    (void)args; (void)count;
    purge_expired();
    GSValue result = A->array();
    for (CacheEntry *e = lru_head; e; e = e->lru_next) {
        GSValue key = A->string(e->key);
        A->array_push(&result, key);
        A->release(key);
    }
    return result;
}

static GSValue cache_stats(GSValue *args, size_t count) {
    (void)args; (void)count;
    purge_expired();
    GSValue result = A->object();
    GSValue value = A->number((double)entry_count);
    A->object_set(&result, "size", value); A->release(value);
    value = A->number((double)entry_capacity);
    A->object_set(&result, "max_entries", value); A->release(value);
    value = A->number((double)hit_count);
    A->object_set(&result, "hits", value); A->release(value);
    value = A->number((double)miss_count);
    A->object_set(&result, "misses", value); A->release(value);
    value = A->number((double)eviction_count);
    A->object_set(&result, "evictions", value); A->release(value);
    return result;
}

static GSValue cache_configure(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_NUMBER) return A->boolean(0);
    double requested = A->number_value(args[0]);
    if (requested < 1.0 || requested > (double)CACHE_HARD_MAX_ENTRIES ||
        requested != (double)(size_t)requested) return A->boolean(0);

    size_t new_capacity = (size_t)requested;
    size_t new_count = required_bucket_count(new_capacity);
    CacheEntry **new_buckets = calloc(new_count, sizeof(*new_buckets));
    if (!new_buckets) return A->boolean(0);

    purge_expired();
    while (entry_count > new_capacity) evict_lru();

    CacheEntry **old_buckets = buckets;
    buckets = new_buckets;
    bucket_count = new_count;
    entry_capacity = new_capacity;
    for (CacheEntry *e = lru_head; e; e = e->lru_next) hash_insert(e);
    free(old_buckets);
    return A->boolean(1);
}

static GSValue cache_info(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue info = A->object();
    GSValue value = A->string("cache");
    A->object_set(&info, "name", value); A->release(value);
    value = A->string("1.0.1");
    A->object_set(&info, "version", value); A->release(value);
    value = A->string("dynamically configured hash table with LRU eviction and per-entry TTL");
    A->object_set(&info, "backend", value); A->release(value);
    value = A->string("ready");
    A->object_set(&info, "status", value); A->release(value);
    return info;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION)
        return native_api ? native_api->null() : (GSValue){0};
    A = native_api;
    if (!buckets) {
        bucket_count = required_bucket_count(entry_capacity);
        buckets = calloc(bucket_count, sizeof(*buckets));
        if (!buckets) return A->null();
    }

    GSValue module = A->object();
    GSValue value = A->string("1.0.1");
    A->object_set(&module, "version", value); A->release(value);
    A->object_set(&module, "set", A->native(cache_set));
    A->object_set(&module, "get", A->native(cache_get));
    A->object_set(&module, "has", A->native(cache_has));
    A->object_set(&module, "delete", A->native(cache_delete));
    A->object_set(&module, "clear", A->native(cache_clear));
    A->object_set(&module, "keys", A->native(cache_keys));
    A->object_set(&module, "stats", A->native(cache_stats));
    A->object_set(&module, "configure", A->native(cache_configure));
    A->object_set(&module, "info", A->native(cache_info));
    return module;
}
