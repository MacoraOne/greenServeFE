#define _GNU_SOURCE
#include "module.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <limits.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static GSNativeAPI api_storage;
static const GSNativeAPI *api;
#define SERVER_DEFAULT_MAX_BODY_SIZE (16u * 1024u * 1024u)
#define SERVER_HARD_MAX_BODY_SIZE (64u * 1024u * 1024u)
static size_t server_max_body_size = SERVER_DEFAULT_MAX_BODY_SIZE;

static int server_memory_api_ready(void)
{
    return api &&
           api->memory.abi_version == GSFE_MEMORY_API_VERSION &&
           api->memory.struct_size >=
               offsetof(GSMemoryAPI, collect) + sizeof(api->memory.collect) &&
           api->memory.collect != NULL;
}

static size_t server_collect_cycles(void)
{
    if (!server_memory_api_ready()) return 0;
    return api->memory.collect();
}

static char *dup_string(const char *text);
static int path_match(const char *pattern, const char *path, GSValue *params);
static GSValue query_object(const char *query);
static int valid_header_component(const char *text, int allow_space);
static int contains_ci(const char *text, const char *needle);
static char *trim_copy(const char *start, size_t length);

typedef struct { char *data; size_t length, capacity; } Buffer;

static int buf_init(Buffer *b)
{
    b->capacity = 1024;
    b->length = 0;
    b->data = malloc(b->capacity);
    if (!b->data) return 0;
    b->data[0] = 0;
    return 1;
}

static int buf_reserve(Buffer *b, size_t extra)
{
    if (extra > SIZE_MAX - b->length - 1) return 0;
    size_t need = b->length + extra + 1;
    if (need <= b->capacity) return 1;
    size_t cap = b->capacity;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    char *p = realloc(b->data, cap);
    if (!p) return 0;
    b->data = p;
    b->capacity = cap;
    return 1;
}

static int buf_write(Buffer *b, const void *p, size_t n)
{
    if (!buf_reserve(b, n)) return 0;
    memcpy(b->data + b->length, p, n);
    b->length += n;
    b->data[b->length] = 0;
    return 1;
}

static int buf_puts(Buffer *b, const char *s)
{
    return buf_write(b, s ? s : "", strlen(s ? s : ""));
}

static void buf_free(Buffer *b)
{
    free(b->data);
    b->data = NULL;
    b->length = b->capacity = 0;
}

static int gzip_buffer(const char *input, size_t length, Buffer *output)
{
    if (length > 16 * 1024 * 1024 || length > UINT_MAX) return 0;
    if (!buf_init(output)) return 0;
    z_stream stream;
    memset(&stream, 0, sizeof stream);
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                     MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        buf_free(output);
        return 0;
    }
    size_t capacity = (size_t)deflateBound(&stream, (uLong)length);
    if (!buf_reserve(output, capacity)) {
        deflateEnd(&stream);
        buf_free(output);
        return 0;
    }
    stream.next_in = (Bytef *)input;
    stream.avail_in = (uInt)length;
    stream.next_out = (Bytef *)output->data;
    stream.avail_out = (uInt)(output->capacity - 1);
    int result = deflate(&stream, Z_FINISH);
    if (result != Z_STREAM_END) {
        deflateEnd(&stream);
        buf_free(output);
        return 0;
    }
    output->length = (size_t)stream.total_out;
    output->data[output->length] = 0;
    deflateEnd(&stream);
    return 1;
}

static GSValue object_get(GSValue object, const char *name)
{
    return object.type == V_OBJECT ? api->object_get(object, name) : api->null();
}

static const char *option_string(GSValue options, const char *name)
{
    /* Keep protocol, certificate, key, host and index values alive together. */
    static char values[16][4096];
    static unsigned next_slot;
    char *value = values[next_slot++ % 16];
    GSValue v = object_get(options, name);
    if (v.type != V_STRING) {
        if (v.type != V_NULL) api->release(v);
        return NULL;
    }
    snprintf(value, 4096, "%s", api->cstring(v));
    api->release(v);
    return value;
}

static long option_number(GSValue options, const char *name, long fallback)
{
    GSValue v = object_get(options, name);
    long result = fallback;
    if (v.type == V_NUMBER) result = (long)api->number_value(v);
    if (v.type != V_NULL) api->release(v);
    return result;
}

typedef struct {
    Buffer body;
    GSValue headers;
} CurlResult;

static size_t curl_body(void *ptr, size_t size, size_t count, void *userdata)
{
    Buffer *body = userdata;
    size_t n = size * count;
    return buf_write(body, ptr, n) ? n : 0;
}

static size_t curl_headers(void *ptr, size_t size, size_t count, void *userdata)
{
    CurlResult *result = userdata;
    size_t n = size * count;
    char *colon = memchr(ptr, ':', n);
    if (!colon || result->headers.type != V_OBJECT) return n;

    size_t key_len = (size_t)(colon - (char *)ptr);
    while (key_len && (((char *)ptr)[key_len - 1] == ' ' ||
                       ((char *)ptr)[key_len - 1] == '\t')) key_len--;

    char key[256];
    if (key_len >= sizeof key) key_len = sizeof key - 1;
    memcpy(key, ptr, key_len);
    key[key_len] = 0;

    char *value = colon + 1;
    size_t value_len = n - (size_t)(value - (char *)ptr);
    while (value_len && (*value == ' ' || *value == '\t')) {
        value++;
        value_len--;
    }
    while (value_len &&
           (value[value_len - 1] == '\r' ||
            value[value_len - 1] == '\n' ||
            value[value_len - 1] == ' ' ||
            value[value_len - 1] == '\t')) {
        value_len--;
    }

    char *copy = malloc(value_len + 1);
    if (!copy) return n;
    memcpy(copy, value, value_len);
    copy[value_len] = 0;

    GSValue text = api->string(copy);
    api->object_set(&result->headers, key, text);
    api->release(text);
    free(copy);
    return n;
}

static GSValue http_request(GSValue *args, size_t argc)
{
    if (argc < 2 ||
        args[0].type != V_STRING ||
        args[1].type != V_STRING) return api->null();

    const char *method = api->cstring(args[0]);
    const char *url = api->cstring(args[1]);
    const char *body = NULL;
    GSValue headers = api->null();

    if (argc >= 3 && args[2].type == V_STRING) body = api->cstring(args[2]);
    if (argc >= 4 && args[3].type == V_OBJECT) headers = args[3];

    CURL *curl = curl_easy_init();
    if (!curl) return api->null();

    CurlResult result;
    if (!buf_init(&result.body)) {
        curl_easy_cleanup(curl);
        return api->null();
    }
    result.headers = api->object();

    struct curl_slist *header_list = NULL;
    if (headers.type == V_OBJECT) {
        for (size_t i = 0; i < api->object_count(headers); i++) {
            const char *key = api->object_key(headers, i);
            GSValue value = api->object_get(headers, key);
            if (value.type == V_STRING) {
                char line[8192];
                snprintf(line, sizeof line, "%s: %s", key, api->cstring(value));
                header_list = curl_slist_append(header_list, line);
            }
            api->release(value);
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_headers);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &result);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "greenServeFE/1.0.8");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);

    if (header_list) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    if (body) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);

    CURLcode code = curl_easy_perform(curl);
    long status = 0;
    char *content_type = NULL;
    char *effective_url = NULL;

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective_url);

    GSValue output = api->object();
    GSValue value = api->number((double)status);
    api->object_set(&output, "status", value);
    api->release(value);

    value = api->string(result.body.data ? result.body.data : "");
    api->object_set(&output, "body", value);
    api->release(value);

    value = api->string(content_type ? content_type : "");
    api->object_set(&output, "contentType", value);
    api->release(value);

    value = api->string(effective_url ? effective_url : url);
    api->object_set(&output, "url", value);
    api->release(value);

    api->object_set(&output, "headers", result.headers);

    value = api->string(code == CURLE_OK ? "" : curl_easy_strerror(code));
    api->object_set(&output, "error", value);
    api->release(value);

    api->release(result.headers);
    curl_slist_free_all(header_list);
    curl_easy_cleanup(curl);
    buf_free(&result.body);
    return output;
}

static GSValue http_get(GSValue *args, size_t argc)
{
    if (argc < 1) return api->null();
    GSValue method = api->string("GET");
    GSValue result = http_request((GSValue[]){method, args[0]}, 2);
    api->release(method);
    return result;
}

static GSValue https_get(GSValue *args, size_t argc)
{
    return http_get(args, argc);
}

static GSValue http_post(GSValue *args, size_t argc)
{
    if (argc < 2) return api->null();
    GSValue method = api->string("POST");
    GSValue result = http_request((GSValue[]){method, args[0], args[1]}, 3);
    api->release(method);
    return result;
}

static int read_file(const char *path, Buffer *buffer)
{
    FILE *file = fopen(path, "rb");
    if (!file) return 0;

    char data[8192];
    size_t count;
    while ((count = fread(data, 1, sizeof data, file)) != 0) {
        if (!buf_write(buffer, data, count)) {
            fclose(file);
            return 0;
        }
    }

    int ok = !ferror(file);
    fclose(file);
    return ok;
}

static GSValue file_read(GSValue *args, size_t argc)
{
    if (argc < 1 || args[0].type != V_STRING) return api->null();

    Buffer buffer;
    if (!buf_init(&buffer)) return api->null();

    if (!read_file(api->cstring(args[0]), &buffer)) {
        buf_free(&buffer);
        return api->null();
    }

    GSValue result = api->string(buffer.data);
    buf_free(&buffer);
    return result;
}

static GSValue file_write(GSValue *args, size_t argc)
{
    if (argc < 2 ||
        args[0].type != V_STRING ||
        args[1].type != V_STRING) return api->boolean(0);

    FILE *file = fopen(api->cstring(args[0]), "wb");
    if (!file) return api->boolean(0);

    const char *text = api->cstring(args[1]);
    size_t length = strlen(text);
    int ok = fwrite(text, 1, length, file) == length;
    fclose(file);
    return api->boolean(ok);
}

static GSValue template_lookup(GSValue data, const char *key)
{
    if (data.type != V_OBJECT || !key || !*key) return api->null();
    GSValue direct = api->object_get(data, key);
    if (direct.type != V_NULL) return direct;

    char *copy = dup_string(key);
    if (!copy) return api->null();
    GSValue current = api->copy(data);
    char *save = NULL;
    char *part = strtok_r(copy, ".", &save);
    while (part) {
        if (current.type != V_OBJECT) {
            if (current.type != V_NULL) api->release(current);
            free(copy);
            return api->null();
        }
        GSValue next = api->object_get(current, part);
        api->release(current);
        current = next;
        if (current.type == V_NULL) break;
        part = strtok_r(NULL, ".", &save);
    }
    free(copy);
    return current;
}

static int render_template(Buffer *out, const char *template, GSValue data)
{
    const char *cursor = template;

    while (*cursor) {
        const char *start = strstr(cursor, "{{");
        if (!start) return buf_puts(out, cursor);

        if (!buf_write(out, cursor, (size_t)(start - cursor))) return 0;

        const char *end = strstr(start + 2, "}}");
        if (!end) return buf_puts(out, start);

        size_t length = (size_t)(end - start - 2);
        while (length &&
               (start[2 + length - 1] == ' ' ||
                start[2 + length - 1] == '\t')) length--;

        size_t offset = 0;
        while (offset < length &&
               (start[2 + offset] == ' ' ||
                start[2 + offset] == '\t')) offset++;

        char key[512];
        size_t key_length = length - offset;
        if (key_length >= sizeof key) key_length = sizeof key - 1;
        memcpy(key, start + 2 + offset, key_length);
        key[key_length] = 0;

        GSValue value = template_lookup(data, key);
        if (value.type != V_NULL) {
            if (!buf_puts(out, api->cstring(value))) {
                api->release(value);
                return 0;
            }
            api->release(value);
        }

        cursor = end + 2;
    }

    return 1;
}

static GSValue render(GSValue *args, size_t argc)
{
    if (argc < 2 ||
        args[0].type != V_STRING ||
        args[1].type != V_OBJECT) return api->null();

    Buffer output;
    if (!buf_init(&output)) return api->null();

    if (!render_template(&output, api->cstring(args[0]), args[1])) {
        buf_free(&output);
        return api->null();
    }

    GSValue result = api->string(output.data);
    buf_free(&output);
    return result;
}

static GSValue url_encode(GSValue *args, size_t argc)
{
    if (argc < 1 || args[0].type != V_STRING) return api->null();

    CURL *curl = curl_easy_init();
    if (!curl) return api->null();

    char *encoded = curl_easy_escape(curl, api->cstring(args[0]), 0);
    GSValue result = api->string(encoded ? encoded : "");
    curl_free(encoded);
    curl_easy_cleanup(curl);
    return result;
}

static GSValue json_escape(GSValue *args, size_t argc)
{
    if (argc < 1) return api->string("");

    const char *text = api->cstring(args[0]);
    Buffer output;
    if (!buf_init(&output)) return api->null();

    for (; *text; text++) {
        switch (*text) {
            case '"': if (!buf_puts(&output, "\\\"")) goto fail; break;
            case '\\': if (!buf_puts(&output, "\\\\")) goto fail; break;
            case '\n': if (!buf_puts(&output, "\\n")) goto fail; break;
            case '\r': if (!buf_puts(&output, "\\r")) goto fail; break;
            case '\t': if (!buf_puts(&output, "\\t")) goto fail; break;
            default: if (!buf_write(&output, text, 1)) goto fail;
        }
    }

    {
        GSValue result = api->string(output.data);
        buf_free(&output);
        return result;
    }

fail:
    buf_free(&output);
    return api->null();
}

static const char *mime_type(const char *path)
{
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    if (!strcasecmp(ext, ".html") || !strcasecmp(ext, ".htm")) return "text/html; charset=utf-8";
    if (!strcasecmp(ext, ".css")) return "text/css; charset=utf-8";
    if (!strcasecmp(ext, ".js")) return "application/javascript; charset=utf-8";
    if (!strcasecmp(ext, ".json")) return "application/json; charset=utf-8";
    if (!strcasecmp(ext, ".txt")) return "text/plain; charset=utf-8";
    if (!strcasecmp(ext, ".svg")) return "image/svg+xml";
    if (!strcasecmp(ext, ".png")) return "image/png";
    if (!strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(ext, ".gif")) return "image/gif";
    return "application/octet-stream";
}

static int send_all(int fd, const void *data, size_t length)
{
    const char *p = data;
    while (length) {
        ssize_t written = send(fd, p, length, 0);
        if (written <= 0) return 0;
        p += written;
        length -= (size_t)written;
    }
    return 1;
}


typedef struct {
    char *method;
    char *path;
    char *query;
    char *body;
    char *version;
    size_t content_length;
    size_t wire_length;
    size_t body_length;
    int chunked;
    int keep_alive;
    GSValue headers;
} HTTPRequest;

typedef struct {
    char *method;
    char *path;
    GSValue handler;
    int prefix;
    size_t order;
} Route;

static Route *routes;
static size_t route_count;
static size_t route_capacity;
static size_t route_sequence;

static void route_free(Route *route)
{
    if (!route) return;
    free(route->method);
    free(route->path);
    if (route->handler.type != V_NULL) api->release(route->handler);
    route->method = NULL;
    route->path = NULL;
    route->handler = api->null();
}

static void routes_clear(void)
{
    for (size_t i = 0; i < route_count; i++) route_free(&routes[i]);
    free(routes);
    routes = NULL;
    route_count = 0;
    route_capacity = 0;
}

static int routes_reserve(size_t extra)
{
    if (extra > SIZE_MAX - route_count) return 0;
    size_t need = route_count + extra;
    if (need <= route_capacity) return 1;

    size_t cap = route_capacity ? route_capacity : 32;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }

    Route *next = realloc(routes, cap * sizeof(*next));
    if (!next) return 0;
    routes = next;
    route_capacity = cap;
    return 1;
}

static int contains_ci(const char *text, const char *needle)
{
    if (!text || !needle || !*needle) return 0;
    size_t n = strlen(needle);
    for (const char *p = text; *p; p++) if (!strncasecmp(p, needle, n)) return 1;
    return 0;
}

static char *dup_string(const char *text)
{
    if (!text) text = "";
    size_t length = strlen(text);
    char *copy = malloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, text, length + 1);
    return copy;
}

static int route_add(const char *method, const char *path, GSValue handler, int prefix)
{
    if (!method || !path || !*path || handler.type == V_NULL) return 0;
    if (!routes_reserve(1)) return 0;

    Route *route = &routes[route_count];
    memset(route, 0, sizeof(*route));

    route->method = dup_string(method);
    route->path = dup_string(path);
    route->handler = api->copy(handler);
    route->prefix = prefix;
    route->order = route_sequence++;

    if (!route->method || !route->path) {
        route_free(route);
        return 0;
    }

    route_count++;
    return 1;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *url_decode_copy(const char *text)
{
    if (!text) return dup_string("");
    size_t length = strlen(text);
    char *out = malloc(length + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '+') {
            out[j++] = ' ';
        } else if (text[i] == '%' && i + 2 < length) {
            int hi = hex_value(text[i + 1]);
            int lo = hex_value(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[j++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                out[j++] = text[i];
            }
        } else {
            out[j++] = text[i];
        }
    }
    out[j] = 0;
    return out;
}

static int path_prefix_match(const char *prefix, const char *path)
{
    if (!prefix || !path) return 0;
    if (!strcmp(prefix, "/") || !strcmp(prefix, "*")) return 1;
    size_t n = strlen(prefix);
    if (strncmp(prefix, path, n)) return 0;
    return path[n] == 0 || path[n] == '/';
}

static int route_specificity(const Route *route, const char *path)
{
    if (!route || !path) return -1;
    if (route->prefix) {
        if (!path_prefix_match(route->path, path)) return -1;
        return 100 + (int)strlen(route->path);
    }
    if (!path_match(route->path, path, NULL)) return -1;
    int score = 0;
    if (!strcmp(route->path, path)) return 1000000;
    const char *p = route->path;
    while (*p) {
        if (*p == ':') score += 100;
        else if (*p == '*') score += 1;
        else score += 1000;
        p++;
    }
    return score;
}

static int path_match(const char *pattern, const char *path, GSValue *params)
{
    if (!pattern || !path) return 0;

    if (!strcmp(pattern, path)) return 1;

    char *p = dup_string(pattern);
    char *u = dup_string(path);
    if (!p || !u) {
        free(p);
        free(u);
        return 0;
    }

    char *save_p = NULL;
    char *save_u = NULL;
    char *pp = strtok_r(p, "/", &save_p);
    char *uu = strtok_r(u, "/", &save_u);

    while (pp && uu) {
        if (pp[0] == ':') {
            if (params && (*params).type == V_OBJECT) {
                char *decoded = url_decode_copy(uu);
                GSValue value = api->string(decoded ? decoded : uu);
                api->object_set(params, pp + 1, value);
                free(decoded);
                api->release(value);
            }
        } else if (!strcmp(pp, "*")) {
            if (params && (*params).type == V_OBJECT) {
                char *decoded = url_decode_copy(uu);
                GSValue value = api->string(decoded ? decoded : uu);
                api->object_set(params, "wildcard", value);
                free(decoded);
                api->release(value);
            }
            free(p);
            free(u);
            return 1;
        } else if (strcmp(pp, uu)) {
            free(p);
            free(u);
            return 0;
        }

        pp = strtok_r(NULL, "/", &save_p);
        uu = strtok_r(NULL, "/", &save_u);
    }

    int matched = !pp && !uu;
    if (pp && !strcmp(pp, "*")) {
        matched = 1;
        if (params && (*params).type == V_OBJECT) {
            char *decoded = url_decode_copy(uu ? uu : "");
            GSValue value = api->string(decoded ? decoded : (uu ? uu : ""));
            api->object_set(params, "wildcard", value);
            free(decoded);
            api->release(value);
        }
    }

    free(p);
    free(u);
    return matched;
}

static Route *find_route(const char *method, const char *path, GSValue *params)
{
    Route *best = NULL;
    int best_score = -1;
    size_t best_order = SIZE_MAX;

    for (size_t i = 0; i < route_count; i++) {
        if (routes[i].prefix) continue;
        if (strcasecmp(routes[i].method, method) && strcmp(routes[i].method, "*")) continue;
        int score = route_specificity(&routes[i], path);
        if (score < 0) continue;
        if (score > best_score || (score == best_score && routes[i].order < best_order)) {
            best = &routes[i];
            best_score = score;
            best_order = routes[i].order;
        }
    }

    if (best && params && params->type == V_OBJECT && !best->prefix)
        path_match(best->path, path, params);

    if (!best && !strcasecmp(method, "HEAD")) {
        for (size_t i = 0; i < route_count; i++) {
            if (routes[i].prefix || strcasecmp(routes[i].method, "GET")) continue;
            int score = route_specificity(&routes[i], path);
            if (score < 0) continue;
            if (score > best_score || (score == best_score && routes[i].order < best_order)) {
                best = &routes[i];
                best_score = score;
                best_order = routes[i].order;
            }
        }
        if (best && params && params->type == V_OBJECT && !best->prefix)
            path_match(best->path, path, params);
    }

    return best;
}

static int path_has_route(const char *path)
{
    for (size_t i = 0; i < route_count; i++) {
        if (routes[i].prefix) continue;
        if (route_specificity(&routes[i], path) >= 0) return 1;
    }
    return 0;
}

static GSValue register_route(GSValue *args, size_t argc, const char *method)
{
    if (argc < 2 || args[0].type != V_STRING) return api->boolean(0);
    return api->boolean(route_add(method, api->cstring(args[0]), args[1], 0));
}

static GSValue route_use(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING) return api->boolean(0);
    return api->boolean(route_add("*", api->cstring(args[0]), args[1], 1));
}

static GSValue route_get(GSValue *args, size_t argc)
{
    return register_route(args, argc, "GET");
}

static GSValue route_post(GSValue *args, size_t argc)
{
    return register_route(args, argc, "POST");
}

static GSValue route_put(GSValue *args, size_t argc)
{
    return register_route(args, argc, "PUT");
}

static GSValue route_patch(GSValue *args, size_t argc)
{
    return register_route(args, argc, "PATCH");
}

static GSValue route_delete(GSValue *args, size_t argc)
{
    return register_route(args, argc, "DELETE");
}

static GSValue route_options(GSValue *args, size_t argc)
{
    return register_route(args, argc, "OPTIONS");
}

static GSValue route_any(GSValue *args, size_t argc)
{
    return register_route(args, argc, "*");
}

static GSValue route_clear(GSValue *args, size_t argc)
{
    (void)args;
    (void)argc;
    routes_clear();
    return api->boolean(1);
}

static GSValue parse_form_object(const char *body)
{
    GSValue result = api->object();
    if (!body || !*body) return result;
    char *copy = dup_string(body); if (!copy) return result;
    char *save = NULL; char *item = strtok_r(copy, "&", &save);
    while (item) {
        char *equals = strchr(item, '='); if (equals) *equals++ = 0;
        char *key = url_decode_copy(item); char *decoded = url_decode_copy(equals ? equals : "");
        GSValue value = api->string(decoded ? decoded : ""); api->object_set(&result, key ? key : item, value); api->release(value);
        free(key); free(decoded); item = strtok_r(NULL, "&", &save);
    }
    free(copy); return result;
}

static GSValue parse_cookie_object(GSValue headers)
{
    GSValue result = api->object(); GSValue header = api->object_get(headers, "Cookie");
    if (header.type != V_STRING) { if (header.type != V_NULL) api->release(header); return result; }
    char *copy = dup_string(api->cstring(header)); api->release(header); if (!copy) return result;
    char *cursor = copy;
    while (*cursor) {
        while (*cursor == ' ' || *cursor == '\\t' || *cursor == ';') cursor++;
        char *end = strchr(cursor, ';'); if (end) *end = 0;
        char *equals = strchr(cursor, '=');
        if (equals) {
            *equals++ = 0; char *key = trim_copy(cursor, strlen(cursor)); char *text = trim_copy(equals, strlen(equals));
            if (key && *key && text) { GSValue value = api->string(text); api->object_set(&result, key, value); api->release(value); }
            free(key); free(text);
        }
        if (!end) break; cursor = end + 1;
    }
    free(copy); return result;
}


static const char base64_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static char *base64_encode_bytes(const unsigned char *data, size_t length)
{
    if (length > (SIZE_MAX - 1) / 4 * 3) return NULL;
    size_t output_length = ((length + 2) / 3) * 4;
    char *output = malloc(output_length + 1);
    if (!output) return NULL;
    size_t i = 0, j = 0;
    while (i + 3 <= length) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i+1] << 8) | data[i+2];
        output[j++] = base64_alphabet[(v >> 18) & 63];
        output[j++] = base64_alphabet[(v >> 12) & 63];
        output[j++] = base64_alphabet[(v >> 6) & 63];
        output[j++] = base64_alphabet[v & 63]; i += 3;
    }
    if (i < length) {
        unsigned v = (unsigned)data[i] << 16;
        output[j++] = base64_alphabet[(v >> 18) & 63];
        if (i + 1 < length) {
            v |= (unsigned)data[i+1] << 8;
            output[j++] = base64_alphabet[(v >> 12) & 63];
            output[j++] = base64_alphabet[(v >> 6) & 63]; output[j++] = '=';
        } else {
            output[j++] = base64_alphabet[(v >> 12) & 63];
            output[j++] = '='; output[j++] = '=';
        }
    }
    output[j] = 0; return output;
}
static int base64_digit(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62; if (c == '/') return 63; return -1;
}
static int decode_base64(const char *input, unsigned char **output,
                         size_t *output_length, size_t max_bytes)
{
    if (!input || !output || !output_length) return 0;
    size_t n = strlen(input);
    if ((n % 4) || n > ((max_bytes + 2) / 3) * 4) return 0;
    size_t padding = n && input[n-1] == '=' ? 1 : 0;
    if (n > 1 && input[n-2] == '=') padding++;
    size_t decoded_n = (n / 4) * 3;
    if (padding > decoded_n) return 0;
    decoded_n -= padding;
    if (decoded_n > max_bytes) return 0;
    unsigned char *decoded = malloc(decoded_n ? decoded_n : 1);
    if (!decoded) return 0;
    size_t out = 0;
    for (size_t i = 0; i < n; i += 4) {
        int a = base64_digit((unsigned char)input[i]);
        int b = base64_digit((unsigned char)input[i+1]);
        int cc = input[i+2] == '=' ? 0 : base64_digit((unsigned char)input[i+2]);
        int d = input[i+3] == '=' ? 0 : base64_digit((unsigned char)input[i+3]);
        int last = i + 4 == n;
        if (a < 0 || b < 0 || cc < 0 || d < 0 ||
            (!last && (input[i+2] == '=' || input[i+3] == '=')) ||
            (input[i+2] == '=' && input[i+3] != '=') ||
            (input[i+2] == '=' && (b & 15)) ||
            (input[i+3] == '=' && input[i+2] != '=' && (cc & 3))) {
            free(decoded); return 0;
        }
        unsigned v = ((unsigned)a << 18) | ((unsigned)b << 12) |
                     ((unsigned)cc << 6) | (unsigned)d;
        if (out < decoded_n) decoded[out++] = (unsigned char)(v >> 16);
        if (out < decoded_n) decoded[out++] = (unsigned char)(v >> 8);
        if (out < decoded_n) decoded[out++] = (unsigned char)v;
    }
    *output = decoded; *output_length = decoded_n; return 1;
}


static int request_content_type_is(const HTTPRequest *request, const char *media_type)
{
    GSValue value = api->object_get(request->headers, "Content-Type");
    int match = value.type == V_STRING &&
                contains_ci(api->cstring(value), media_type);
    if (value.type != V_NULL) api->release(value);
    return match;
}

static int request_body_is_binary(const HTTPRequest *request)
{
    GSValue value = api->object_get(request->headers, "Content-Type");
    if (value.type != V_STRING) {
        if (value.type != V_NULL) api->release(value);
        return 0;
    }
    const char *type = api->cstring(value);
    int binary = !(contains_ci(type, "text/") ||
                   contains_ci(type, "application/json") ||
                   contains_ci(type, "application/xml") ||
                   contains_ci(type, "application/javascript") ||
                   contains_ci(type, "application/x-www-form-urlencoded") ||
                   contains_ci(type, "application/graphql"));
    api->release(value);
    return binary;
}

static GSValue request_object(const HTTPRequest *request, GSValue params)
{
    GSValue result = api->object();
    if (!request) return result;

    GSValue value = api->string(request->method ? request->method : "");
    api->object_set(&result, "method", value);
    api->release(value);
    value = api->string(request->path ? request->path : "");
    api->object_set(&result, "path", value);
    api->release(value);
    value = api->string(request->query ? request->query : "");
    api->object_set(&result, "queryString", value);
    api->release(value);
    value = query_object(request->query); api->object_set(&result, "query", value); api->release(value);
    value = api->string(request->body ? request->body : ""); api->object_set(&result, "body", value); api->release(value);
    value = api->number((double)request->body_length); api->object_set(&result, "bodySize", value); api->release(value);
    if (request_body_is_binary(request)) {
        char *encoded = base64_encode_bytes((const unsigned char *)request->body, request->body_length);
        if (encoded) { value = api->string(encoded); api->object_set(&result, "bodyBase64", value); api->release(value); free(encoded); }
    }
    value = request_content_type_is(request, "application/x-www-form-urlencoded")
        ? parse_form_object(request->body) : api->object();
    api->object_set(&result, "form", value); api->release(value);
    value = parse_cookie_object(request->headers); api->object_set(&result, "cookies", value); api->release(value);
    value = api->object_get(request->headers, "Content-Type");
    GSValue is_json = api->boolean(value.type == V_STRING && contains_ci(api->cstring(value), "application/json"));
    api->object_set(&result, "isJson", is_json); api->release(is_json);
    if (value.type == V_STRING) api->object_set(&result, "contentType", value);
    if (value.type != V_NULL) api->release(value);
    value = api->object_get(request->headers, "X-Requested-With");
    GSValue is_ajax = api->boolean(value.type == V_STRING && !strcasecmp(api->cstring(value), "XMLHttpRequest"));
    api->object_set(&result, "isAjax", is_ajax); api->release(is_ajax);
    if (value.type != V_NULL) api->release(value);
    api->object_set(&result, "headers", request->headers);
    if (params.type == V_OBJECT) api->object_set(&result, "params", params);
    return result;
}

static void request_free(HTTPRequest *request)
{
    if (!request) return;
    free(request->method);
    free(request->path);
    free(request->query);
    free(request->body);
    free(request->version);
    if (request->headers.type != V_NULL) api->release(request->headers);
    memset(request, 0, sizeof(*request));
}

static char *trim_copy(const char *start, size_t length)
{
    while (length && (*start == ' ' || *start == '\t' ||
                      *start == '\r' || *start == '\n')) {
        start++;
        length--;
    }

    while (length && (start[length - 1] == ' ' ||
                      start[length - 1] == '\t' ||
                      start[length - 1] == '\r' ||
                      start[length - 1] == '\n')) {
        length--;
    }

    char *copy = malloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, start, length);
    copy[length] = 0;
    return copy;
}

static int parse_http_request(Buffer *raw, HTTPRequest *request)
{
    memset(request, 0, sizeof(*request));
    request->headers = api->object();

    char *headers_end = strstr(raw->data, "\r\n\r\n");
    if (!headers_end) {
        request_free(request);
        return 0;
    }

    size_t header_bytes = (size_t)(headers_end - raw->data);
    char *header_copy = malloc(header_bytes + 1);
    if (!header_copy) {
        request_free(request);
        return 0;
    }

    memcpy(header_copy, raw->data, header_bytes);
    header_copy[header_bytes] = 0;

    char *line_end = strstr(header_copy, "\r\n");
    if (!line_end) {
        free(header_copy);
        request_free(request);
        return 0;
    }

    char *line = header_copy;
    *line_end = 0;

    char method[32];
    char target[8192];
    char version[32];

    if (sscanf(line, "%31s %8191s %31s", method, target, version) != 3 ||
        (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0"))) {
        free(header_copy);
        request_free(request);
        return 0;
    }

    request->method = dup_string(method);
    request->version = dup_string(version);
    request->keep_alive = !strcmp(version, "HTTP/1.1");
    if (!request->method || !request->version) {
        free(header_copy);
        request_free(request);
        return 0;
    }

    char *question = strchr(target, '?');
    if (question) {
        *question = 0;
        request->path = dup_string(target);
        request->query = dup_string(question + 1);
    } else {
        request->path = dup_string(target);
        request->query = dup_string("");
    }

    if (!request->path || !request->query) {
        free(header_copy);
        request_free(request);
        return 0;
    }

    size_t content_length = 0;
    char *header_line = line_end + 2;

    while (*header_line) {
        char *next = strstr(header_line, "\r\n");
        if (next) *next = 0;

        char *colon = strchr(header_line, ':');
        if (colon) {
            char *key = trim_copy(header_line, (size_t)(colon - header_line));
            char *value = trim_copy(colon + 1, strlen(colon + 1));

            if (key && value) {
                GSValue text = api->string(value);
                api->object_set(&request->headers, key, text);
                api->release(text);

                if (!strcasecmp(key, "Content-Length")) {
                    char *end = NULL;
                    errno = 0;
                    unsigned long long parsed = strtoull(value, &end, 10);
                    if (errno || !end || *end || parsed > (unsigned long long)server_max_body_size) {
                        free(key); free(value); free(header_copy);
                        request_free(request);
                        return 0;
                    }
                    content_length = (size_t)parsed;
                } else if (!strcasecmp(key, "Transfer-Encoding")) {
                    if (strcasecmp(value, "chunked")) {
                        free(key); free(value); free(header_copy);
                        request_free(request);
                        return 0;
                    }
                    request->chunked = 1;
                } else if (!strcasecmp(key, "Connection")) {
                    if (contains_ci(value, "close")) request->keep_alive = 0;
                    else if (!strcmp(version, "HTTP/1.0") && contains_ci(value, "keep-alive"))
                        request->keep_alive = 1;
                }
            }

            free(key);
            free(value);
        }

        if (!next) break;
        header_line = next + 2;
    }

    const char *body_start = headers_end + 4;
    size_t available = raw->length - (size_t)(body_start - raw->data);
    if (request->chunked && content_length) {
        free(header_copy);
        request_free(request);
        return 0;
    }
    request->content_length = content_length;
    request->wire_length = (size_t)(body_start - raw->data);
    request->body = calloc(1, 1);
    if (!request->body) {
        free(header_copy);
        request_free(request);
        return 0;
    }

    if (!request->chunked) {
        size_t body_available = available < content_length ? available : content_length;
        char *body = realloc(request->body, body_available + 1);
        if (!body) {
            free(header_copy);
            request_free(request);
            return 0;
        }
        request->body = body;
        if (body_available) memcpy(request->body, body_start, body_available);
        request->body[body_available] = 0;
        request->body_length = body_available;
        /* Keep wire_length at the header boundary while reading the request body. */
    } else {
        size_t pos = 0, decoded = 0;
        while (pos < available) {
            const char *line_end = memmem(body_start + pos, available - pos, "\r\n", 2);
            if (!line_end) break;
            size_t line_len = (size_t)(line_end - (body_start + pos));
            if (line_len == 0 || line_len > 32) {
                free(header_copy); request_free(request); return 0;
            }
            char size_text[33];
            memcpy(size_text, body_start + pos, line_len);
            size_text[line_len] = 0;
            char *semi = strchr(size_text, ';');
            if (semi) *semi = 0;
            char *end = NULL;
            errno = 0;
            unsigned long long chunk = strtoull(size_text, &end, 16);
            if (errno || !end || *end || chunk > (unsigned long long)server_max_body_size ||
                decoded + chunk > (unsigned long long)server_max_body_size) {
                free(header_copy); request_free(request); return 0;
            }
            pos += line_len + 2;
            if (chunk == 0) {
                size_t trailer_end = 0;
                if (available >= pos + 2 && body_start[pos] == '\r' && body_start[pos + 1] == '\n')
                    trailer_end = pos + 2;
                else {
                    const char *trailers = memmem(body_start + pos, available - pos, "\r\n\r\n", 4);
                    if (!trailers) break;
                    trailer_end = (size_t)(trailers - body_start) + 4;
                }
                request->wire_length += trailer_end;
                break;
            }
            if (available - pos < (size_t)chunk + 2) break;
            if (body_start[pos + chunk] != '\r' || body_start[pos + chunk + 1] != '\n') {
                free(header_copy); request_free(request); return 0;
            }
            char *next = realloc(request->body, decoded + (size_t)chunk + 1);
            if (!next) { free(header_copy); request_free(request); return 0; }
            request->body = next;
            memcpy(request->body + decoded, body_start + pos, (size_t)chunk);
            decoded += (size_t)chunk;
            request->body[decoded] = 0;
            pos += (size_t)chunk + 2;
        }
        request->body_length = decoded;
    }

    free(header_copy);
    return 1;
}

static int receive_request(int fd, SSL *ssl, int tls, Buffer *request)
{
    /* Read the header byte-wise so a pipelined next request is never consumed
       into this request's buffer. Body reads are bounded by its framing. */
    for (;;) {
        char ch;
        int count = tls ? SSL_read(ssl, &ch, 1) : (int)recv(fd, &ch, 1, 0);
        if (count <= 0 || !buf_write(request, &ch, 1)) return 0;
        if (request->length > 65536) return 0;
        if (request->length >= 4 &&
            !memcmp(request->data + request->length - 4, "\r\n\r\n", 4))
            break;
    }

    HTTPRequest header;
    if (!parse_http_request(request, &header)) return 0;
    size_t header_size = header.wire_length;
    size_t expected = header.content_length;
    int chunked = header.chunked;
    request_free(&header);

    if (!chunked) {
        while (request->length - header_size < expected) {
            char data[8192];
            size_t need = expected - (request->length - header_size);
            size_t take = need < sizeof data ? need : sizeof data;
            int count = tls ? SSL_read(ssl, data, (int)take) : (int)recv(fd, data, take, 0);
            if (count <= 0 || !buf_write(request, data, (size_t)count)) return 0;
        }
        return 1;
    }

    size_t decoded = 0;
    for (;;) {
        size_t body_size = request->length - header_size;
        size_t pos = 0;
        int complete = 0;
        while (pos < body_size) {
            char *line_end = memmem(request->data + header_size + pos,
                                    body_size - pos, "\r\n", 2);
            if (!line_end) break;
            size_t line_len = (size_t)(line_end - (request->data + header_size + pos));
            if (!line_len || line_len > 32) return 0;
            char size_text[33];
            memcpy(size_text, request->data + header_size + pos, line_len);
            size_text[line_len] = 0;
            char *semi = strchr(size_text, ';');
            if (semi) *semi = 0;
            char *end = NULL;
            errno = 0;
            unsigned long long chunk = strtoull(size_text, &end, 16);
            if (errno || !end || *end || chunk > (unsigned long long)server_max_body_size ||
                decoded + chunk > (unsigned long long)server_max_body_size) return 0;
            pos += line_len + 2;
            if (chunk == 0) {
                if (body_size >= pos + 2 &&
                    request->data[header_size + pos] == '\r' &&
                    request->data[header_size + pos + 1] == '\n') {
                    complete = 1;
                } else {
                    const char *trailers = memmem(request->data + header_size + pos,
                                                  body_size - pos, "\r\n\r\n", 4);
                    if (trailers) complete = 1;
                }
                break;
            }
            if (body_size - pos < (size_t)chunk + 2) break;
            if (request->data[header_size + pos + chunk] != '\r' ||
                request->data[header_size + pos + chunk + 1] != '\n') return 0;
            decoded += (size_t)chunk;
            pos += (size_t)chunk + 2;
        }
        if (complete) return 1;
        char ch;
        int count = tls ? SSL_read(ssl, &ch, 1) : (int)recv(fd, &ch, 1, 0);
        if (count <= 0 || !buf_write(request, &ch, 1) ||
            request->length > server_max_body_size + 65536) return 0;
    }
}

static int ssl_send_all(SSL *ssl, const void *data, size_t length)
{
    const char *p = data;

    while (length) {
        int chunk = length > 1024 * 1024 ? 1024 * 1024 : (int)length;
        int written = SSL_write(ssl, p, chunk);
        if (written <= 0) return 0;

        p += written;
        length -= (size_t)written;
    }

    return 1;
}

static int send_response(
    int fd,
    SSL *ssl,
    int tls,
    int status,
    const char *content_type,
    const char *body,
    size_t length,
    int head,
    int keep_alive,
    GSValue headers
)
{
    const char *reason =
        status == 200 ? "OK" :
        status == 201 ? "Created" :
        status == 204 ? "No Content" :
        status == 301 ? "Moved Permanently" :
        status == 302 ? "Found" :
        status == 304 ? "Not Modified" :
        status == 400 ? "Bad Request" :
        status == 401 ? "Unauthorized" :
        status == 403 ? "Forbidden" :
        status == 404 ? "Not Found" :
        status == 405 ? "Method Not Allowed" :
        status == 409 ? "Conflict" :
        status == 413 ? "Payload Too Large" :
        status == 422 ? "Unprocessable Entity" :
        status == 429 ? "Too Many Requests" :
        status == 500 ? "Internal Server Error" :
        status == 502 ? "Bad Gateway" :
        status == 503 ? "Service Unavailable" :
        "Response";

    if (!content_type || !*content_type)
        content_type = "text/plain; charset=utf-8";

    Buffer header;
    if (!buf_init(&header)) return 0;

    char line[1024];
    int n = snprintf(
        line,
        sizeof line,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Server: greenServeFE/1.0.8\r\n"
        "Connection: %s\r\n",
        status,
        reason,
        content_type,
        length,
        keep_alive ? "keep-alive" : "close"
    );

    if (n < 0 || !buf_write(&header, line, (size_t)n)) {
        buf_free(&header);
        return 0;
    }

    if (headers.type == V_OBJECT) {
        for (size_t i = 0; i < api->object_count(headers); i++) {
            const char *key = api->object_key(headers, i);
            GSValue value = api->object_get(headers, key);

            if (key && value.type == V_STRING && valid_header_component(key, 0) && valid_header_component(api->cstring(value), 1)) {
                n = snprintf(
                    line,
                    sizeof line,
                    "%s: %s\r\n",
                    key,
                    api->cstring(value)
                );

                if (n > 0) buf_write(&header, line, (size_t)n);
            }

            if (value.type != V_NULL) api->release(value);
        }
    }

    if (!buf_puts(&header, "\r\n")) {
        buf_free(&header);
        return 0;
    }

    int ok;

    if (tls) {
        ok = ssl_send_all(ssl, header.data, header.length);
        if (ok && !head && length)
            ok = ssl_send_all(ssl, body, length);
    } else {
        ok = send_all(fd, header.data, header.length);
        if (ok && !head && length)
            ok = send_all(fd, body, length);
    }

    buf_free(&header);
    return ok;
}

static GSValue query_object(const char *query)
{
    GSValue result = api->object();
    if (!query || !*query) return result;

    char *copy = dup_string(query);
    if (!copy) return result;

    char *save = NULL;
    char *item = strtok_r(copy, "&", &save);

    while (item) {
        char *equals = strchr(item, '=');

        if (equals) {
            *equals = 0;
            char *key = url_decode_copy(item);
            char *decoded = url_decode_copy(equals + 1);
            GSValue value = api->string(decoded ? decoded : equals + 1);
            api->object_set(&result, key ? key : item, value);
            free(key);
            free(decoded);
            api->release(value);
        } else {
            char *key = url_decode_copy(item);
            GSValue value = api->string("");
            api->object_set(&result, key ? key : item, value);
            free(key);
            api->release(value);
        }

        item = strtok_r(NULL, "&", &save);
    }

    free(copy);
    return result;
}

static int path_is_safe(const char *path)
{
    if (!path || !*path) return 0;
    if (strstr(path, "..")) return 0;
    if (strchr(path, '\\')) return 0;
    return 1;
}

static int upload_relative_path_is_safe(const char *path)
{
    if (!path || !*path || path[0] == '/' || !path_is_safe(path)) return 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        if (*p < 32 || *p == 127) return 0;
    const char *part = path;
    for (const char *p = path; ; p++) {
        if (*p == '/' || *p == 0) {
            size_t n = (size_t)(p - part);
            if (!n || (n == 1 && part[0] == '.')) return 0;
            part = p + 1;
            if (!*p) break;
        }
    }
    return 1;
}
/* Save a Base64-encoded raw request body as a new file. Existing files are never overwritten. */
static GSValue save_upload(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->boolean(0);
    const char *encoded = api->cstring(args[0]), *path = api->cstring(args[1]);
    size_t limit = server_max_body_size;
    if (argc >= 3 && args[2].type == V_NUMBER) {
        double requested = api->number_value(args[2]);
        if (requested < 1 || requested > (double)SERVER_HARD_MAX_BODY_SIZE) return api->boolean(0);
        limit = (size_t)requested;
    }
    if (!upload_relative_path_is_safe(path)) return api->boolean(0);
    unsigned char *bytes = NULL; size_t length = 0;
    if (!decode_base64(encoded, &bytes, &length, limit)) return api->boolean(0);
    char *path_copy = dup_string(path);
    if (!path_copy) { free(bytes); return api->boolean(0); }
    int directory = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) { free(path_copy); free(bytes); return api->boolean(0); }
    char *save = NULL;
    char *component = strtok_r(path_copy, "/", &save);
    char *final_component = NULL;
    int fd = -1;
    while (component) {
        char *next = strtok_r(NULL, "/", &save);
        if (next) {
            int child = openat(directory, component,
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            close(directory);
            directory = child;
            if (directory < 0) break;
        } else {
            final_component = component;
            fd = openat(directory, component,
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        0600);
        }
        component = next;
    }
    if (fd < 0) {
        close(directory); free(path_copy); free(bytes);
        return api->boolean(0);
    }
    size_t offset = 0; int ok = 1;
    while (offset < length) {
        ssize_t count = write(fd, bytes + offset, length - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { ok = 0; break; }
        offset += (size_t)count;
    }
    if (close(fd) < 0) ok = 0;
    if (!ok && final_component) unlinkat(directory, final_component, 0);
    close(directory);
    free(path_copy);
    free(bytes); return api->boolean(ok);
}


typedef struct {
    int status;
    const char *content_type;
    char content_type_storage[256];
    GSValue headers;
    Buffer *body;
    const char *root;
    int ended;
} GSResponseState;

static GSResponseState *active_response;

static int path_is_safe(const char *path);
static const char *mime_type(const char *path);
static int read_file(const char *path, Buffer *buffer);
static int render_template(Buffer *out, const char *template, GSValue data);

static GSResponseState *response_state(void)
{
    return active_response;
}

static GSValue response_status(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state) return api->null();
    if (argc >= 1 && args[0].type == V_NUMBER)
        state->status = (int)api->number_value(args[0]);
    return api->boolean(1);
}

static int valid_header_component(const char *text, int allow_space)
{
    if (!text || !*text) return 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '\\r' || *p == '\\n') return 0;
        if (!allow_space && (*p <= 32 || *p >= 127 || *p == ':')) return 0;
    }
    return 1;
}
static GSValue response_set(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 2 || args[0].type != V_STRING || args[1].type != V_STRING) return api->boolean(0);
    const char *name = api->cstring(args[0]);
    if (!valid_header_component(name, 0) || !valid_header_component(api->cstring(args[1]), 1)) return api->boolean(0);
    api->object_set(&state->headers, name, args[1]); return api->boolean(1);
}
static GSValue response_header(GSValue *args, size_t argc) { return response_set(args, argc); }
static GSValue response_cookie(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 2 || args[0].type != V_STRING || args[1].type != V_STRING) return api->boolean(0);
    const char *name = api->cstring(args[0]); const char *value = api->cstring(args[1]);
    if (!valid_header_component(name, 0) || !valid_header_component(value, 1)) return api->boolean(0);
    long age = argc >= 3 && args[2].type == V_NUMBER ? (long)api->number_value(args[2]) : -1;
    int secure = argc >= 4 && args[3].type == V_BOOL && args[3].as.boolean;
    char cookie[4096]; int n = snprintf(cookie, sizeof cookie, "%s=%s; Path=/; SameSite=Lax%s", name, value, secure ? "; HttpOnly; Secure" : "");
    if (n < 0 || (size_t)n >= sizeof cookie) return api->boolean(0);
    if (age >= 0) { size_t used = (size_t)n; int extra = snprintf(cookie + used, sizeof cookie - used, "; Max-Age=%ld", age); if (extra < 0 || (size_t)extra >= sizeof cookie - used) return api->boolean(0); }
    GSValue text = api->string(cookie); api->object_set(&state->headers, "Set-Cookie", text); api->release(text); return api->boolean(1);
}
static GSValue response_clear_cookie(GSValue *args, size_t argc)
{
    if (argc < 1 || args[0].type != V_STRING) return api->boolean(0);
    GSValue empty = api->string(""); GSValue age = api->number(0);
    GSValue result = response_cookie((GSValue[]){args[0], empty, age}, 3);
    api->release(empty); api->release(age); return result;
}

static GSValue response_type(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1 || args[0].type != V_STRING)
        return api->boolean(0);
    snprintf(
        state->content_type_storage,
        sizeof state->content_type_storage,
        "%s",
        api->cstring(args[0])
    );
    state->content_type = state->content_type_storage;
    return api->boolean(1);
}

static int json_write_value(Buffer *out, GSValue value)
{
    switch (value.type) {
        case V_NULL:
            return buf_puts(out, "null");
        case V_BOOL:
            return buf_puts(out, value.as.boolean ? "true" : "false");
        case V_NUMBER: {
            char number[128];
            snprintf(number, sizeof number, "%.15g", value.as.number);
            return buf_puts(out, number);
        }
        case V_STRING: {
            if (!buf_puts(out, "\"")) return 0;
            const char *text = api->cstring(value);
            for (; *text; text++) {
                switch (*text) {
                    case '"': if (!buf_puts(out, "\\\"")) return 0; break;
                    case '\\': if (!buf_puts(out, "\\\\")) return 0; break;
                    case '\n': if (!buf_puts(out, "\\n")) return 0; break;
                    case '\r': if (!buf_puts(out, "\\r")) return 0; break;
                    case '\t': if (!buf_puts(out, "\\t")) return 0; break;
                    default: if (!buf_write(out, text, 1)) return 0; break;
                }
            }
            return buf_puts(out, "\"");
        }
        case V_ARRAY: {
            if (!buf_puts(out, "[")) return 0;
            for (size_t i = 0; i < api->array_count(value); i++) {
                if (i && !buf_puts(out, ",")) return 0;
                GSValue item = api->array_get(value, i);
                int ok = json_write_value(out, item);
                if (item.type != V_NULL) api->release(item);
                if (!ok) return 0;
            }
            return buf_puts(out, "]");
        }
        case V_OBJECT: {
            if (!buf_puts(out, "{")) return 0;
            for (size_t i = 0; i < api->object_count(value); i++) {
                if (i && !buf_puts(out, ",")) return 0;
                const char *key = api->object_key(value, i);
                if (!buf_puts(out, "\"")) return 0;
                for (const char *p = key ? key : ""; *p; p++) {
                    if (*p == '"' || *p == '\\') {
                        if (!buf_write(out, "\\", 1)) return 0;
                    }
                    if (!buf_write(out, p, 1)) return 0;
                }
                if (!buf_puts(out, "\":")) return 0;
                GSValue item = api->object_get(value, key);
                int ok = json_write_value(out, item);
                if (item.type != V_NULL) api->release(item);
                if (!ok) return 0;
            }
            return buf_puts(out, "}");
        }
        default:
            return buf_puts(out, "null");
    }
}

static GSValue response_send(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1) return api->boolean(0);
    if (args[0].type == V_STRING) {
        if (!buf_puts(state->body, api->cstring(args[0]))) return api->boolean(0);
    } else {
        if (!json_write_value(state->body, args[0])) return api->boolean(0);
        if (!state->content_type)
            state->content_type = "application/json; charset=utf-8";
    }
    state->ended = 1;
    return api->boolean(1);
}

static GSValue response_text(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1) return api->boolean(0);
    if (args[0].type == V_STRING) {
        if (!buf_puts(state->body, api->cstring(args[0]))) return api->boolean(0);
    } else if (!json_write_value(state->body, args[0])) {
        return api->boolean(0);
    }
    state->content_type = "text/plain; charset=utf-8";
    state->ended = 1;
    return api->boolean(1);
}

static GSValue response_no_content(GSValue *args, size_t argc)
{
    (void)args; (void)argc;
    GSResponseState *state = response_state();
    if (!state) return api->boolean(0);
    state->status = 204;
    state->body->length = 0;
    if (state->body->data) state->body->data[0] = 0;
    state->ended = 1;
    return api->boolean(1);
}

static GSValue response_json(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1) return api->boolean(0);
    if (!json_write_value(state->body, args[0])) return api->boolean(0);
    state->content_type = "application/json; charset=utf-8";
    state->ended = 1;
    return api->boolean(1);
}

static int valid_jsonp_callback(const char *name)
{
    if (!name || !*name || strlen(name) > 160) return 0;
    int expect_start = 1;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (expect_start) {
            if (!(isalpha(*p) || *p == '_' || *p == '$')) return 0;
            expect_start = 0;
        } else if (*p == '.') {
            expect_start = 1;
        } else if (!(isalnum(*p) || *p == '_' || *p == '$')) {
            return 0;
        }
    }
    return !expect_start;
}

static GSValue response_jsonp(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 2 || args[1].type != V_STRING ||
        !valid_jsonp_callback(api->cstring(args[1]))) return api->boolean(0);
    if (!buf_puts(state->body, api->cstring(args[1])) ||
        !buf_puts(state->body, "(") ||
        !json_write_value(state->body, args[0]) ||
        !buf_puts(state->body, ");")) return api->boolean(0);
    state->content_type = "application/javascript; charset=utf-8";
    state->ended = 1;
    return api->boolean(1);
}

static GSValue response_html(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1) return api->boolean(0);
    if (!buf_puts(state->body, api->cstring(args[0]))) return api->boolean(0);
    state->content_type = "text/html; charset=utf-8";
    state->ended = 1;
    return api->boolean(1);
}

static GSValue response_redirect(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1 || args[0].type != V_STRING)
        return api->boolean(0);
    const char *target = api->cstring(args[0]);
    if (!target || !*target || strlen(target) > 4096 ||
        strchr(target, '\r') || strchr(target, '\n')) return api->boolean(0);
    if (strstr(target, ":") && strncmp(target, "http://", 7) &&
        strncmp(target, "https://", 8)) return api->boolean(0);
    GSValue location = api->string(target);
    api->object_set(&state->headers, "Location", location);
    api->release(location);
    if (state->status == 200) state->status = 302;
    state->ended = 1;
    return api->boolean(1);
}

static GSValue response_send_file(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1 || args[0].type != V_STRING || !state->root)
        return api->boolean(0);
    const char *file = api->cstring(args[0]);
    if (!path_is_safe(file)) return api->boolean(0);

    char full[8192];
    int n = snprintf(full, sizeof full, "%s/%s", state->root, file);
    if (n < 0 || (size_t)n >= sizeof full) return api->boolean(0);

    Buffer file_body;
    if (!buf_init(&file_body) || !read_file(full, &file_body)) {
        if (file_body.data) buf_free(&file_body);
        return api->boolean(0);
    }

    int ok = buf_write(state->body, file_body.data, file_body.length);
    if (!state->content_type) state->content_type = mime_type(full);
    buf_free(&file_body);
    if (ok) state->ended = 1;
    return api->boolean(ok);
}

static GSValue response_download(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1 || args[0].type != V_STRING) return api->boolean(0);
    const char *path = api->cstring(args[0]);
    const char *filename = argc >= 2 && args[1].type == V_STRING
        ? api->cstring(args[1]) : strrchr(path, '/');
    if (filename && filename[0] == '/') filename++;
    if (!filename || !*filename) filename = "download";
    if (strlen(filename) > 240) return api->boolean(0);
    for (const unsigned char *p = (const unsigned char *)filename; *p; p++)
        if (!(isalnum(*p) || *p == '.' || *p == '_' || *p == '-')) return api->boolean(0);
    GSValue result = response_send_file(args, argc);
    if (!api->truthy(result)) {
        if (result.type != V_NULL) api->release(result);
        return api->boolean(0);
    }
    api->release(result);
    char disposition[320];
    int n = snprintf(disposition, sizeof disposition, "attachment; filename=\"%s\"", filename);
    if (n < 0 || (size_t)n >= sizeof disposition) return api->boolean(0);
    GSValue header = api->string(disposition);
    api->object_set(&state->headers, "Content-Disposition", header);
    api->release(header);
    return api->boolean(1);
}

static GSValue response_render(GSValue *args, size_t argc)
{
    GSResponseState *state = response_state();
    if (!state || argc < 1 || args[0].type != V_STRING || !state->root)
        return api->boolean(0);

    const char *file = api->cstring(args[0]);
    if (!path_is_safe(file)) return api->boolean(0);

    char full[8192];
    int n = snprintf(full, sizeof full, "%s/%s", state->root, file);
    if (n < 0 || (size_t)n >= sizeof full) return api->boolean(0);

    Buffer source;
    Buffer rendered;
    if (!buf_init(&source) ||
        !read_file(full, &source) ||
        !buf_init(&rendered)) {
        if (source.data) buf_free(&source);
        return api->boolean(0);
    }

    GSValue data = argc >= 2 && args[1].type == V_OBJECT
        ? args[1]
        : api->object();

    int ok = render_template(&rendered, source.data, data);
    if (ok) {
        buf_free(state->body);
        *state->body = rendered;
        state->content_type = "text/html; charset=utf-8";
        state->ended = 1;
    } else {
        buf_free(&rendered);
    }

    buf_free(&source);
    if (argc < 2 || args[1].type != V_OBJECT) api->release(data);
    return api->boolean(ok);
}

static GSValue make_response_object(void)
{
    GSValue result = api->object();
    GSValue fn;

    fn = api->native(response_status); api->object_set(&result, "status", fn); api->release(fn);
    fn = api->native(response_set); api->object_set(&result, "set", fn); api->release(fn);
    fn = api->native(response_header); api->object_set(&result, "header", fn); api->release(fn);
    fn = api->native(response_cookie); api->object_set(&result, "cookie", fn); api->release(fn);
    fn = api->native(response_clear_cookie); api->object_set(&result, "clearCookie", fn); api->release(fn);
    fn = api->native(response_type); api->object_set(&result, "type", fn); api->release(fn);
    fn = api->native(response_send); api->object_set(&result, "send", fn); api->release(fn);
    fn = api->native(response_text); api->object_set(&result, "text", fn); api->release(fn);
    fn = api->native(response_no_content); api->object_set(&result, "noContent", fn); api->release(fn);
    fn = api->native(response_json); api->object_set(&result, "json", fn); api->release(fn);
    fn = api->native(response_jsonp); api->object_set(&result, "jsonp", fn); api->release(fn);
    fn = api->native(response_html); api->object_set(&result, "html", fn); api->release(fn);
    fn = api->native(response_redirect); api->object_set(&result, "redirect", fn); api->release(fn);
    fn = api->native(response_send_file); api->object_set(&result, "sendFile", fn); api->release(fn);
    fn = api->native(response_download); api->object_set(&result, "download", fn); api->release(fn);
    fn = api->native(response_render); api->object_set(&result, "render", fn); api->release(fn);
    return result;
}

static void apply_response_properties(GSValue response, GSResponseState *state)
{
    if (!state || response.type != V_OBJECT) return;

    GSValue value = api->object_get(response, "status");
    if (value.type == V_NUMBER)
        state->status = (int)api->number_value(value);
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(response, "body");
    if (value.type == V_STRING) {
        buf_free(state->body);
        if (!buf_init(state->body)) {
            api->release(value);
            return;
        }
        if (!buf_puts(state->body, api->cstring(value))) {
            api->release(value);
            return;
        }
    }
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(response, "contentType");
    if (value.type == V_STRING) {
        snprintf(state->content_type_storage, sizeof state->content_type_storage, "%s", api->cstring(value));
        state->content_type = state->content_type_storage;
    }
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(response, "headers");
    if (value.type == V_OBJECT) {
        api->release(state->headers);
        state->headers = api->copy(value);
    }
    if (value.type != V_NULL) api->release(value);

    if (state->body->length > 0) state->ended = 1;
}

static int invoke_route_handler(
    GSValue handler,
    const HTTPRequest *request,
    GSValue params,
    const char *root,
    Buffer *body,
    int *status,
    const char **content_type,
    GSValue *response_headers
)
{
    if (handler.type != V_FUNCTION || !api->call) return 0;

    GSResponseState state;
    memset(&state, 0, sizeof state);
    state.status = *status;
    state.body = body;
    state.content_type = *content_type;
    state.headers = api->object();
    state.root = root;

    GSValue req = request_object(request, params);
    GSValue res = make_response_object();
    GSValue argv[2] = { req, res };
    GSValue result = api->null();

    GSResponseState *previous = active_response;
    active_response = &state;
    int ok = api->call(api->context, handler, argv, 2, &result);
    apply_response_properties(res, &state);
    active_response = previous;

    api->release(req);
    api->release(res);

    int had_result = result.type != V_NULL;
    if (had_result && !state.ended) {
        if (result.type == V_STRING) {
            buf_puts(body, api->cstring(result));
        } else {
            json_write_value(body, result);
            if (!state.content_type)
                state.content_type = "application/json; charset=utf-8";
        }
    }

    if (result.type != V_NULL) api->release(result);

    *status = state.status;
    *content_type = state.content_type;
    api->release(*response_headers);
    *response_headers = state.headers;

    return ok && (state.ended || body->length > 0 || had_result);
}

static int middleware_next_called;

static GSValue middleware_next(GSValue *args, size_t argc)
{
    (void)args;
    (void)argc;
    middleware_next_called = 1;
    return api->boolean(1);
}

/*
 * Execute matching server.use() handlers in registration order.
 *
 * Middleware signature:
 *     func middleware(req, res, next) { ... }
 *
 * Middleware must call next() to continue. Sending a response or omitting
 * next() stops the chain. Every middleware shares the same response body,
 * status and headers, so headers set by earlier middleware survive.
 */
static int run_middlewares(
    const HTTPRequest *request,
    const char *root,
    Buffer *body,
    int *status,
    const char **content_type,
    GSValue *response_headers
)
{
    int continue_request = 1;

    for (size_t i = 0; i < route_count; i++) {
        Route *route = &routes[i];
        if (!route->prefix || route->handler.type != V_FUNCTION)
            continue;
        if (!path_prefix_match(route->path, request->path))
            continue;
        if (strcasecmp(route->method, "*") &&
            strcasecmp(route->method, request->method))
            continue;
        if (!api->call)
            return 0;

        GSResponseState state;
        memset(&state, 0, sizeof state);
        state.status = *status;
        state.body = body;
        state.content_type = *content_type;
        state.headers = api->copy(*response_headers);
        state.root = root;

        GSValue params = api->object();
        GSValue req = request_object(request, params);
        GSValue res = make_response_object();
        GSValue next = api->native(middleware_next);
        GSValue argv[3] = {req, res, next};
        GSValue result = api->null();

        GSResponseState *previous = active_response;
        middleware_next_called = 0;
        active_response = &state;
        int called = api->call(api->context, route->handler, argv, 3, &result);
        apply_response_properties(res, &state);
        active_response = previous;

        api->release(params);
        api->release(req);
        api->release(res);
        api->release(next);
        if (result.type != V_NULL)
            api->release(result);

        *status = state.status;
        *content_type = state.content_type;
        api->release(*response_headers);
        *response_headers = state.headers;

        if (!called) {
            *status = 500;
            body->length = 0;
            if (body->data) body->data[0] = 0;
            buf_puts(body, "middleware execution failed");
            static char middleware_error_type[] = "text/plain; charset=utf-8";
            *content_type = middleware_error_type;
            return 0;
        }

        if (state.content_type) {
            static char middleware_type_storage[256];
            snprintf(middleware_type_storage, sizeof middleware_type_storage,
                     "%s", state.content_type);
            *content_type = middleware_type_storage;
        }

        if (state.ended) {
            continue_request = 0;
            break;
        }

        if (!middleware_next_called) {
            continue_request = 0;
            break;
        }
    }

    return continue_request;
}

static int read_route_handler(
    GSValue handler,
    const char *root,
    const HTTPRequest *request,
    GSValue params,
    Buffer *body,
    int *status,
    const char **content_type,
    GSValue *response_headers
)
{
    if (handler.type == V_FUNCTION) {
        return invoke_route_handler(
            handler, request, params, root, body, status,
            content_type, response_headers
        );
    }

    if (handler.type != V_OBJECT) {
        if (handler.type == V_STRING) {
            return buf_puts(body, api->cstring(handler));
        }
        return 0;
    }

    GSValue value = api->object_get(handler, "status");
    if (value.type == V_NUMBER) *status = (int)api->number_value(value);
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(handler, "headers");
    if (value.type == V_OBJECT) {
        *response_headers = api->copy(value);
    }
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(handler, "contentType");
    if (value.type == V_STRING) {
        static char type_storage[256];
        snprintf(
            type_storage,
            sizeof type_storage,
            "%s",
            api->cstring(value)
        );
        *content_type = type_storage;
    }
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(handler, "redirect");
    if (value.type == V_STRING) {
        GSValue redirect_headers = api->object_get(*response_headers, "Location");
        if (redirect_headers.type == V_NULL) {
            GSValue location = api->string(api->cstring(value));
            api->object_set(response_headers, "Location", location);
            api->release(location);
        }
        if (redirect_headers.type != V_NULL) api->release(redirect_headers);
        *status = *status == 200 ? 302 : *status;
    }
    if (value.type != V_NULL) api->release(value);

    value = api->object_get(handler, "body");
    if (value.type == V_STRING) {
        int ok = buf_puts(body, api->cstring(value));
        api->release(value);
        if (!ok) return 0;
    } else if (value.type != V_NULL) {
        api->release(value);
    }

    value = api->object_get(handler, "file");
    if (value.type == V_STRING) {
        const char *file = api->cstring(value);
        char full[8192];
        snprintf(full, sizeof full, "%s/%s", root, file);

        if (!path_is_safe(file)) {
            api->release(value);
            return 0;
        }

        Buffer file_body;
        if (!buf_init(&file_body) || !read_file(full, &file_body)) {
            if (file_body.data) buf_free(&file_body);
            api->release(value);
            return 0;
        }

        int ok = buf_write(body, file_body.data, file_body.length);
        if (!*content_type) *content_type = mime_type(full);
        buf_free(&file_body);
        api->release(value);
        if (!ok) return 0;
    } else if (value.type != V_NULL) {
        api->release(value);
    }

    value = api->object_get(handler, "template");
    if (value.type == V_STRING) {
        const char *file = api->cstring(value);
        char full[8192];

        if (!path_is_safe(file)) {
            api->release(value);
            return 0;
        }

        snprintf(full, sizeof full, "%s/%s", root, file);

        Buffer source;
        Buffer rendered;
        GSValue template_data = api->object();

        GSValue request_data = request_object(request, params);
        api->object_set(&template_data, "request", request_data);
        api->release(request_data);
        if (request) {
            GSValue value = api->string(request->method ? request->method : "");
            api->object_set(&template_data, "method", value);
            api->release(value);
            value = api->string(request->path ? request->path : "");
            api->object_set(&template_data, "path", value);
            api->release(value);
            value = api->string(request->query ? request->query : "");
            api->object_set(&template_data, "queryString", value);
            api->release(value);
            value = query_object(request->query);
            api->object_set(&template_data, "query", value);
            api->release(value);
            value = api->string(request->body ? request->body : "");
            api->object_set(&template_data, "body", value);
            api->release(value);
            api->object_set(&template_data, "headers", request->headers);
            api->object_set(&template_data, "params", params);
        }

        GSValue configured_data = api->object_get(handler, "data");
        if (configured_data.type == V_OBJECT) {
            for (size_t i = 0; i < api->object_count(configured_data); i++) {
                const char *key = api->object_key(configured_data, i);
                GSValue configured_value = api->object_get(configured_data, key);
                api->object_set(&template_data, key, configured_value);
                if (configured_value.type != V_NULL) api->release(configured_value);
            }
        }
        if (configured_data.type != V_NULL)
            api->release(configured_data);

        if (params.type == V_OBJECT) {
            for (size_t i = 0; i < api->object_count(params); i++) {
                const char *key = api->object_key(params, i);
                GSValue parameter = api->object_get(params, key);
                api->object_set(&template_data, key, parameter);
                if (parameter.type != V_NULL) api->release(parameter);
            }
        }

        if (!buf_init(&source) ||
            !read_file(full, &source) ||
            !buf_init(&rendered) ||
            !render_template(&rendered, source.data, template_data)) {
            if (source.data) buf_free(&source);
            if (rendered.data) buf_free(&rendered);
            api->release(template_data);
            api->release(value);
            return 0;
        }

        api->release(template_data);
        buf_free(body);
        *body = rendered;

        if (!*content_type)
            *content_type = "text/html; charset=utf-8";

        buf_free(&source);
    }

    if (!*content_type) {
        *content_type = "text/plain; charset=utf-8";
    }

    return 1;
}

static int serve_static(
    const char *root,
    const char *index,
    const char *path,
    Buffer *body,
    const char **content_type
)
{
    if (!path_is_safe(path)) return 404;

    const char *relative = path;

    if (relative[0] == '/') relative++;

    if (!*relative) relative = index;

    char full_path[8192];
    int n = snprintf(
        full_path,
        sizeof full_path,
        "%s/%s",
        root,
        relative
    );

    if (n < 0 || (size_t)n >= sizeof full_path) return 404;

    struct stat file_info;

    if (stat(full_path, &file_info) < 0 ||
        !S_ISREG(file_info.st_mode)) {
        return 404;
    }

    if (!read_file(full_path, body)) return 500;

    *content_type = mime_type(full_path);
    return 200;
}

static int handle_connection(
    int client,
    SSL *ssl,
    int tls,
    const char *root,
    const char *index,
    GSValue options,
    int *keep_alive_out
)
{
    Buffer raw;
    if (!buf_init(&raw)) return 0;

    if (keep_alive_out) *keep_alive_out = 0;
    if (!receive_request(client, ssl, tls, &raw)) {
        buf_free(&raw);
        return 0;
    }

    HTTPRequest request;
    if (!parse_http_request(&raw, &request)) {
        send_response(
            client,
            ssl,
            tls,
            400,
            "text/plain; charset=utf-8",
            "bad request",
            11,
            0,
            0,
            api->null()
        );
        buf_free(&raw);
        return 0;
    }

    int head = !strcasecmp(request.method, "HEAD");
    int method_allowed = request.method && *request.method;

    if (!method_allowed) {
        GSValue headers = api->object();
        GSValue allow = api->string(
            "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS"
        );
        api->object_set(&headers, "Allow", allow);
        api->release(allow);

        send_response(
            client, ssl, tls, 405,
            "text/plain; charset=utf-8",
            "method not allowed",
            18,
            head,
            request.keep_alive,
            headers
        );

        api->release(headers);
        request_free(&request);
        buf_free(&raw);
        return 1;
    }

    GSValue params = api->object();
    Route *route = find_route(request.method, request.path, &params);

    Buffer response_body;
    if (!buf_init(&response_body)) {
        api->release(params);
        request_free(&request);
        buf_free(&raw);
        return 0;
    }

    int status = 404;
    const char *content_type = NULL;
    GSValue response_headers = api->object();

    status = 200;
    int middleware_continue = run_middlewares(
        &request,
        root,
        &response_body,
        &status,
        &content_type,
        &response_headers
    );

    if (!middleware_continue) {
        /* Middleware either completed the response or intentionally halted. */
        if (status == 200 && response_body.length == 0) {
            status = 403;
            buf_puts(&response_body, "request blocked by middleware");
            content_type = "text/plain; charset=utf-8";
        }
    } else if (route) {
        if (!read_route_handler(
                route->handler,
                root,
                &request,
                params,
                &response_body,
                &status,
                &content_type,
                &response_headers)) {
            status = 500;
            buf_free(&response_body);
            buf_init(&response_body);
            buf_puts(&response_body, "route handler failed");
        }
    } else {
        GSValue static_routes = object_get(options, "static");
        int static_enabled = static_routes.type == V_NULL ||
                             api->truthy(static_routes);
        if (static_routes.type != V_NULL) api->release(static_routes);

        if (static_enabled &&
            (!strcasecmp(request.method, "GET") ||
             !strcasecmp(request.method, "HEAD"))) {
            status = serve_static(
                root,
                index,
                request.path,
                &response_body,
                &content_type
            );
        }

        if (status == 404) {
            if (path_has_route(request.path)) {
                status = 405;
                buf_free(&response_body);
                buf_init(&response_body);
                buf_puts(&response_body, "method not allowed");
                content_type = "text/plain; charset=utf-8";
            }

            const char *fallback = option_string(options, "notFound");
            if (status == 405) {
                const char *allow = "GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS";
                GSValue allow_header = api->string(allow);
                api->object_set(&response_headers, "Allow", allow_header);
                api->release(allow_header);
            } else if (fallback) {
                buf_puts(&response_body, fallback);
                content_type = "text/plain; charset=utf-8";
            } else {
                buf_puts(&response_body, "not found");
                content_type = "text/plain; charset=utf-8";
            }
        }
    }

    GSValue cors = object_get(options, "cors");
    if (cors.type != V_NULL && api->truthy(cors)) {
        GSValue origin = api->string("*");
        api->object_set(&response_headers, "Access-Control-Allow-Origin", origin);
        api->release(origin);

        origin = api->string("GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS");
        api->object_set(&response_headers, "Access-Control-Allow-Methods", origin);
        api->release(origin);

        origin = api->string("Content-Type, Authorization");
        api->object_set(&response_headers, "Access-Control-Allow-Headers", origin);
        api->release(origin);
    }
    if (cors.type != V_NULL) api->release(cors);

    /*
     * Global response headers are useful for cache policy, API versioning,
     * tracing and deployment-specific metadata. Reject header injection.
     */
    GSValue global_headers = object_get(options, "headers");
    if (global_headers.type == V_OBJECT) {
        for (size_t i = 0; i < api->object_count(global_headers); i++) {
            const char *name = api->object_key(global_headers, i);
            GSValue value = api->object_get(global_headers, name);
            if (value.type == V_STRING &&
                valid_header_component(name, 0) &&
                valid_header_component(api->cstring(value), 1)) {
                api->object_set(&response_headers, name, value);
            }
            if (value.type != V_NULL) api->release(value);
        }
    }
    if (global_headers.type != V_NULL) api->release(global_headers);

    /*
     * Opt-in security headers. HSTS is emitted only on TLS connections.
     * Applications can override these through the global headers option.
     */
    GSValue security = object_get(options, "security");
    if (security.type != V_NULL && api->truthy(security)) {
        const char *security_names[] = {
            "X-Content-Type-Options",
            "X-Frame-Options",
            "Referrer-Policy",
            "Content-Security-Policy"
        };
        const char *security_values[] = {
            "nosniff",
            "DENY",
            "strict-origin-when-cross-origin",
            "default-src 'self'; object-src 'none'; base-uri 'self'; frame-ancestors 'none'"
        };
        for (size_t i = 0; i < sizeof security_names / sizeof security_names[0]; i++) {
            GSValue existing = api->object_get(response_headers, security_names[i]);
            if (existing.type == V_NULL) {
                GSValue value = api->string(security_values[i]);
                api->object_set(&response_headers, security_names[i], value);
                api->release(value);
            }
            if (existing.type != V_NULL) api->release(existing);
        }
        if (tls) {
            GSValue existing = api->object_get(response_headers, "Strict-Transport-Security");
            if (existing.type == V_NULL) {
                GSValue value = api->string("max-age=31536000; includeSubDomains");
                api->object_set(&response_headers, "Strict-Transport-Security", value);
                api->release(value);
            }
            if (existing.type != V_NULL) api->release(existing);
        }
    }
    if (security.type != V_NULL) api->release(security);

    if (!strcasecmp(request.method, "OPTIONS") && !route) {
        status = 204;
        buf_free(&response_body);
        buf_init(&response_body);
        response_body.length = 0;
        response_body.data[0] = 0;
    }

    Buffer compressed_body;
    GSValue accept_encoding = api->object_get(request.headers, "Accept-Encoding");
    GSValue content_encoding = api->object_get(response_headers, "Content-Encoding");
    if (accept_encoding.type == V_STRING &&
        contains_ci(api->cstring(accept_encoding), "gzip") &&
        content_encoding.type == V_NULL &&
        response_body.length >= 256 &&
        status != 204 && status != 304 &&
        gzip_buffer(response_body.data ? response_body.data : "",
                    response_body.length, &compressed_body)) {
        buf_free(&response_body);
        response_body = compressed_body;
        GSValue gzip_value = api->string("gzip");
        api->object_set(&response_headers, "Content-Encoding", gzip_value);
        api->release(gzip_value);
        GSValue vary_value = api->string("Accept-Encoding");
        api->object_set(&response_headers, "Vary", vary_value);
        api->release(vary_value);
    }
    if (accept_encoding.type != V_NULL) api->release(accept_encoding);
    if (content_encoding.type != V_NULL) api->release(content_encoding);

    send_response(
        client,
        ssl,
        tls,
        status,
        content_type,
        response_body.data ? response_body.data : "",
        response_body.length,
        head || status == 204,
        request.keep_alive,
        response_headers
    );
    if (keep_alive_out) *keep_alive_out = request.keep_alive;

    api->release(response_headers);
    api->release(params);
    request_free(&request);
    buf_free(&response_body);
    buf_free(&raw);
    return 1;
}


static volatile sig_atomic_t server_stop_requested = 0;

static void server_signal_handler(int signal_number)
{
    (void)signal_number;
    server_stop_requested = 1;
}

static int reserve_server_request(long *counter, long limit)
{
    long current = __sync_fetch_and_add(counter, 0);
    for (;;) {
        if (limit > 0 && current >= limit) return 0;
        if (__sync_bool_compare_and_swap(counter, current, current + 1))
            return 1;
        current = __sync_fetch_and_add(counter, 0);
    }
}

static pid_t spawn_server_worker(
    int listener,
    SSL_CTX *context,
    int tls,
    const char *root,
    const char *index,
    GSValue options,
    long *shared_served,
    long max_requests,
    long request_timeout,
    long max_connections
)
{
    pid_t child = fork();
    if (child != 0) return child;

    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = server_signal_handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    server_stop_requested = 0;

    long handled = 0;
    long requests_since_gc = 0;
    long gc_interval = option_number(options, "gc_interval_requests", 64);
    if (gc_interval < 1) gc_interval = 1;
    if (gc_interval > 10000) gc_interval = 10000;
    while (!server_stop_requested) {
        if (max_requests > 0 &&
            __sync_fetch_and_add(shared_served, 0) >= max_requests)
            break;

        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (!reserve_server_request(shared_served, max_requests)) {
            close(client);
            break;
        }

        int socket_keepalive = 1;
        int socket_nodelay = 1;
        setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, &socket_keepalive, sizeof socket_keepalive);
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &socket_nodelay, sizeof socket_nodelay);

        struct timeval timeout;
        timeout.tv_sec = (time_t)request_timeout;
        timeout.tv_usec = 0;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);

        SSL *ssl = NULL;
        if (tls) {
            ssl = SSL_new(context);
            if (!ssl) {
                close(client);
                continue;
            }
            SSL_set_fd(ssl, client);
            if (SSL_accept(ssl) <= 0) {
                SSL_free(ssl);
                close(client);
                continue;
            }
        }

        int keep_alive = 0;
        long keep_alive_requests = option_number(options, "max_keep_alive_requests", 100);
        if (keep_alive_requests < 1) keep_alive_requests = 1;
        long request_count = 0;
        do {
            keep_alive = 0;
            handle_connection(client, ssl, tls, root, index, options, &keep_alive);
            request_count++;
            requests_since_gc++;

            /*
             * handle_connection() has released its request-local GSValues.
             * Count across connections so short-lived HTTP connections also
             * trigger collection during long-running worker lifetimes.
             */
            if (requests_since_gc >= gc_interval) {
                server_collect_cycles();
                requests_since_gc = 0;
            }
        } while (keep_alive && !server_stop_requested &&
                 request_count < keep_alive_requests);

        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
        }
        close(client);
        handled++;

        if (max_connections > 0 && handled >= max_connections)
            break;
    }

    _exit(0);
}

static GSValue serve(GSValue *args, size_t argc)
{
    if (argc < 1 || args[0].type != V_STRING)
        return api->boolean(0);

    const char *root = api->cstring(args[0]);
    long port = argc >= 2 && args[1].type == V_NUMBER
        ? (long)api->number_value(args[1]) : 8080;
    if (port < 1 || port > 65535) return api->boolean(0);

    GSValue options = argc >= 3 && args[2].type == V_OBJECT
        ? args[2] : api->null();

    const char *protocol = option_string(options, "protocol");
    const char *certificate = option_string(options, "cert");
    const char *key = option_string(options, "key");
    const char *index = option_string(options, "index");
    const char *host = option_string(options, "host");
    if (!index) index = "index.html";
    if (!host) host = "0.0.0.0";

    int tls = protocol &&
        (!strcasecmp(protocol, "https") || !strcasecmp(protocol, "tls"));

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return api->boolean(0);

    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    GSValue reuse_port_option = object_get(options, "reuse_port");
    int reuse_port = reuse_port_option.type != V_NULL && api->truthy(reuse_port_option);
    if (reuse_port) {
        int enabled = 1;
        if (setsockopt(listener, SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof enabled) < 0) {
            api->release(reuse_port_option);
            close(listener);
            return api->boolean(0);
        }
    }
    if (reuse_port_option.type != V_NULL) api->release(reuse_port_option);

    if (!strcasecmp(host, "0.0.0.0") || !strcasecmp(host, "*")) {
        address.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        close(listener);
        return api->boolean(0);
    }
    address.sin_port = htons((uint16_t)port);

    long backlog = option_number(options, "backlog", 1024);
    if (backlog < 1) backlog = 1;
    if (backlog > 65535) backlog = 65535;

    if (bind(listener, (struct sockaddr *)&address, sizeof address) < 0 ||
        listen(listener, (int)backlog) < 0) {
        close(listener);
        return api->boolean(0);
    }

    SSL_CTX *context = NULL;
    if (tls) {
        if (!certificate || !key) {
            close(listener);
            return api->boolean(0);
        }

        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_ssl_algorithms();
        context = SSL_CTX_new(TLS_server_method());
        if (!context ||
            SSL_CTX_use_certificate_file(context, certificate, SSL_FILETYPE_PEM) <= 0 ||
            SSL_CTX_use_PrivateKey_file(context, key, SSL_FILETYPE_PEM) <= 0 ||
            !SSL_CTX_check_private_key(context)) {
            if (context) SSL_CTX_free(context);
            close(listener);
            return api->boolean(0);
        }
        SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
    }

    long worker_count = option_number(options, "workers", 4);
    if (worker_count < 1) worker_count = 1;
    if (worker_count > 128) worker_count = 128;

    long configured_body_limit = option_number(options, "max_body_size", SERVER_DEFAULT_MAX_BODY_SIZE);
    if (configured_body_limit < 1024) configured_body_limit = 1024;
    if (configured_body_limit > SERVER_HARD_MAX_BODY_SIZE) configured_body_limit = SERVER_HARD_MAX_BODY_SIZE;
    server_max_body_size = (size_t)configured_body_limit;

    long max_requests = option_number(options, "max_requests", 0);
    long max_connections = option_number(options, "max_connections_per_worker", 10000);
    long request_timeout = option_number(options, "request_timeout", 15);
    if (request_timeout < 1) request_timeout = 1;
    if (request_timeout > 120) request_timeout = 120;

    long *shared_served = mmap(
        NULL, sizeof(*shared_served),
        PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANONYMOUS,
        -1, 0
    );
    if (shared_served == MAP_FAILED) {
        if (context) SSL_CTX_free(context);
        close(listener);
        return api->boolean(0);
    }
    *shared_served = 0;

    pid_t *workers = calloc((size_t)worker_count, sizeof(*workers));
    if (!workers) {
        munmap(shared_served, sizeof(*shared_served));
        if (context) SSL_CTX_free(context);
        close(listener);
        return api->boolean(0);
    }

    struct sigaction action, old_int, old_term, old_pipe;
    memset(&action, 0, sizeof action);
    action.sa_handler = server_signal_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    server_stop_requested = 0;
    sigaction(SIGINT, &action, &old_int);
    sigaction(SIGTERM, &action, &old_term);
    struct sigaction ignore_pipe;
    memset(&ignore_pipe, 0, sizeof ignore_pipe);
    ignore_pipe.sa_handler = SIG_IGN;
    sigemptyset(&ignore_pipe.sa_mask);
    sigaction(SIGPIPE, &ignore_pipe, &old_pipe);

    long active = 0;
    for (long i = 0; i < worker_count; i++) {
        pid_t child = spawn_server_worker(
            listener, context, tls, root, index, options,
            shared_served, max_requests, request_timeout, max_connections
        );
        if (child < 0) {
            server_stop_requested = 1;
            break;
        }
        workers[i] = child;
        active++;
    }

    while (active > 0 && !server_stop_requested) {
        if (max_requests > 0 &&
            __sync_fetch_and_add(shared_served, 0) >= max_requests)
            break;

        int status = 0;
        pid_t finished = waitpid(-1, &status, WNOHANG);
        if (finished > 0) {
            long slot = -1;
            for (long i = 0; i < worker_count; i++) {
                if (workers[i] == finished) {
                    slot = i;
                    workers[i] = 0;
                    break;
                }
            }
            if (slot >= 0) {
                active--;
                if (!server_stop_requested &&
                    !(max_requests > 0 &&
                      __sync_fetch_and_add(shared_served, 0) >= max_requests)) {
                    pid_t replacement = spawn_server_worker(
                        listener, context, tls, root, index, options,
                        shared_served, max_requests, request_timeout,
                        max_connections
                    );
                    if (replacement > 0) {
                        workers[slot] = replacement;
                        active++;
                    } else {
                        server_stop_requested = 1;
                    }
                }
            }
            continue;
        }

        if (finished < 0 && errno != EINTR && errno != ECHILD) {
            server_stop_requested = 1;
            break;
        }

        struct timespec pause_time = {0, 100000000};
        nanosleep(&pause_time, NULL);
    }

    for (long i = 0; i < worker_count; i++)
        if (workers[i] > 0) kill(workers[i], SIGTERM);

    for (int attempt = 0; attempt < 100 && active > 0; attempt++) {
        active = 0;
        for (long i = 0; i < worker_count; i++) {
            if (workers[i] <= 0) continue;
            int status = 0;
            pid_t result = waitpid(workers[i], &status, WNOHANG);
            if (result == workers[i] || (result < 0 && errno == ECHILD)) {
                workers[i] = 0;
            } else {
                active++;
            }
        }
        if (active > 0) {
            struct timespec pause_time = {0, 100000000};
            nanosleep(&pause_time, NULL);
        }
    }

    if (active > 0) {
        for (long i = 0; i < worker_count; i++)
            if (workers[i] > 0) kill(workers[i], SIGKILL);
    }

    for (long i = 0; i < worker_count; i++) {
        if (workers[i] > 0) {
            int status = 0;
            while (waitpid(workers[i], &status, 0) < 0 && errno == EINTR) {}
        }
    }

    long served = __sync_fetch_and_add(shared_served, 0);
    free(workers);
    munmap(shared_served, sizeof(*shared_served));
    if (context) SSL_CTX_free(context);
    close(listener);
    routes_clear();

    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGPIPE, &old_pipe, NULL);

    return api->number((double)served);
}

static GSValue http_method(
    GSValue *args,
    size_t argc,
    const char *method
)
{
    if (argc < 1 || args[0].type != V_STRING)
        return api->null();

    GSValue method_value = api->string(method);
    GSValue result;

    if (argc >= 3)
        result = http_request(
            (GSValue[]){
                method_value,
                args[0],
                args[1],
                args[2]
            },
            4
        );
    else if (argc >= 2)
        result = http_request(
            (GSValue[]){
                method_value,
                args[0],
                args[1]
            },
            3
        );
    else
        result = http_request(
            (GSValue[]){
                method_value,
                args[0]
            },
            2
        );

    api->release(method_value);
    return result;
}

static GSValue http_put(GSValue *args, size_t argc)
{
    return http_method(args, argc, "PUT");
}

static GSValue http_patch(GSValue *args, size_t argc)
{
    return http_method(args, argc, "PATCH");
}

static GSValue http_delete(GSValue *args, size_t argc)
{
    return http_method(args, argc, "DELETE");
}

static GSValue http_options(GSValue *args, size_t argc)
{
    return http_method(args, argc, "OPTIONS");
}

static GSValue route_page(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->boolean(0);
    const char *path = api->cstring(args[0]);
    if (!path || path[0] != '/' || strlen(path) > 2048)
        return api->boolean(0);
    GSValue response = api->object();
    GSValue body = api->string(api->cstring(args[1]));
    GSValue type = api->string("text/html; charset=utf-8");
    api->object_set(&response, "body", body);
    api->object_set(&response, "contentType", type);
    int ok = route_add("GET", path, response, 0);
    api->release(body);
    api->release(type);
    api->release(response);
    return api->boolean(ok);
}

static GSValue server_info(GSValue *args, size_t argc)
{
    (void)args; (void)argc;
    GSValue info = api->object(); GSValue v = api->string("1.0.8");
    api->object_set(&info, "version", v); api->release(v);
    v = api->string("greenServeFE native HTTP runtime"); api->object_set(&info, "name", v); api->release(v);
    GSValue features = api->array();
    const char *names[] = {"http-routing", "route-parameters", "middleware-chain", "middleware-next", "static-files", "templates", "json-responses", "jsonp-responses", "text-responses", "file-downloads", "form-parsing", "cookie-parsing", "response-cookies", "cors", "global-headers", "security-headers", "tls", "http-client", "request-timeouts", "prefork-worker-pool", "kernel-accept-distribution", "graceful-shutdown", "worker-recycling", "binary-request-body-base64", "binary-file-uploads", "configurable-body-limits", "gzip-compression", "keep-alive-connections"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) { v = api->string(names[i]); api->array_push(&features, v); api->release(v); }
    api->object_set(&info, "features", features); api->release(features); return info;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api)
{
    /*
     * Keep a module-owned API table for the lifetime of callbacks and
     * forked workers. The ABI v1 prefix is mandatory; memory is optional.
     */
    if (!native_api ||
        native_api->abi_version != GSFE_MODULE_ABI_VERSION ||
        !native_api->null || !native_api->number || !native_api->boolean ||
        !native_api->string || !native_api->object || !native_api->array ||
        !native_api->native || !native_api->copy || !native_api->retain ||
        !native_api->release || !native_api->array_push ||
        !native_api->array_count || !native_api->array_get ||
        !native_api->array_set || !native_api->object_count ||
        !native_api->object_key || !native_api->object_set ||
        !native_api->object_get || !native_api->cstring ||
        !native_api->truthy || !native_api->number_value)
        return gs_null();

    memcpy(&api_storage, native_api, sizeof(api_storage));
    api = &api_storage;

    /*
     * Ignore an absent or incompatible optional memory extension. The
     * module continues to work with the ABI v1 reference-counting API.
     */
    if (api->memory.abi_version != GSFE_MEMORY_API_VERSION ||
        api->memory.struct_size < sizeof(GSMemoryAPI) ||
        !api->memory.collect) {
        memset(&api_storage.memory, 0, sizeof(api_storage.memory));
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    GSValue module = api->object();
    GSValue fn;
    fn = api->native(server_info); api->object_set(&module, "info", fn); api->release(fn);

    fn = api->native(http_request);
    api->object_set(&module, "request", fn);
    api->release(fn);

    fn = api->native(http_get);
    api->object_set(&module, "http_get", fn);
    api->release(fn);

    fn = api->native(https_get);
    api->object_set(&module, "https_get", fn);
    api->release(fn);

    fn = api->native(http_post);
    api->object_set(&module, "http_post", fn);
    api->release(fn);

    fn = api->native(http_put);
    api->object_set(&module, "http_put", fn);
    api->release(fn);

    fn = api->native(http_patch);
    api->object_set(&module, "http_patch", fn);
    api->release(fn);

    fn = api->native(http_delete);
    api->object_set(&module, "http_delete", fn);
    api->release(fn);

    fn = api->native(http_options);
    api->object_set(&module, "http_options", fn);
    api->release(fn);

    fn = api->native(file_read);
    api->object_set(&module, "read_file", fn);
    api->release(fn);

    fn = api->native(file_write);
    api->object_set(&module, "write_file", fn);
    api->release(fn);

    fn = api->native(save_upload);
    api->object_set(&module, "save_upload", fn);
    api->release(fn);

    fn = api->native(render);
    api->object_set(&module, "render", fn);
    api->release(fn);

    fn = api->native(url_encode);
    api->object_set(&module, "url_encode", fn);
    api->release(fn);

    fn = api->native(json_escape);
    api->object_set(&module, "json_escape", fn);
    api->release(fn);

    fn = api->native(route_get);
    api->object_set(&module, "get", fn);
    api->release(fn);

    fn = api->native(route_page);
    api->object_set(&module, "page", fn);
    api->release(fn);

    fn = api->native(route_post);
    api->object_set(&module, "post", fn);
    api->release(fn);

    fn = api->native(route_put);
    api->object_set(&module, "put", fn);
    api->release(fn);

    fn = api->native(route_patch);
    api->object_set(&module, "patch", fn);
    api->release(fn);

    fn = api->native(route_delete);
    api->object_set(&module, "delete", fn);
    api->release(fn);

    fn = api->native(route_options);
    api->object_set(&module, "options", fn);
    api->release(fn);

    fn = api->native(route_any);
    api->object_set(&module, "any", fn);
    api->release(fn);

    fn = api->native(route_use);
    api->object_set(&module, "use", fn);
    api->release(fn);

    fn = api->native(route_clear);
    api->object_set(&module, "clear_routes", fn);
    api->release(fn);

    fn = api->native(serve);
    api->object_set(&module, "serve", fn);
    api->release(fn);

    return module;
}
