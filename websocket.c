#define _POSIX_C_SOURCE 200809L
#include "module.h"

#include <libwebsockets.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WS_VERSION "1.0.1"
#define WS_MAX_CONNECTIONS 512
#define WS_DEFAULT_MAX_MESSAGE (16u * 1024u * 1024u)
#define WS_DEFAULT_MAX_QUEUE (4u * 1024u * 1024u)
#define WS_EVENT_COUNT 6

/*
 * Keep a module-owned copy of the ABI table. libwebsockets callbacks can run
 * long after module_init() has returned, so never retain the caller's table
 * pointer. The optional memory extension is used only after validation.
 */
static GSNativeAPI api_storage;
static const GSNativeAPI *A;
static struct lws_context *ws_context;
static int ws_server_id;
static int ws_next_id = 1;
static int ws_running;
static int ws_stop_requested;
static size_t ws_max_message = WS_DEFAULT_MAX_MESSAGE;
static size_t ws_max_queue = WS_DEFAULT_MAX_QUEUE;

/* Collection is performed after libwebsockets service callbacks return. */
static size_t ws_gc_interval_services = 64;
static size_t ws_gc_service_count;
static size_t ws_gc_last_collected;
static int ws_gc_tracked_count_available;

static void ws_collect_if_due(void) {
    if (!A || !A->memory.collect) return;
    ws_gc_service_count++;
    if (ws_gc_service_count >= ws_gc_interval_services) {
        ws_gc_service_count = 0;
        ws_gc_last_collected = A->memory.collect();
    }
}

static void ws_collect_now(void) {
    if (A && A->memory.collect) {
        ws_gc_last_collected = A->memory.collect();
        ws_gc_service_count = 0;
    }
}

typedef struct WSMessage {
    unsigned char *data;
    size_t length;
    int binary;
    int opcode;
    struct WSMessage *next;
} WSMessage;

typedef struct {
    int id;
    int active;
    int established;
    int closing;
    int server_side;
    struct lws *wsi;
    unsigned char *rx;
    size_t rx_length;
    size_t rx_capacity;
    int rx_binary;
    int close_requested;
    int close_code;
    char close_reason[124];
    WSMessage *tx_head;
    WSMessage *tx_tail;
    size_t tx_bytes;
    GSValue handlers[WS_EVENT_COUNT];
    int handler_set[WS_EVENT_COUNT];
    /*
     * Handler GSValues are copied/retained by the runtime. Their native
     * references are external roots to the cycle collector for as long as
     * these slots remain set; release them exactly once on replacement or
     * connection teardown.
     */
} WSConnection;

static WSConnection connections[WS_MAX_CONNECTIONS];
static GSValue server_handlers[WS_EVENT_COUNT];
static int server_handler_set[WS_EVENT_COUNT];

static const char *event_names[WS_EVENT_COUNT] = {
    "open", "message", "close", "error", "pong", "drain"
};

static int event_index(const char *name) {
    if (!name) return -1;
    for (int i = 0; i < WS_EVENT_COUNT; i++)
        if (strcmp(name, event_names[i]) == 0) return i;
    return -1;
}

static WSConnection *connection_by_id(int id) {
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++)
        if (connections[i].active && connections[i].id == id) return &connections[i];
    return NULL;
}

static WSConnection *connection_by_wsi(struct lws *wsi) {
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++)
        if (connections[i].active && connections[i].wsi == wsi) return &connections[i];
    return NULL;
}

static WSConnection *connection_new(struct lws *wsi, int server_side) {
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++) {
        if (!connections[i].active) {
            WSConnection *c = &connections[i];
            memset(c, 0, sizeof(*c));
            c->id = ws_next_id++;
            if (ws_next_id < 1) ws_next_id = 1;
            c->active = 1;
            c->server_side = server_side;
            c->wsi = wsi;
            if (server_side) {
                for (int j = 0; j < WS_EVENT_COUNT; j++) {
                    if (server_handler_set[j]) {
                        c->handlers[j] = A->copy(server_handlers[j]);
                        c->handler_set[j] = 1;
                    }
                }
            }
            return c;
        }
    }
    return NULL;
}

static void queue_free(WSConnection *c) {
    WSMessage *m = c->tx_head;
    while (m) {
        WSMessage *next = m->next;
        free(m->data);
        free(m);
        m = next;
    }
    c->tx_head = c->tx_tail = NULL;
    c->tx_bytes = 0;
}

static void emit_event(WSConnection *c, const char *name, GSValue data) {
    int index = event_index(name);
    if (!c || index < 0 || !c->handler_set[index]) return;

    GSValue event = A->object();
    GSValue v = A->number(c->id);
    A->object_set(&event, "id", v);
    A->release(v);
    v = A->string(name);
    A->object_set(&event, "event", v);
    A->release(v);
    A->object_set(&event, "data", data);

    GSValue result = A->null();
    if (A->call) (void)A->call(A->context, c->handlers[index], &event, 1, &result);
    A->release(result);
    A->release(event);
}

static void connection_destroy(WSConnection *c) {
    if (!c) return;
    for (int i = 0; i < WS_EVENT_COUNT; i++) {
        if (c->handler_set[i]) A->release(c->handlers[i]);
        c->handler_set[i] = 0;
    }
    free(c->rx);
    c->rx = NULL;
    c->rx_length = c->rx_capacity = 0;
    queue_free(c);
    c->active = 0;
    c->wsi = NULL;
}

static int rx_append(WSConnection *c, const void *data, size_t length) {
    if (c->rx_length > ws_max_message || length > ws_max_message - c->rx_length) return 0;
    size_t needed = c->rx_length + length;
    if (!c->rx || needed > c->rx_capacity) {
        size_t cap = c->rx_capacity ? c->rx_capacity : 4096;
        while (cap < needed) {
            if (cap > ws_max_message / 2) { cap = ws_max_message; break; }
            cap *= 2;
        }
        unsigned char *p = realloc(c->rx, cap + 1);
        if (!p) return 0;
        c->rx = p;
        c->rx_capacity = cap;
    }
    if (length) memcpy(c->rx + c->rx_length, data, length);
    c->rx_length += length;
    c->rx[c->rx_length] = 0;
    return 1;
}

static char *base64_encode(const unsigned char *src, size_t len) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (len > (SIZE_MAX - 4) / 4 * 3) return NULL;
    size_t out_len = ((len + 2) / 3) * 4;
    char *out = malloc(out_len + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1 < len) v |= (uint32_t)src[i + 1] << 8;
        if (i + 2 < len) v |= src[i + 2];
        out[j++] = alphabet[(v >> 18) & 63];
        out[j++] = alphabet[(v >> 12) & 63];
        out[j++] = i + 1 < len ? alphabet[(v >> 6) & 63] : '=';
        out[j++] = i + 2 < len ? alphabet[v & 63] : '=';
    }
    out[j] = 0;
    return out;
}

static void emit_message(WSConnection *c, int binary) {
    GSValue data;
    if (binary) {
        char *encoded = base64_encode(c->rx, c->rx_length);
        data = A->string(encoded ? encoded : "");
        free(encoded);
    } else {
        data = A->string((const char *)(c->rx ? c->rx : (unsigned char *)""));
    }

    GSValue message = A->object();
    A->object_set(&message, "data", data);
    A->release(data);
    GSValue v = A->boolean(binary);
    A->object_set(&message, "binary", v);
    A->release(v);
    v = A->number((double)c->rx_length);
    A->object_set(&message, "bytes", v);
    A->release(v);
    emit_event(c, "message", message);
    A->release(message);
    c->rx_length = 0;
    if (c->rx) c->rx[0] = 0;
}

static int base64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static unsigned char *base64_decode(const char *src, size_t *out_length) {
    size_t n = strlen(src);
    if (n % 4 != 0 || n > (SIZE_MAX / 3) * 4) return NULL;
    size_t cap = (n / 4) * 3;
    unsigned char *out = malloc(cap ? cap : 1);
    if (!out) return NULL;
    size_t used = 0;
    for (size_t i = 0; i < n; i += 4) {
        int a = base64_value((unsigned char)src[i]);
        int b = base64_value((unsigned char)src[i + 1]);
        int c = src[i + 2] == '=' ? 0 : base64_value((unsigned char)src[i + 2]);
        int d = src[i + 3] == '=' ? 0 : base64_value((unsigned char)src[i + 3]);
        int last = i + 4 == n;
        if (a < 0 || b < 0 || c < 0 || d < 0 ||
            (!last && (src[i + 2] == '=' || src[i + 3] == '=')) ||
            (src[i + 2] == '=' && src[i + 3] != '=')) {
            free(out);
            return NULL;
        }
        uint32_t value = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
                         ((uint32_t)c << 6) | (uint32_t)d;
        out[used++] = (unsigned char)(value >> 16);
        if (src[i + 2] != '=') out[used++] = (unsigned char)(value >> 8);
        if (src[i + 3] != '=') out[used++] = (unsigned char)value;
    }
    *out_length = used;
    return out;
}

static int websocket_callback(struct lws *wsi, enum lws_callback_reasons reason,
                             void *user, void *in, size_t len);

static const struct lws_protocols ws_protocols[] = {
    { "gsfe-websocket", websocket_callback, 0, 65536, 0, NULL, 0 },
    { NULL, NULL, 0, 0, 0, NULL, 0 }
};

static int websocket_callback(struct lws *wsi, enum lws_callback_reasons reason,
                             void *user, void *in, size_t len) {
    (void)user;
    WSConnection *c = connection_by_wsi(wsi);

    switch (reason) {
        case LWS_CALLBACK_ESTABLISHED:
        case LWS_CALLBACK_CLIENT_ESTABLISHED:
            if (!c) c = connection_new(wsi, reason == LWS_CALLBACK_ESTABLISHED);
            if (!c) return -1;
            c->established = 1;
            emit_event(c, "open", A->null());
            break;

        case LWS_CALLBACK_RECEIVE:
        case LWS_CALLBACK_CLIENT_RECEIVE:
            if (!c) return -1;
            if (lws_is_first_fragment(wsi)) c->rx_binary = lws_frame_is_binary(wsi);
            if (!rx_append(c, in, len)) {
                lws_close_reason(wsi, LWS_CLOSE_STATUS_MESSAGE_TOO_LARGE,
                                 (unsigned char *)"message too large", 17);
                return -1;
            }
            if (lws_is_final_fragment(wsi) &&
                lws_remaining_packet_payload(wsi) == 0) {
                emit_message(c, c->rx_binary);
            }
            break;

        case LWS_CALLBACK_CLIENT_RECEIVE_PONG:
            if (c) {
                GSValue payload = A->string(in ? (const char *)in : "");
                emit_event(c, "pong", payload);
                A->release(payload);
            }
            break;

        case LWS_CALLBACK_SERVER_WRITEABLE:
        case LWS_CALLBACK_CLIENT_WRITEABLE:
            if (!c) break;
            if (c->tx_head) {
                WSMessage *m = c->tx_head;
                unsigned char *buf = malloc(LWS_PRE + m->length);
                if (!buf) return -1;
                if (m->length) memcpy(buf + LWS_PRE, m->data, m->length);
                int written = lws_write(wsi, buf + LWS_PRE, m->length,
                                        m->opcode == LWS_WRITE_PING ? LWS_WRITE_PING : (m->binary ? LWS_WRITE_BINARY : LWS_WRITE_TEXT));
                free(buf);
                if (written < 0 || (size_t)written != m->length) return -1;
                c->tx_head = m->next;
                if (!c->tx_head) c->tx_tail = NULL;
                c->tx_bytes -= m->length;
                free(m->data);
                free(m);
                if (c->tx_head) (void)lws_callback_on_writable(wsi);
                else {
                    emit_event(c, "drain", A->null());
                    if (c->close_requested) {
                        lws_close_reason(wsi, (enum lws_close_status)c->close_code,
                                         (unsigned char *)c->close_reason,
                                         strlen(c->close_reason));
                        return -1;
                    }
                }
            } else if (c->close_requested) {
                lws_close_reason(wsi, (enum lws_close_status)c->close_code,
                                 (unsigned char *)c->close_reason,
                                 strlen(c->close_reason));
                return -1;
            }
            break;

        case LWS_CALLBACK_CLOSED:
        case LWS_CALLBACK_CLIENT_CLOSED:
            if (c) {
                emit_event(c, "close", A->null());
                connection_destroy(c);
            }
            break;

        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            if (c) {
                GSValue error = A->string(in ? (const char *)in : "connection failed");
                emit_event(c, "error", error);
                A->release(error);
                connection_destroy(c);
            }
            break;

        default:
            break;
    }
    return 0;
}

static int context_create(int port, const char *iface,
                          const char *cert, const char *key) {
    if (ws_context) return port == CONTEXT_PORT_NO_LISTEN || ws_server_id ? 1 : 0;

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = port;
    info.iface = iface && *iface ? iface : NULL;
    info.protocols = ws_protocols;
    info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT |
                   LWS_SERVER_OPTION_VALIDATE_UTF8;
    info.ssl_cert_filepath = cert && *cert ? cert : NULL;
    info.ssl_private_key_filepath = key && *key ? key : NULL;
    info.timeout_secs = 30;
    info.max_http_header_data = 8192;
    info.max_http_header_pool = 32;
    info.pt_serv_buf_size = 65536;
    ws_context = lws_create_context(&info);
    return ws_context != NULL;
}

static long option_number(GSValue options, const char *key, long fallback) {
    GSValue v = A->object_get(options, key);
    long result = v.type == V_NUMBER ? (long)A->number_value(v) : fallback;
    A->release(v);
    return result;
}


static GSValue ws_listen(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_NUMBER) return A->null();
    int port = (int)A->number_value(args[0]);
    if (port < 0 || port > 65535 || ws_server_id) return A->null();

    char *iface = count > 3 && args[3].type == V_STRING ? strdup(A->cstring(args[3])) : NULL;
    char *cert = count > 1 && args[1].type == V_STRING ? strdup(A->cstring(args[1])) : NULL;
    char *key = count > 2 && args[2].type == V_STRING ? strdup(A->cstring(args[2])) : NULL;
    if ((cert && !key) || (!cert && key)) {
        free(iface); free(cert); free(key); return A->null();
    }

    int ok = context_create(port, iface, cert, key);
    free(iface); free(cert); free(key);
    if (!ok) return A->null();

    ws_server_id = ws_next_id++;
    if (ws_next_id < 1) ws_next_id = 1;
    return A->number(ws_server_id);
}

static int parse_url(const char *url, char *host, size_t host_cap,
                     int *port, char *path, size_t path_cap, int *secure) {
    const char *p;
    if (!strncmp(url, "wss://", 6)) { *secure = 1; *port = 443; p = url + 6; }
    else if (!strncmp(url, "ws://", 5)) { *secure = 0; *port = 80; p = url + 5; }
    else return 0;

    const char *end = strpbrk(p, "/?#");
    size_t n = end ? (size_t)(end - p) : strlen(p);
    if (!n || n >= host_cap) return 0;
    char authority[1024];
    if (n >= sizeof(authority)) return 0;
    memcpy(authority, p, n); authority[n] = 0;

    char *port_text = NULL;
    if (authority[0] == '[') {
        char *close = strchr(authority, ']');
        if (!close) return 0;
        *close = 0;
        if (strlen(authority + 1) >= host_cap) return 0;
        strcpy(host, authority + 1);
        if (close[1] == ':') port_text = close + 2;
        else if (close[1] != 0) return 0;
    } else {
        char *colon = strrchr(authority, ':');
        if (colon) { *colon = 0; port_text = colon + 1; }
        if (!*authority || strlen(authority) >= host_cap) return 0;
        strcpy(host, authority);
    }
    if (port_text) {
        char *tail = NULL;
        long value = strtol(port_text, &tail, 10);
        if (!*port_text || !tail || *tail || value < 1 || value > 65535) return 0;
        *port = (int)value;
    }

    const char *path_start = end && *end == '/' ? end : "/";
    if (end && *end == '?') {
        if (snprintf(path, path_cap, "/%s", end) >= (int)path_cap) return 0;
    } else if (end && *end == '#') return 0;
    else if (snprintf(path, path_cap, "%s", path_start) >= (int)path_cap) return 0;
    return 1;
}

static GSValue ws_connect(GSValue *args, size_t count) {
    if (count < 1 || args[0].type != V_STRING) return A->null();
    char host[512], path[2048];
    int port, secure;
    if (!parse_url(A->cstring(args[0]), host, sizeof(host), &port,
                   path, sizeof(path), &secure)) return A->null();

    if (!context_create(CONTEXT_PORT_NO_LISTEN, NULL, NULL, NULL)) return A->null();

    const char *subprotocol = count > 1 && args[1].type == V_STRING ?
                              A->cstring(args[1]) : "gsfe-websocket";
    const char *origin = count > 2 && args[2].type == V_STRING ?
                         A->cstring(args[2]) : NULL;

    struct lws_client_connect_info ci;
    memset(&ci, 0, sizeof(ci));
    ci.context = ws_context;
    ci.address = host;
    ci.port = port;
    ci.path = path;
    ci.host = host;
    ci.origin = origin;
    ci.protocol = subprotocol;
    ci.local_protocol_name = "gsfe-websocket";
    ci.ssl_connection = secure ? LCCSCF_USE_SSL : 0;
    ci.ietf_version_or_minus_one = -1;

    struct lws *wsi = lws_client_connect_via_info(&ci);
    if (!wsi) return A->null();
    WSConnection *c = connection_new(wsi, 0);
    if (!c) {
        lws_set_timeout(wsi, PENDING_TIMEOUT_CLOSE_SEND, LWS_TO_KILL_ASYNC);
        return A->null();
    }
    return A->number(c->id);
}

static GSValue ws_send(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_NUMBER || args[1].type != V_STRING)
        return A->boolean(0);
    WSConnection *c = connection_by_id((int)A->number_value(args[0]));
    if (!c || !c->wsi) return A->boolean(0);

    const char *data = A->cstring(args[1]);
    if (!data) return A->boolean(0);
    size_t length = strlen(data);
    int binary = count > 2 && A->truthy(args[2]);
    if (length > ws_max_message || c->tx_bytes > ws_max_queue || length > ws_max_queue - c->tx_bytes)
        return A->boolean(0);

    WSMessage *m = calloc(1, sizeof(*m));
    if (!m) return A->boolean(0);
    m->data = malloc(length ? length : 1);
    if (!m->data) { free(m); return A->boolean(0); }
    if (length) memcpy(m->data, data, length);
    m->length = length;
    m->binary = binary;
    m->opcode = binary ? LWS_WRITE_BINARY : LWS_WRITE_TEXT;
    if (c->tx_tail) c->tx_tail->next = m;
    else c->tx_head = m;
    c->tx_tail = m;
    c->tx_bytes += length;
    (void)lws_callback_on_writable(c->wsi);
    return A->boolean(1);
}

 
static GSValue ws_send_binary(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_NUMBER || args[1].type != V_STRING)
        return A->boolean(0);
    WSConnection *c = connection_by_id((int)A->number_value(args[0]));
    if (!c || !c->wsi) return A->boolean(0);
    const char *encoded = A->cstring(args[1]);
    if (!encoded) return A->boolean(0);
    size_t length = 0;
    unsigned char *decoded = base64_decode(encoded, &length);
    if (!decoded) return A->boolean(0);
    if (length > ws_max_message || c->tx_bytes > ws_max_queue ||
        length > ws_max_queue - c->tx_bytes) {
        free(decoded);
        return A->boolean(0);
    }
    WSMessage *m = calloc(1, sizeof(*m));
    if (!m) { free(decoded); return A->boolean(0); }
    m->data = decoded;
    m->length = length;
    m->binary = 1;
    m->opcode = LWS_WRITE_BINARY;
    if (c->tx_tail) c->tx_tail->next = m;
    else c->tx_head = m;
    c->tx_tail = m;
    c->tx_bytes += length;
    (void)lws_callback_on_writable(c->wsi);
    return A->boolean(1);
}

static GSValue ws_on(GSValue *args, size_t count) {
    if (count < 3 || args[0].type != V_NUMBER ||
        args[1].type != V_STRING ||
        (args[2].type != V_FUNCTION && args[2].type != V_NATIVE))
        return A->boolean(0);
    int id = (int)A->number_value(args[0]);
    int index = event_index(A->cstring(args[1]));
    if (index < 0) return A->boolean(0);
    if (id == ws_server_id && ws_server_id) {
        if (server_handler_set[index]) A->release(server_handlers[index]);
        server_handlers[index] = A->copy(args[2]);
        server_handler_set[index] = 1;
        return A->boolean(1);
    }
    WSConnection *c = connection_by_id(id);
    if (!c) return A->boolean(0);
    if (c->handler_set[index]) A->release(c->handlers[index]);
    c->handlers[index] = A->copy(args[2]);
    c->handler_set[index] = 1;
    return A->boolean(1);
}

static GSValue ws_off(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_NUMBER || args[1].type != V_STRING)
        return A->boolean(0);
    int id = (int)A->number_value(args[0]);
    int index = event_index(A->cstring(args[1]));
    if (index < 0) return A->boolean(0);
    if (id == ws_server_id && ws_server_id && server_handler_set[index]) {
        A->release(server_handlers[index]);
        server_handler_set[index] = 0;
        return A->boolean(1);
    }
    WSConnection *c = connection_by_id(id);
    if (!c || !c->handler_set[index]) return A->boolean(0);
    A->release(c->handlers[index]);
    c->handler_set[index] = 0;
    return A->boolean(1);
}

static GSValue ws_poll(GSValue *args, size_t count) {
    if (!ws_context) return A->number(-1);
    int timeout = count && args[0].type == V_NUMBER ?
                  (int)A->number_value(args[0]) : 0;
    if (timeout < 0) timeout = 0;
    if (timeout > 60000) timeout = 60000;
    int result = lws_service(ws_context, timeout);
    ws_collect_if_due();
    return A->number(result);
}

static GSValue ws_run(GSValue *args, size_t count) {
    (void)args; (void)count;
    if (!ws_context || ws_running) return A->boolean(0);
    ws_running = 1;
    ws_stop_requested = 0;
    while (ws_context && !ws_stop_requested) {
        (void)lws_service(ws_context, 100);
        ws_collect_if_due();
    }
    ws_running = 0;
    ws_collect_now();
    return A->boolean(1);
}

static GSValue ws_stop(GSValue *args, size_t count) {
    (void)args; (void)count;
    ws_stop_requested = 1;
    if (ws_context) lws_cancel_service(ws_context);
    return A->boolean(1);
}

static GSValue ws_close(GSValue *args, size_t count) {
    if (!count || args[0].type != V_NUMBER) return A->boolean(0);
    WSConnection *c = connection_by_id((int)A->number_value(args[0]));
    if (!c || !c->wsi) return A->boolean(0);
    int code = count > 1 && args[1].type == V_NUMBER ?
               (int)A->number_value(args[1]) : LWS_CLOSE_STATUS_NORMAL;
    if (code < 1000 || code > 4999 || code == 1004 || code == 1005 ||
        code == 1006 || code == 1015 || (code > 1014 && code < 3000))
        return A->boolean(0);
    const char *reason = count > 2 && args[2].type == V_STRING ?
                         A->cstring(args[2]) : "";
    size_t n = reason ? strlen(reason) : 0;
    if (n > 123) return A->boolean(0);
    c->close_requested = 1;
    c->closing = 1;
    c->close_code = code;
    if (n) memcpy(c->close_reason, reason, n);
    c->close_reason[n] = 0;
    (void)lws_callback_on_writable(c->wsi);
    return A->boolean(1);
}

static GSValue ws_ping(GSValue *args, size_t count) {
    if (!count || args[0].type != V_NUMBER) return A->boolean(0);
    WSConnection *c = connection_by_id((int)A->number_value(args[0]));
    if (!c || !c->wsi) return A->boolean(0);
    const char *payload = count > 1 && args[1].type == V_STRING ?
                          A->cstring(args[1]) : "";
    size_t n = payload ? strlen(payload) : 0;
    if (n > 125 || c->tx_bytes > ws_max_queue || n > ws_max_queue - c->tx_bytes) return A->boolean(0);
    WSMessage *m = calloc(1, sizeof(*m));
    if (!m) return A->boolean(0);
    m->data = malloc(n ? n : 1);
    if (!m->data) { free(m); return A->boolean(0); }
    if (n) memcpy(m->data, payload, n);
    m->length = n;
    m->opcode = LWS_WRITE_PING;
    if (c->tx_tail) c->tx_tail->next = m;
    else c->tx_head = m;
    c->tx_tail = m;
    c->tx_bytes += n;
    (void)lws_callback_on_writable(c->wsi);
    return A->boolean(1);
}

static GSValue ws_broadcast(GSValue *args, size_t count) {
    if (count < 2 || args[0].type != V_NUMBER || args[1].type != V_STRING)
        return A->number(0);
    int server_id = (int)A->number_value(args[0]);
    const char *data = A->cstring(args[1]);
    int binary = count > 2 && A->truthy(args[2]);
    int sent = 0;
    if (server_id != ws_server_id || !data) return A->number(0);
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++) {
        WSConnection *c = &connections[i];
        if (c->active && c->server_side) {
            GSValue id = A->number(c->id);
            GSValue payload = A->string(data);
            GSValue mode = A->boolean(binary);
            GSValue call_args[3] = { id, payload, mode };
            GSValue result = ws_send(call_args, 3);
            if (result.type == V_BOOL && result.as.boolean) sent++;
            A->release(result); A->release(id); A->release(payload); A->release(mode);
        }
    }
    return A->number(sent);
}

static GSValue ws_clients(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue result = A->array();
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++) {
        WSConnection *c = &connections[i];
        if (c->active && c->server_side) {
            GSValue id = A->number(c->id);
            A->array_push(&result, id);
            A->release(id);
        }
    }
    return result;
}

static GSValue ws_state(GSValue *args, size_t count) {
    if (!count || args[0].type != V_NUMBER) return A->string("invalid");
    int id = (int)A->number_value(args[0]);
    if (id == ws_server_id && ws_server_id) return A->string("listening");
    WSConnection *c = connection_by_id(id);
    return A->string(!c ? "closed" : c->closing ? "closing" : c->established ? "open" : "connecting");
}

static GSValue ws_configure(GSValue *args, size_t count) {
    if (!count || args[0].type != V_OBJECT) return A->boolean(0);
    long max_message = option_number(args[0], "max_message_bytes", (long)ws_max_message);
    long max_queue = option_number(args[0], "max_queue_bytes", (long)ws_max_queue);
    if (max_message < 1024 || max_message > 64L * 1024L * 1024L ||
        max_queue < 1024 || max_queue > 256L * 1024L * 1024L) return A->boolean(0);
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++) {
        if (connections[i].active &&
            (connections[i].rx_length > (size_t)max_message ||
             connections[i].tx_bytes > (size_t)max_queue))
            return A->boolean(0);
    }
    long gc_interval = option_number(args[0], "gc_interval_services",
                                     (long)ws_gc_interval_services);
    if (gc_interval < 1 || gc_interval > 100000) return A->boolean(0);

    ws_max_message = (size_t)max_message;
    ws_max_queue = (size_t)max_queue;
    ws_gc_interval_services = (size_t)gc_interval;
    if (ws_gc_service_count >= ws_gc_interval_services)
        ws_gc_service_count = 0;
    return A->boolean(1);
}

static GSValue ws_stats(GSValue *args, size_t count) {
    (void)args; (void)count;
    size_t active = 0, queued = 0, queued_bytes = 0;
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++) {
        if (connections[i].active) {
            active++;
            for (WSMessage *m = connections[i].tx_head; m; m = m->next) queued++;
            queued_bytes += connections[i].tx_bytes;
        }
    }
    GSValue o = A->object(), v;
    v = A->number((double)active); A->object_set(&o, "connections", v); A->release(v);
    v = A->number((double)queued); A->object_set(&o, "queued_messages", v); A->release(v);
    v = A->number((double)queued_bytes); A->object_set(&o, "queued_bytes", v); A->release(v);
    v = A->number((double)ws_max_message); A->object_set(&o, "max_message_bytes", v); A->release(v);
    v = A->number((double)ws_max_queue); A->object_set(&o, "max_queue_bytes", v); A->release(v);
    v = A->number((double)ws_gc_interval_services); A->object_set(&o, "gc_interval_services", v); A->release(v);
    v = A->number((double)ws_gc_last_collected); A->object_set(&o, "last_collected", v); A->release(v);
    v = A->number((double)(ws_gc_tracked_count_available && A->memory.tracked_count ? A->memory.tracked_count() : 0));
    A->object_set(&o, "gc_tracked_values", v); A->release(v);
    v = A->boolean(A->memory.collect != NULL); A->object_set(&o, "gc_available", v); A->release(v);
    return o;
}

static GSValue ws_shutdown(GSValue *args, size_t count) {
    (void)args; (void)count;
    if (ws_running) { ws_stop_requested = 1; lws_cancel_service(ws_context); return A->boolean(0); }
    if (ws_context) lws_context_destroy(ws_context);
    ws_context = NULL;
    ws_server_id = 0;
    for (int i = 0; i < WS_MAX_CONNECTIONS; i++)
        if (connections[i].active) connection_destroy(&connections[i]);
    for (int i = 0; i < WS_EVENT_COUNT; i++) {
        if (server_handler_set[i]) A->release(server_handlers[i]);
        server_handler_set[i] = 0;
    }
    ws_gc_service_count = 0;
    ws_collect_now();
    return A->boolean(1);
}

static GSValue ws_info(GSValue *args, size_t count) {
    (void)args; (void)count;
    GSValue o = A->object(), v;
    v = A->string("websocket"); A->object_set(&o, "name", v); A->release(v);
    v = A->string(WS_VERSION); A->object_set(&o, "version", v); A->release(v);
    v = A->string("libwebsockets-backed WebSocket client/server; ws:// and wss://; TLS; event callbacks; bounded queues; fragmentation; ping/pong; graceful close; VM cycle-collector integration");
    A->object_set(&o, "description", v); A->release(v);
    v = A->string("libwebsockets"); A->object_set(&o, "backend", v); A->release(v);
    v = A->boolean(ws_context != NULL); A->object_set(&o, "initialized", v); A->release(v);
    v = A->string("MIT"); A->object_set(&o, "backend_license", v); A->release(v);
    return o;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    /*
     * The ABI v1 prefix is required. Memory management is an optional,
     * versioned extension so this module remains loadable by older runtimes.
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
    A = &api_storage;

    /*
     * Do not dereference an absent or incompatible memory extension.
     * collect is the minimum operation required for periodic cycle cleanup;
     * tracked_count is optional and is used only for diagnostics.
     */
    if (A->memory.abi_version != GSFE_MEMORY_API_VERSION ||
        A->memory.struct_size < offsetof(GSMemoryAPI, collect) +
                                sizeof(A->memory.collect) ||
        !A->memory.collect) {
        memset(&api_storage.memory, 0, sizeof(api_storage.memory));
    } else {
        ws_gc_tracked_count_available =
            A->memory.struct_size >= offsetof(GSMemoryAPI, tracked_count) +
                                     sizeof(A->memory.tracked_count);
    }

    GSValue module = A->object(), v;
#define ADD(name, fn) do { v = A->native(fn); A->object_set(&module, name, v); A->release(v); } while (0)
    ADD("listen", ws_listen);
    ADD("connect", ws_connect);
    ADD("on", ws_on);
    ADD("off", ws_off);
    ADD("send", ws_send);
    ADD("send_binary", ws_send_binary);
    ADD("broadcast", ws_broadcast);
    ADD("ping", ws_ping);
    ADD("close", ws_close);
    ADD("clients", ws_clients);
    ADD("state", ws_state);
    ADD("poll", ws_poll);
    ADD("run", ws_run);
    ADD("stop", ws_stop);
    ADD("shutdown", ws_shutdown);
    ADD("configure", ws_configure);
    ADD("stats", ws_stats);
    ADD("info", ws_info);
#undef ADD
    v = A->string(WS_VERSION);
    A->object_set(&module, "version", v);
    A->release(v);
    return module;
}
