#define _POSIX_C_SOURCE 200809L
#include "module.h"
#include <curl/curl.h>
#include <stdint.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define DOCKER_MODULE_VERSION "1.0.0"

static const GSNativeAPI *A;
typedef struct { char *data; size_t len, cap; } Buffer;

static int append(Buffer *b, const char *p, size_t n) {
    if (n > SIZE_MAX - b->len - 1) return 0;
    size_t need = b->len + n + 1;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < need) {
            if (cap > SIZE_MAX / 2) { cap = need; break; }
            cap *= 2;
        }
        char *next = realloc(b->data, cap);
        if (!next) return 0;
        b->data = next;
        b->cap = cap;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 1;
}

static size_t write_body(char *ptr, size_t size, size_t count, void *userdata) {
    size_t n = size * count;
    return append((Buffer *)userdata, ptr, n) ? n : 0;
}

static int valid_path(const char *path) {
    if (!path || path[0] != '/' || strstr(path, "..")) return 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
        if (*p < 0x20 || *p == 0x7f) return 0;
    return 1;
}

static int valid_method(const char *method) {
    return method && (!strcmp(method, "GET") || !strcmp(method, "POST") ||
                      !strcmp(method, "DELETE"));
}

static char *docker_host_url(const char *host, char **socket_path) {
    *socket_path = NULL;
    if (!host || !*host) host = "unix:///var/run/docker.sock";
    if (!strncmp(host, "unix://", 7)) {
        const char *socket = host + 7;
        if (!*socket || socket[0] != '/') return NULL;
        *socket_path = strdup(socket);
        return strdup("http://localhost");
    }
    if (!strncmp(host, "tcp://", 6)) {
        size_t n = strlen(host + 6) + 8;
        char *url = malloc(n);
        if (url) snprintf(url, n, "http://%s", host + 6);
        return url;
    }
    if (!strncmp(host, "http://", 7) || !strncmp(host, "https://", 8))
        return strdup(host);
    return NULL;
}

static GSValue request_impl(const char *method, const char *path, const char *body) {
    if (!valid_method(method) || !valid_path(path)) return A->null();

    const char *host = getenv("DOCKER_HOST");
    char *socket_path = NULL;
    char *base_url = docker_host_url(host, &socket_path);
    if (!base_url) return A->null();

    size_t url_size = strlen(base_url) + strlen(path) + 1;
    char *url = malloc(url_size);
    if (!url) { free(base_url); free(socket_path); return A->null(); }
    snprintf(url, url_size, "%s%s", base_url, path);

    CURL *curl = curl_easy_init();
    if (!curl) {
        free(url); free(base_url); free(socket_path);
        return A->null();
    }

    Buffer response = {0};
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    if (body) headers = curl_slist_append(headers, "Content-Type: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    if (socket_path) curl_easy_setopt(curl, CURLOPT_UNIX_SOCKET_PATH, socket_path);
    if (body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(body));
    }

    CURLcode code = curl_easy_perform(curl);
    long status = 0;
    if (code == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    GSValue out = A->object();
    A->object_set(&out, "status", A->number((double)status));
    A->object_set(&out, "ok", A->boolean(code == CURLE_OK && status >= 200 && status < 300));
    A->object_set(&out, "body", A->string(response.data ? response.data : ""));
    A->object_set(&out, "error", A->string(code == CURLE_OK ? "" : curl_easy_strerror(code)));

    free(response.data);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(url);
    free(base_url);
    free(socket_path);
    return out;
}

static GSValue info_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue out = A->object();
    A->object_set(&out, "name", A->string("docker"));
    A->object_set(&out, "version", A->string(DOCKER_MODULE_VERSION));
    A->object_set(&out, "description", A->string("Docker Engine API client using libcurl and the native greenServeFE module ABI"));
    A->object_set(&out, "default_host", A->string("unix:///var/run/docker.sock"));
    A->object_set(&out, "host_environment", A->string("DOCKER_HOST"));
    A->object_set(&out, "transport", A->string("Unix socket, TCP, HTTP or HTTPS"));
    return out;
}

static GSValue request_fn(GSValue *args, size_t count) {
    if (count < 2) return A->null();
    const char *method = A->cstring(args[0]);
    const char *path = A->cstring(args[1]);
    const char *body = count > 2 && args[2].type != V_NULL ? A->cstring(args[2]) : NULL;
    if (!method || !path || (count > 2 && args[2].type != V_NULL && !body))
        return A->null();
    return request_impl(method, path, body);
}

static GSValue get_fn(GSValue *args, size_t count) {
    if (count < 1) return A->null();
    const char *path = A->cstring(args[0]);
    return path ? request_impl("GET", path, NULL) : A->null();
}

static GSValue ping_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    return request_impl("GET", "/_ping", NULL);
}

static GSValue version_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    return request_impl("GET", "/version", NULL);
}

static GSValue info_engine_fn(GSValue *args, size_t count) {
    (void)args; (void)count;
    return request_impl("GET", "/info", NULL);
}

static GSValue containers_fn(GSValue *args, size_t count) {
    int all = count > 0 && A->truthy(args[0]);
    return request_impl("GET", all ? "/containers/json?all=1" : "/containers/json", NULL);
}

static GSValue images_fn(GSValue *args, size_t count) {
    int all = count > 0 && A->truthy(args[0]);
    return request_impl("GET", all ? "/images/json?all=1" : "/images/json", NULL);
}

static int valid_identifier(const char *id) {
    if (!id || !*id || strlen(id) > 128) return 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p)
        if (!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.')) return 0;
    return 1;
}

static GSValue container_action(GSValue *args, size_t count, const char *action,
                                const char *method, const char *suffix) {
    if (count < 1) return A->null();
    const char *id = A->cstring(args[0]);
    if (!valid_identifier(id)) return A->null();
    size_t n = strlen(id) + strlen(suffix) + 32;
    char *path = malloc(n);
    if (!path) return A->null();
    if (suffix[0]) snprintf(path, n, "/containers/%s/%s", id, suffix);
    else snprintf(path, n, "/containers/%s", id);
    GSValue out = request_impl(method, path, NULL);
    free(path);
    (void)action;
    return out;
}

static GSValue inspect_fn(GSValue *a, size_t n) {
    return container_action(a, n, "inspect", "GET", "json");
}
static GSValue start_fn(GSValue *a, size_t n) {
    return container_action(a, n, "start", "POST", "start");
}
static GSValue stop_fn(GSValue *a, size_t n) {
    return container_action(a, n, "stop", "POST", "stop");
}
static GSValue restart_fn(GSValue *a, size_t n) {
    return container_action(a, n, "restart", "POST", "restart");
}
static GSValue remove_fn(GSValue *a, size_t n) {
    return container_action(a, n, "remove", "DELETE", "");
}

GSValue greenServeFE_module_init(const GSNativeAPI *api) {
    if (!api || api->abi_version != GSFE_MODULE_ABI_VERSION) return (GSValue){0};
    A = api;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return A->null();

    GSValue module = A->object();
#define REGISTER(name, fn) A->object_set(&module, name, A->native(fn))
    REGISTER("info", info_fn);
    REGISTER("request", request_fn);
    REGISTER("get", get_fn);
    REGISTER("ping", ping_fn);
    REGISTER("version", version_fn);
    REGISTER("engine_info", info_engine_fn);
    REGISTER("containers", containers_fn);
    REGISTER("images", images_fn);
    REGISTER("container_inspect", inspect_fn);
    REGISTER("container_start", start_fn);
    REGISTER("container_stop", stop_fn);
    REGISTER("container_restart", restart_fn);
    REGISTER("container_remove", remove_fn);
#undef REGISTER
    return module;
}
