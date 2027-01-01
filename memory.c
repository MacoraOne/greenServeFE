#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE
#include "module.h"
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <unistd.h>

static GSNativeAPI api;

static int memory_api_ready(void) {
    return api.memory.abi_version == GSFE_MEMORY_API_VERSION &&
        api.memory.struct_size >= offsetof(GSMemoryAPI, deallocate) + sizeof(api.memory.deallocate) &&
        api.memory.collect && api.memory.tracked_count && api.memory.visit_roots;
}
static int memory_stats_available(void) {
    return memory_api_ready() &&
        api.memory.struct_size >= offsetof(GSMemoryAPI, get_stats) + sizeof(api.memory.get_stats) &&
        api.memory.get_stats != NULL;
}
static int gc_stats_available(void) {
    return memory_api_ready() &&
        api.memory.struct_size >= offsetof(GSMemoryAPI, get_gc_stats) + sizeof(api.memory.get_gc_stats) &&
        api.memory.get_gc_stats != NULL;
}
static void set_value(GSValue *o, const char *k, GSValue v) {
    api.object_set(o, k, v);
    api.release(v);
}
static void set_number(GSValue *o, const char *k, double n) { set_value(o, k, api.number(n)); }
static void set_boolean(GSValue *o, const char *k, int b) { set_value(o, k, api.boolean(b)); }
static void set_string(GSValue *o, const char *k, const char *s) { set_value(o, k, api.string(s ? s : "")); }

static int count_root(GSValue value, void *context) {
    (void)value;
    (*(size_t *)context)++;
    return 0;
}
static size_t root_count(void) {
    if (!memory_api_ready()) return 0;
    size_t n = 0;
    (void)api.memory.visit_roots(api.memory.context, count_root, &n);
    return n;
}
static long proc_kb(const char *key) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char *line = NULL;
    size_t cap = 0;
    long result = -1;
    size_t len = strlen(key);
    while (getline(&line, &cap, f) >= 0) {
        if (!strncmp(line, key, len) && line[len] == ':') {
            char *end = NULL;
            errno = 0;
            long value = strtol(line + len + 1, &end, 10);
            if (!errno && end != line + len + 1) result = value;
            break;
        }
    }
    free(line);
    fclose(f);
    return result;
}
static void add_category_stats(GSValue *out, const char *name,
                               const GSMemoryCategoryStats *stats) {
    GSValue item = api.object();
    set_number(&item, "current_bytes", (double)stats->current_bytes);
    set_number(&item, "peak_bytes", (double)stats->peak_bytes);
    set_number(&item, "allocations", (double)stats->allocations);
    set_number(&item, "deallocations", (double)stats->deallocations);
    set_number(&item, "reallocations", (double)stats->reallocations);
    set_value(out, name, item);
}

static GSValue stats_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = api.object();
    set_string(&out, "module", "memory");
    set_string(&out, "version", "1.0.0");
    if (!memory_api_ready()) {
        set_boolean(&out, "available", 0);
        set_string(&out, "error", "greenServeFE memory API v1 is unavailable");
        return out;
    }
    set_boolean(&out, "available", memory_stats_available());
    set_number(&out, "memory_api_version", (double)api.memory.abi_version);
    set_number(&out, "tracked_vm_objects", (double)api.memory.tracked_count());

    if (memory_stats_available()) {
        GSMemoryStats stats;
        memset(&stats, 0, sizeof(stats));
        if (api.memory.get_stats(&stats)) {
            set_boolean(&out, "byte_accounting_available", 1);
            set_number(&out, "current_allocated_bytes", (double)stats.current_allocated_bytes);
            set_number(&out, "peak_allocated_bytes", (double)stats.peak_allocated_bytes);
            set_number(&out, "allocation_count", (double)stats.allocation_count);
            set_number(&out, "deallocation_count", (double)stats.deallocation_count);
            set_number(&out, "reallocation_count", (double)stats.reallocation_count);
            set_number(&out, "tracked_allocation_count", (double)stats.tracked_allocation_count);
            GSValue categories = api.object();
            static const char *names[GS_MEMORY_CATEGORY_COUNT] = {
                "value", "vm_runtime", "bytecode", "compiler", "parser",
                "lexer", "profiler", "native_module", "other"
            };
            for (size_t i = 0; i < GS_MEMORY_CATEGORY_COUNT; i++)
                add_category_stats(&categories, names[i], &stats.categories[i]);
            set_value(&out, "categories", categories);
        } else {
            set_boolean(&out, "byte_accounting_available", 0);
            set_string(&out, "accounting_error", "The VM memory statistics callback failed");
        }
    } else {
        set_boolean(&out, "byte_accounting_available", 0);
        set_string(&out, "accounting_error", "The VM exposes only the original memory API v1 fields");
    }

    if (gc_stats_available()) {
        GSGCStats gc;
        memset(&gc, 0, sizeof(gc));
        if (api.memory.get_gc_stats(&gc)) {
            GSValue collector = api.object();
            set_number(&collector, "collection_count", (double)gc.collection_count);
            set_number(&collector, "total_duration_ns", (double)gc.total_duration_ns);
            set_number(&collector, "last_duration_ns", (double)gc.last_duration_ns);
            set_number(&collector, "total_collected_objects", (double)gc.total_collected_objects);
            set_number(&collector, "last_collected_objects", (double)gc.last_collected_objects);
            set_number(&collector, "tracked_objects", (double)gc.tracked_objects);
            set_value(&out, "gc", collector);
        }
    }
    return out;
}

static GSValue status_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = api.object();
    struct rusage usage;
    struct sysinfo si;
    int have_usage = getrusage(RUSAGE_SELF, &usage) == 0;
    int have_sysinfo = sysinfo(&si) == 0;
    long rss = proc_kb("VmRSS");
    set_string(&out, "state", "running");
    set_number(&out, "pid", (double)getpid());
    set_number(&out, "vm_rss_kb", (double)rss);
    set_number(&out, "vm_hwm_kb", (double)proc_kb("VmHWM"));
    set_number(&out, "vm_size_kb", (double)proc_kb("VmSize"));
    set_number(&out, "vm_peak_kb", (double)proc_kb("VmPeak"));
    set_number(&out, "max_rss_kb", have_usage ? (double)usage.ru_maxrss : -1.0);
    set_boolean(&out, "proc_status_available", rss >= 0);
    if (have_sysinfo) {
        double unit = (double)si.mem_unit;
        set_number(&out, "system_total_bytes", (double)si.totalram * unit);
        set_number(&out, "system_free_bytes", (double)si.freeram * unit);
        set_number(&out, "system_available_estimate_bytes", (double)(si.freeram + si.bufferram) * unit);
        set_boolean(&out, "system_memory_available", 1);
    } else {
        set_boolean(&out, "system_memory_available", 0);
    }
    return out;
}

static GSValue inspect_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = api.object();
    int ready = memory_api_ready();
    set_string(&out, "module", "memory");
    set_string(&out, "version", "1.0.0");
    set_boolean(&out, "memory_api_available", ready);
    set_number(&out, "memory_api_version", ready ? (double)api.memory.abi_version : 0);
    set_number(&out, "tracked_vm_objects", ready ? (double)api.memory.tracked_count() : -1);
    set_number(&out, "vm_root_values", ready ? (double)root_count() : -1);
    set_string(&out, "collector", ready ? "greenServeFE cycle collector (trial deletion)" : "unavailable");
    set_string(&out, "accounting_limit",
        "Byte totals cover allocations routed through the VM memory tracker; raw libc and OS allocations are excluded.");
    GSValue memory_stats = stats_fn(NULL, 0);
    set_value(&out, "memory", memory_stats);
    GSValue process = status_fn(NULL, 0);
    set_value(&out, "process", process);
    return out;
}

static GSValue collect_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = api.object();
    if (!memory_api_ready()) {
        set_boolean(&out, "ok", 0);
        set_string(&out, "error", "greenServeFE memory API v1 is unavailable");
        return out;
    }
    size_t before = api.memory.tracked_count();
    size_t reclaimed = api.memory.collect();
    size_t after = api.memory.tracked_count();
    set_boolean(&out, "ok", 1);
    set_number(&out, "tracked_before", (double)before);
    set_number(&out, "reclaimed_objects", (double)reclaimed);
    set_number(&out, "tracked_after", (double)after);
    set_boolean(&out, "tracked_count_nonincreasing", after <= before);
    set_string(&out, "collector", "greenServeFE cycle collector");

    if (gc_stats_available()) {
        GSGCStats gc;
        memset(&gc, 0, sizeof(gc));
        if (api.memory.get_gc_stats(&gc)) {
            set_number(&out, "collection_count", (double)gc.collection_count);
            set_number(&out, "last_duration_ns", (double)gc.last_duration_ns);
            set_number(&out, "total_collected_objects", (double)gc.total_collected_objects);
        }
    }
    if (memory_stats_available()) {
        GSMemoryStats stats;
        memset(&stats, 0, sizeof(stats));
        if (api.memory.get_stats(&stats)) {
            set_number(&out, "current_allocated_bytes", (double)stats.current_allocated_bytes);
            set_number(&out, "peak_allocated_bytes", (double)stats.peak_allocated_bytes);
        }
    }
    return out;
}

static GSValue info_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = api.object();
    set_string(&out, "name", "memory");
    set_string(&out, "version", "1.0.0");
    set_string(&out, "platform", "Linux");
    set_string(&out, "purpose", "Inspect process memory, VM allocation accounting, allocation categories, and garbage-collector activity");
    set_string(&out, "capabilities", "process status, current and peak tracked bytes, allocation counters, per-category statistics, GC statistics, VM roots, tracked objects, cycle collection");
    set_boolean(&out, "memory_api_available", memory_api_ready());
    set_boolean(&out, "byte_accounting_available", memory_stats_available());
    set_boolean(&out, "gc_statistics_available", gc_stats_available());
    return out;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION)
        return (GSValue){0};
    api = *native_api;
    GSValue module = api.object();

    GSValue fn = api.native(info_fn);
    api.object_set(&module, "info", fn);
    api.release(fn);
    fn = api.native(status_fn);
    api.object_set(&module, "status", fn);
    api.release(fn);
    fn = api.native(inspect_fn);
    api.object_set(&module, "inspect", fn);
    api.release(fn);
    fn = api.native(stats_fn);
    api.object_set(&module, "stats", fn);
    api.release(fn);
    fn = api.native(collect_fn);
    api.object_set(&module, "collect", fn);
    api.object_set(&module, "gc", fn);
    api.object_set(&module, "clean", fn);
    api.release(fn);

    set_string(&module, "version", "1.0.0");
    return module;
}
