#define _POSIX_C_SOURCE 200809L
#include "module.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROCESS_OUTPUT_LIMIT (16u * 1024u * 1024u)
#define PROCESS_DEFAULT_TIMEOUT_MS 0

static const GSNativeAPI *A;

/* Module-owned temporary allocations use the VM allocator when its complete
 * optional memory extension is present; libc remains the compatibility fallback. */
static int module_memory_ready(void) {
    return A && A->memory.abi_version == GSFE_MEMORY_API_VERSION &&
        A->memory.struct_size >= offsetof(GSMemoryAPI, deallocate) + sizeof(A->memory.deallocate) &&
        A->memory.allocate && A->memory.reallocate && A->memory.deallocate;
}
static void *module_alloc(size_t size) {
    return module_memory_ready() ? A->memory.allocate(size) : malloc(size);
}
static void *module_realloc(void *ptr, size_t size) {
    return module_memory_ready() ? A->memory.reallocate(ptr, size) : realloc(ptr, size);
}
static void module_free(void *ptr) {
    if (!ptr) return;
    if (module_memory_ready()) A->memory.deallocate(ptr);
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


typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} Buffer;

static int buffer_append(Buffer *b, const char *data, size_t length) {
    if (length > PROCESS_OUTPUT_LIMIT - b->length) return 0;
    size_t needed = b->length + length + 1;
    if (needed > b->capacity) {
        size_t capacity = b->capacity ? b->capacity : 4096;
        while (capacity < needed) capacity *= 2;
        char *next = module_realloc(b->data, capacity);
        if (!next) return 0;
        b->data = next;
        b->capacity = capacity;
    }
    memcpy(b->data + b->length, data, length);
    b->length += length;
    b->data[b->length] = '\0';
    return 1;
}

static long option_number(GSValue options, const char *key, long fallback) {
    GSValue value = A->object_get(options, key);
    long result = fallback;
    if (value.type == V_NUMBER) result = (long)A->number_value(value);
    A->release(value);
    return result;
}

static int option_bool(GSValue options, const char *key) {
    GSValue value = A->object_get(options, key);
    int result = A->truthy(value);
    A->release(value);
    return result;
}

static char *option_string(GSValue options, const char *key) {
    GSValue value = A->object_get(options, key);
    const char *source = value.type == V_STRING ? A->cstring(value) : NULL;
    char *result = source ? module_strdup(source) : NULL;
    A->release(value);
    return result;
}

static void close_fd(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static long long monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static GSValue make_result(const char *out, const char *err, int status,
                           int timed_out, int output_limited) {
    GSValue result = A->object();
    GSValue value = A->string(out ? out : "");
    A->object_set(&result, "stdout", value);
    A->release(value);
    value = A->string(err ? err : "");
    A->object_set(&result, "stderr", value);
    A->release(value);
    value = A->number(status);
    A->object_set(&result, "exit_code", value);
    A->release(value);
    value = A->boolean(status == 0 && !timed_out && !output_limited);
    A->object_set(&result, "success", value);
    A->release(value);
    value = A->boolean(timed_out);
    A->object_set(&result, "timed_out", value);
    A->release(value);
    value = A->boolean(output_limited);
    A->object_set(&result, "output_limited", value);
    A->release(value);
    return result;
}

/*
 * process.run(command, args?, options?)
 *
 * args is a greenServeFE array of strings. options may contain:
 *   cwd: working directory
 *   timeout_ms: timeout (0 disables it)
 *   shell: execute command through /bin/sh -c when true
 *
 * Returns an object with stdout, stderr, exit_code, success, timed_out,
 * and output_limited. The child is executed directly by default (no shell).
 */
static GSValue process_run(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_STRING) return A->null();

    const char *command = A->cstring(args[0]);
    if (!command || !*command) return A->null();

    GSValue empty = A->object();
    GSValue options = count >= 3 && args[2].type == V_OBJECT ? args[2] : empty;
    GSValue arguments = count >= 2 && args[1].type == V_ARRAY ? args[1] : A->array();

    size_t argument_count = A->array_count(arguments);
    char **argv = module_calloc(argument_count + 3, sizeof(char *));
    if (!argv) {
        A->release(empty);
        if (arguments.type == V_ARRAY && !(count >= 2 && args[1].type == V_ARRAY))
            A->release(arguments);
        return A->null();
    }

    argv[0] = (char *)command;
    size_t used = 1;
    for (size_t i = 0; i < argument_count; i++) {
        GSValue item = A->array_get(arguments, i);
        if (item.type != V_STRING || !A->cstring(item)) {
            A->release(item);
            for (size_t j = 1; j < used; j++) module_free(argv[j]);
            module_free(argv);
            A->release(empty);
            if (!(count >= 2 && args[1].type == V_ARRAY)) A->release(arguments);
            return A->null();
        }
        argv[used] = module_strdup(A->cstring(item));
        A->release(item);
        if (!argv[used]) {
            for (size_t j = 1; j < used; j++) module_free(argv[j]);
            module_free(argv);
            A->release(empty);
            if (!(count >= 2 && args[1].type == V_ARRAY)) A->release(arguments);
            return A->null();
        }
        used++;
    }
    argv[used] = NULL;

    int shell = option_bool(options, "shell");
    long timeout_ms = option_number(options, "timeout_ms", PROCESS_DEFAULT_TIMEOUT_MS);
    if (timeout_ms < 0) timeout_ms = 0;
    char *cwd = option_string(options, "cwd");

    int out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        close_fd(&out_pipe[0]); close_fd(&out_pipe[1]);
        close_fd(&err_pipe[0]); close_fd(&err_pipe[1]);
        module_free(cwd);
        for (size_t j = 1; j < used; j++) module_free(argv[j]);
        module_free(argv);
        A->release(empty);
        if (!(count >= 2 && args[1].type == V_ARRAY)) A->release(arguments);
        return make_result("", strerror(errno), 127, 0, 0);
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(out_pipe[0]);
        close(err_pipe[0]);
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);
        close(err_pipe[1]);
        if (cwd && chdir(cwd) != 0) {
            dprintf(STDERR_FILENO, "process: cannot change directory to %s: %s\n", cwd, strerror(errno));
            _exit(126);
        }
        if (shell) execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        else execvp(command, argv);
        dprintf(STDERR_FILENO, "process: cannot execute %s: %s\n", command, strerror(errno));
        _exit(127);
    }

    close_fd(&out_pipe[1]);
    close_fd(&err_pipe[1]);
    module_free(cwd);
    for (size_t j = 1; j < used; j++) module_free(argv[j]);
    module_free(argv);
    A->release(empty);
    if (!(count >= 2 && args[1].type == V_ARRAY)) A->release(arguments);

    if (pid < 0) {
        int saved = errno;
        close_fd(&out_pipe[0]); close_fd(&err_pipe[0]);
        return make_result("", strerror(saved), 127, 0, 0);
    }

    (void)fcntl(out_pipe[0], F_SETFL, fcntl(out_pipe[0], F_GETFL) | O_NONBLOCK);
    (void)fcntl(err_pipe[0], F_SETFL, fcntl(err_pipe[0], F_GETFL) | O_NONBLOCK);

    Buffer out = {0}, err = {0};
    int out_open = 1, err_open = 1, child_done = 0;
    int wait_status = 0, timed_out = 0, output_limited = 0;
    long long start = monotonic_ms();

    while (out_open || err_open || !child_done) {
        struct pollfd fds[2];
        nfds_t nfds = 0;
        if (out_open) fds[nfds++] = (struct pollfd){out_pipe[0], POLLIN | POLLHUP, 0};
        if (err_open) fds[nfds++] = (struct pollfd){err_pipe[0], POLLIN | POLLHUP, 0};

        int wait_ms = 50;
        if (timeout_ms > 0 && !child_done) {
            long long remaining = timeout_ms - (monotonic_ms() - start);
            if (remaining <= 0) {
                timed_out = 1;
                (void)kill(pid, SIGKILL);
            } else if (remaining < wait_ms) wait_ms = (int)remaining;
        }

        if (nfds) (void)poll(fds, nfds, wait_ms);
        char chunk[8192];
        if (out_open) {
            for (;;) {
                ssize_t n = read(out_pipe[0], chunk, sizeof chunk);
                if (n > 0) { if (!buffer_append(&out, chunk, (size_t)n)) output_limited = 1; }
                else { if (n == 0) { out_open = 0; close_fd(&out_pipe[0]); } break; }
            }
        }
        if (err_open) {
            for (;;) {
                ssize_t n = read(err_pipe[0], chunk, sizeof chunk);
                if (n > 0) { if (!buffer_append(&err, chunk, (size_t)n)) output_limited = 1; }
                else { if (n == 0) { err_open = 0; close_fd(&err_pipe[0]); } break; }
            }
        }
        if (!child_done) {
            pid_t waited = waitpid(pid, &wait_status, WNOHANG);
            if (waited == pid || (waited < 0 && errno == ECHILD)) child_done = 1;
        }
        if (output_limited && !child_done) (void)kill(pid, SIGKILL);
    }

    if (!child_done) (void)waitpid(pid, &wait_status, 0);
    int exit_code = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) :
                    WIFSIGNALED(wait_status) ? 128 + WTERMSIG(wait_status) : 1;

    GSValue result = make_result(out.data, err.data, exit_code, timed_out, output_limited);
    module_free(out.data);
    module_free(err.data);
    return result;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION) return (GSValue){0};
    A = native_api;
    GSValue module = A->object();
    GSValue run = A->native(process_run);
    A->object_set(&module, "run", run);
    A->object_set(&module, "exec", run);
    A->release(run);
    GSValue version = A->string("1.0.1");
    A->object_set(&module, "version", version);
    A->release(version);
    return module;
}
