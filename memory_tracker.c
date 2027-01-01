#include "memory_api.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>

typedef struct GSMemoryRecord {
    void *pointer;
    size_t size;
    uint32_t category;
    struct GSMemoryRecord *next;
} GSMemoryRecord;

static GSMemoryRecord *records;
static GSMemoryStats totals;
static atomic_flag tracker_lock = ATOMIC_FLAG_INIT;

static void lock_tracker(void) {
    while (atomic_flag_test_and_set_explicit(&tracker_lock, memory_order_acquire)) { }
}
static void unlock_tracker(void) {
    atomic_flag_clear_explicit(&tracker_lock, memory_order_release);
}
static uint32_t valid_category(uint32_t category) {
    return category < GS_MEMORY_CATEGORY_COUNT ? category : GS_MEMORY_CATEGORY_OTHER;
}
static GSMemoryRecord **find_record(void *pointer) {
    GSMemoryRecord **link = &records;
    while (*link && (*link)->pointer != pointer) link = &(*link)->next;
    return link;
}
static void record_new(void *pointer, size_t size, uint32_t category) {
    GSMemoryRecord *record = malloc(sizeof *record);
    if (!record) return; /* Allocation succeeds even if diagnostic metadata is exhausted. */
    record->pointer = pointer;
    record->size = size;
    record->category = valid_category(category);
    lock_tracker();
    record->next = records;
    records = record;
    totals.current_allocated_bytes += size;
    if (totals.current_allocated_bytes > totals.peak_allocated_bytes)
        totals.peak_allocated_bytes = totals.current_allocated_bytes;
    totals.allocation_count++;
    totals.tracked_allocation_count++;
    GSMemoryCategoryStats *stats = &totals.categories[record->category];
    stats->current_bytes += size;
    if (stats->current_bytes > stats->peak_bytes) stats->peak_bytes = stats->current_bytes;
    stats->allocations++;
    unlock_tracker();
}
void *gs_memory_allocate_category(uint32_t category, size_t size) {
    size_t actual = size ? size : 1;
    void *pointer = malloc(actual);
    if (pointer) record_new(pointer, actual, category);
    return pointer;
}
void *gs_memory_callocate_category(uint32_t category, size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    size_t actual = count * size;
    if (!actual) actual = 1;
    void *pointer = calloc(1, actual);
    if (pointer) record_new(pointer, actual, category);
    return pointer;
}
char *gs_memory_strdup_category(uint32_t category, const char *text) {
    if (!text) text = "";
    size_t size = strlen(text) + 1;
    char *copy = gs_memory_allocate_category(category, size);
    if (copy) memcpy(copy, text, size);
    return copy;
}
void *gs_memory_reallocate_category(uint32_t category, void *pointer, size_t size) {
    if (!pointer) return gs_memory_allocate_category(category, size);
    size_t actual = size ? size : 1;
    lock_tracker();
    GSMemoryRecord **link = find_record(pointer);
    GSMemoryRecord *record = *link;
    if (!record) {
        unlock_tracker();
        void *replacement = realloc(pointer, actual);
        if (replacement) record_new(replacement, actual, category);
        return replacement;
    }
    void *replacement = realloc(pointer, actual);
    if (!replacement) { unlock_tracker(); return NULL; }
    uint32_t old_category = record->category;
    uint32_t new_category = valid_category(category);
    GSMemoryCategoryStats *old_stats = &totals.categories[old_category];
    old_stats->current_bytes -= record->size;
    old_stats->reallocations++;
    if (old_category != new_category) {
        old_stats->deallocations++;
        totals.categories[new_category].allocations++;
    }
    GSMemoryCategoryStats *new_stats = &totals.categories[new_category];
    new_stats->current_bytes += actual;
    if (new_stats->current_bytes > new_stats->peak_bytes) new_stats->peak_bytes = new_stats->current_bytes;
    totals.current_allocated_bytes -= record->size;
    totals.current_allocated_bytes += actual;
    if (totals.current_allocated_bytes > totals.peak_allocated_bytes)
        totals.peak_allocated_bytes = totals.current_allocated_bytes;
    totals.reallocation_count++;
    record->pointer = replacement;
    record->size = actual;
    record->category = new_category;
    unlock_tracker();
    return replacement;
}
void gs_memory_deallocate(void *pointer) {
    if (!pointer) return;
    lock_tracker();
    GSMemoryRecord **link = find_record(pointer);
    GSMemoryRecord *record = *link;
    if (!record) {
        unlock_tracker();
        free(pointer); /* Supports pointers returned by libc helpers such as getline(). */
        return;
    }
    *link = record->next;
    totals.current_allocated_bytes -= record->size;
    totals.deallocation_count++;
    totals.tracked_allocation_count--;
    GSMemoryCategoryStats *stats = &totals.categories[record->category];
    stats->current_bytes -= record->size;
    stats->deallocations++;
    unlock_tracker();
    free(record);
    free(pointer);
}
int gs_memory_get_stats(GSMemoryStats *out) {
    if (!out) return 0;
    lock_tracker();
    *out = totals;
    unlock_tracker();
    return 1;
}

/* Legacy ABI v1 entry points remain available to existing native modules. */
void *gs_memory_allocate(size_t size) {
    return gs_memory_allocate_category(GS_MEMORY_CATEGORY_NATIVE_MODULE, size);
}
void *gs_memory_reallocate(void *pointer, size_t size) {
    return gs_memory_reallocate_category(GS_MEMORY_CATEGORY_NATIVE_MODULE, pointer, size);
}

const char *gs_memory_category_name(uint32_t category) {
    static const char *names[GS_MEMORY_CATEGORY_COUNT] = {
        "value", "vm_runtime", "bytecode", "compiler", "parser",
        "lexer", "profiler", "native_module", "other"
    };
    return category < GS_MEMORY_CATEGORY_COUNT ? names[category] : "other";
}
