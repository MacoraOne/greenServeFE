#include "module.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const GSNativeAPI *api;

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


typedef struct { char *data; size_t length, capacity; } CBuffer;

static int reserve(CBuffer *b, size_t extra)
{
    if (extra > (size_t)-1 - b->length - 1) return 0;
    size_t need = b->length + extra + 1;
    if (need <= b->capacity) return 1;
    size_t cap = b->capacity ? b->capacity : 512;
    while (cap < need) {
        if (cap > (size_t)-1 / 2) { cap = need; break; }
        cap *= 2;
    }
    char *p = module_realloc(b->data, cap);
    if (!p) return 0;
    b->data = p; b->capacity = cap;
    if (!b->length) b->data[0] = 0;
    return 1;
}

static int append_n(CBuffer *b, const char *s, size_t n)
{
    if (!s) return 1;
    if (!reserve(b, n)) return 0;
    memcpy(b->data + b->length, s, n);
    b->length += n;
    b->data[b->length] = 0;
    return 1;
}

static int append(CBuffer *b, const char *s)
{
    return append_n(b, s ? s : "", strlen(s ? s : ""));
}

static void clear(CBuffer *b)
{
    module_free(b->data); memset(b, 0, sizeof(*b));
}

static int escape_html(CBuffer *b, const char *s)
{
    if (!s) return 1;
    for (; *s; s++) {
        const char *replacement = NULL;
        switch (*s) {
            case '&': replacement = "&amp;"; break;
            case '<': replacement = "&lt;"; break;
            case '>': replacement = "&gt;"; break;
            case '"': replacement = "&quot;"; break;
            case '\'': replacement = "&#39;"; break;
            default: break;
        }
        if (replacement) { if (!append(b, replacement)) return 0; }
        else if (!append_n(b, s, 1)) return 0;
    }
    return 1;
}

static GSValue get_field(GSValue object, const char *key)
{
    if (object.type != V_OBJECT) return api->null();
    return api->object_get(object, key);
}

static char *copy_string_field(GSValue object, const char *key, const char *fallback)
{
    GSValue value = get_field(object, key);
    const char *source = value.type == V_STRING ? api->cstring(value) : fallback;
    size_t length = strlen(source ? source : "");
    char *copy = module_alloc(length + 1);
    if (copy) memcpy(copy, source ? source : "", length + 1);
    if (value.type != V_NULL) api->release(value);
    return copy;
}

static int safe_href(const char *href)
{
    if (!href || !*href) return 0;
    for (const unsigned char *p = (const unsigned char *)href; *p; p++)
        if (*p < 0x20 || *p == '"' || *p == '\'' || *p == '<' || *p == '>' || *p == '\\')
            return 0;
    /* Relative paths, fragments and query links are fine; external URLs must be HTTP(S). */
    if (strstr(href, ":") && strncmp(href, "https://", 8) &&
        strncmp(href, "http://", 7) && strncmp(href, "mailto:", 7))
        return 0;
    return 1;
}

static GSValue construct_escape(GSValue *args, size_t argc)
{
    if (!argc) return api->string("");
    CBuffer out = {0};
    if (!escape_html(&out, api->cstring(args[0]))) { clear(&out); return api->null(); }
    GSValue result = api->string(out.data ? out.data : "");
    clear(&out);
    return result;
}

static GSValue construct_link(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->null();
    const char *href = api->cstring(args[1]);
    if (!safe_href(href)) return api->null();
    CBuffer out = {0};
    if (!append(&out, "<a href=\"") || !escape_html(&out, href) ||
        !append(&out, "\">") || !escape_html(&out, api->cstring(args[0])) ||
        !append(&out, "</a>")) { clear(&out); return api->null(); }
    GSValue result = api->string(out.data ? out.data : "");
    clear(&out);
    return result;
}

static int allowed_tag(const char *tag)
{
    static const char *allowed[] = {
        "main","section","article","header","footer","nav","div","span",
        "h1","h2","h3","h4","h5","h6","p","ul","ol","li","strong","em",
        "small","b","i","mark","time","figure","figcaption","aside","details",
        "summary","table","thead","tbody","tfoot","tr","th","td","caption",
        "form","fieldset","legend","label","button","input","textarea","select",
        "option","optgroup","output","progress","meter","pre","code","blockquote",
        "hr","br","img","picture","source","video","audio","track","canvas"
    };
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++)
        if (!strcmp(tag, allowed[i])) return 1;
    return 0;
}

static int void_tag(const char *tag)
{
    return !strcmp(tag, "hr") || !strcmp(tag, "br") || !strcmp(tag, "input") ||
           !strcmp(tag, "img") || !strcmp(tag, "source") || !strcmp(tag, "track");
}

static int allowed_attribute(const char *name)
{
    if (!name || !*name) return 0;
    /* Attribute names must be inert tokens; never accept quotes, whitespace or '='. */
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (!(isalnum(*p) || *p == '-' || *p == ':' || *p == '_')) return 0;
    static const char *allowed[] = {
        "id","class","title","role","name","value","type","placeholder","for",
        "href","src","alt","width","height","target","rel","download","method",
        "action","enctype","autocomplete","required","disabled","checked","selected",
        "multiple","readonly","readOnly","min","max","step","minlength","maxlength",
        "rows","cols","colspan","rowspan","scope","tabindex","open","controls",
        "autoplay","muted","loop","poster","preload","kind","label","max","low",
        "high","optimum","form","accept","pattern","inputmode","spellcheck",
        "aria-label","aria-labelledby","aria-describedby","aria-live","aria-hidden",
        "aria-expanded","aria-controls","aria-current","data-testid","style"
    };
    if (!strncmp(name, "data-", 5) || !strncmp(name, "aria-", 5)) return 1;
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++)
        if (!strcmp(name, allowed[i])) return 1;
    return 0;
}

static int boolean_attribute(const char *name)
{
    static const char *names[] = {
        "required","disabled","checked","selected","multiple","readonly","readOnly",
        "open","controls","autoplay","muted","loop"
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!strcmp(name, names[i])) return 1;
    return 0;
}

static GSValue construct_element(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING) return api->null();
    const char *tag = api->cstring(args[0]);
    if (!allowed_tag(tag)) return api->null();

    CBuffer out = {0};
    if (!append(&out, "<") || !append(&out, tag)) goto fail;

    if (argc >= 3 && args[2].type == V_OBJECT) {
        GSValue attrs = args[2];
        for (size_t i = 0; i < api->object_count(attrs); i++) {
            const char *name = api->object_key(attrs, i);
            if (!name || !allowed_attribute(name)) continue;
            GSValue value = api->object_get(attrs, name);
            if (boolean_attribute(name)) {
                if (api->truthy(value) && (!append(&out, " ") || !append(&out, name) ||
                                           !append(&out, "=\"\""))) {
                    if (value.type != V_NULL) api->release(value);
                    goto fail;
                }
            } else if (value.type == V_STRING || value.type == V_NUMBER) {
                char number[64];
                const char *text = value.type == V_STRING ? api->cstring(value) :
                    (snprintf(number, sizeof number, "%.15g", api->number_value(value)), number);
                if ((!strcmp(name, "href") || !strcmp(name, "src") || !strcmp(name, "action")) &&
                    !safe_href(text)) {
                    if (value.type != V_NULL) api->release(value);
                    goto fail;
                }
                if (!append(&out, " ") || !append(&out, name) || !append(&out, "=\"") ||
                    !escape_html(&out, text) || !append(&out, "\"")) {
                    if (value.type != V_NULL) api->release(value);
                    goto fail;
                }
            }
            if (value.type != V_NULL) api->release(value);
        }
    }

    if (!append(&out, ">")) goto fail;
    if (!void_tag(tag)) {
        if (!escape_html(&out, args[1].type == V_STRING ? api->cstring(args[1]) : "") ||
            !append(&out, "</") || !append(&out, tag) || !append(&out, ">")) goto fail;
    }
    {
        GSValue result = api->string(out.data ? out.data : "");
        clear(&out);
        return result;
    }
fail:
    clear(&out);
    return api->null();
}

static GSValue construct_meta(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING || args[1].type != V_STRING)
        return api->null();
    const char *name = api->cstring(args[0]);
    if (strcmp(name, "description") && strcmp(name, "author") &&
        strcmp(name, "theme-color") && strcmp(name, "robots") &&
        strcmp(name, "application-name") && strcmp(name, "og:title") &&
        strcmp(name, "og:description") && strcmp(name, "og:image") &&
        strcmp(name, "twitter:card") && strcmp(name, "twitter:title") &&
        strcmp(name, "twitter:description")) return api->null();
    CBuffer out = {0};
    if (!append(&out, "<meta name=\"") || !escape_html(&out, name) ||
        !append(&out, "\" content=\"") || !escape_html(&out, api->cstring(args[1])) ||
        !append(&out, "\">")) {
        clear(&out);
        return api->null();
    }
    GSValue result = api->string(out.data ? out.data : "");
    clear(&out);
    return result;
}

static GSValue construct_style(GSValue *args, size_t argc)
{
    if (!argc) return api->string("<style></style>");
    CBuffer out = {0};
    if (!append(&out, "<style>\n") || !append(&out, api->cstring(args[0])) ||
        !append(&out, "\n</style>")) { clear(&out); return api->null(); }
    GSValue result = api->string(out.data);
    clear(&out);
    return result;
}

static GSValue construct_script(GSValue *args, size_t argc)
{
    if (!argc) return api->string("<script></script>");
    CBuffer out = {0};
    if (!append(&out, "<script>\n") || !append(&out, api->cstring(args[0])) ||
        !append(&out, "\n</script>")) { clear(&out); return api->null(); }
    GSValue result = api->string(out.data);
    clear(&out);
    return result;
}

static GSValue construct_page(GSValue *args, size_t argc)
{
    if (!argc || args[0].type != V_OBJECT) return api->null();
    GSValue options = args[0];
    char *title = copy_string_field(options, "title", "greenServeFE page");
    char *body = copy_string_field(options, "body", "");
    char *css = copy_string_field(options, "css", "");
    char *js = copy_string_field(options, "js", "");
    char *lang = copy_string_field(options, "lang", "en");
    if (!title || !body || !css || !js || !lang) {
        module_free(title); module_free(body); module_free(css); module_free(js); module_free(lang);
        return api->null();
    }
    CBuffer out = {0};
    int ok = append(&out, "<!doctype html>\n<html lang=\"") &&
        escape_html(&out, lang) &&
        append(&out, "\">\n<head>\n<meta charset=\"utf-8\">\n") &&
        append(&out, "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>") &&
        escape_html(&out, title) &&
        append(&out, "</title>\n<style>\n") &&
        append(&out, "body{font-family:system-ui,sans-serif;max-width:900px;margin:2rem auto;padding:0 1rem;line-height:1.5}nav a{margin-right:1rem}\n") &&
        append(&out, css) &&
        append(&out, "\n</style>\n</head>\n<body>\n") &&
        append(&out, body) &&
        append(&out, "\n<script>\n") &&
        append(&out, js) &&
        append(&out, "\n</script>\n</body>\n</html>\n");
    module_free(title); module_free(body); module_free(css); module_free(js); module_free(lang);
    if (!ok) { clear(&out); return api->null(); }
    GSValue result = api->string(out.data ? out.data : "");
    clear(&out);
    return result;
}

static GSValue construct_render(GSValue *args, size_t argc)
{
    if (argc < 2 || args[0].type != V_STRING || args[1].type != V_OBJECT)
        return api->null();
    const char *source = api->cstring(args[0]);
    CBuffer out = {0};
    const char *cursor = source;
    while (*cursor) {
        const char *start = strstr(cursor, "{{");
        if (!start) { if (!append(&out, cursor)) goto fail; break; }
        if (!append_n(&out, cursor, (size_t)(start - cursor))) goto fail;
        const char *end = strstr(start + 2, "}}");
        if (!end) { if (!append(&out, start)) goto fail; break; }
        const char *key_start = start + 2;
        while (key_start < end && isspace((unsigned char)*key_start)) key_start++;
        const char *key_end = end;
        while (key_end > key_start && isspace((unsigned char)key_end[-1])) key_end--;
        size_t n = (size_t)(key_end - key_start);
        if (n > 255) n = 255;
        char key[256]; memcpy(key, key_start, n); key[n] = 0;
        GSValue value = api->object_get(args[1], key);
        if (value.type == V_STRING) {
            if (!escape_html(&out, api->cstring(value))) { api->release(value); goto fail; }
        } else if (value.type == V_NUMBER) {
            char number[64]; snprintf(number, sizeof number, "%.15g", api->number_value(value));
            if (!append(&out, number)) { api->release(value); goto fail; }
        } else if (value.type == V_BOOL) {
            if (!append(&out, api->truthy(value) ? "true" : "false")) { api->release(value); goto fail; }
        }
        if (value.type != V_NULL) api->release(value);
        cursor = end + 2;
    }
    {
        GSValue result = api->string(out.data ? out.data : "");
        clear(&out);
        return result;
    }
fail:
    clear(&out);
    return api->null();
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api)
{
    if (!native_api || native_api->abi_version != GSFE_MODULE_ABI_VERSION)
        return (GSValue){0};
    api = native_api;
    GSValue module = api->object();
    GSValue version = api->string("1.0.1");
    api->object_set(&module, "version", version);
    api->release(version);
    GSValue fn;
#define EXPORT_FN(name, function) do { fn = api->native(function); api->object_set(&module, name, fn); api->release(fn); } while (0)
    EXPORT_FN("page", construct_page);
    EXPORT_FN("document", construct_page);
    EXPORT_FN("link", construct_link);
    EXPORT_FN("element", construct_element);
    EXPORT_FN("meta", construct_meta);
    EXPORT_FN("escape", construct_escape);
    EXPORT_FN("style", construct_style);
    EXPORT_FN("script", construct_script);
    EXPORT_FN("render", construct_render);
#undef EXPORT_FN
    return module;
}
