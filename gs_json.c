#include "module.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 256

static const GSNativeAPI *api;

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} JsonBuffer;

typedef struct {
    const char *source;
    size_t position;
    size_t length;
    int failed;
} JsonParser;

static int buffer_reserve(JsonBuffer *buffer, size_t extra) {
    if (extra > SIZE_MAX - buffer->length - 1) return 0;
    size_t needed = buffer->length + extra + 1;
    if (needed <= buffer->capacity) return 1;

    size_t capacity = buffer->capacity ? buffer->capacity : 128;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }

    char *next = realloc(buffer->data, capacity);
    if (!next) return 0;
    buffer->data = next;
    buffer->capacity = capacity;
    return 1;
}

static int buffer_bytes(JsonBuffer *buffer, const char *text, size_t length) {
    if (!buffer_reserve(buffer, length)) return 0;
    if (length) memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return 1;
}

static int buffer_char(JsonBuffer *buffer, char value) {
    return buffer_bytes(buffer, &value, 1);
}

static int buffer_text(JsonBuffer *buffer, const char *text) {
    return buffer_bytes(buffer, text, strlen(text));
}

static int buffer_indent(JsonBuffer *buffer, unsigned depth, unsigned width) {
    for (unsigned i = 0; i < depth * width; i++) {
        if (!buffer_char(buffer, ' ')) return 0;
    }
    return 1;
}

static int buffer_string(JsonBuffer *buffer, const char *text) {
    static const char hex[] = "0123456789abcdef";
    if (!buffer_char(buffer, '"')) return 0;

    const unsigned char *p = (const unsigned char *)(text ? text : "");
    for (; *p; p++) {
        char escaped[6];
        switch (*p) {
            case '"': if (!buffer_text(buffer, "\\\"")) return 0; break;
            case '\\': if (!buffer_text(buffer, "\\\\")) return 0; break;
            case '\b': if (!buffer_text(buffer, "\\b")) return 0; break;
            case '\f': if (!buffer_text(buffer, "\\f")) return 0; break;
            case '\n': if (!buffer_text(buffer, "\\n")) return 0; break;
            case '\r': if (!buffer_text(buffer, "\\r")) return 0; break;
            case '\t': if (!buffer_text(buffer, "\\t")) return 0; break;
            default:
                if (*p < 0x20) {
                    escaped[0] = '\\';
                    escaped[1] = 'u';
                    escaped[2] = '0';
                    escaped[3] = '0';
                    escaped[4] = hex[*p >> 4];
                    escaped[5] = hex[*p & 15];
                    if (!buffer_bytes(buffer, escaped, sizeof escaped)) return 0;
                } else if (!buffer_char(buffer, (char)*p)) {
                    return 0;
                }
        }
    }
    return buffer_char(buffer, '"');
}

static int emit_value(JsonBuffer *buffer, GSValue value,
                      unsigned depth, unsigned indent_width) {
    if (depth > JSON_MAX_DEPTH) return 0;

    char number[64];
    switch (value.type) {
        case V_NULL:
            return buffer_text(buffer, "null");
        case V_BOOL:
            return buffer_text(buffer, value.as.boolean ? "true" : "false");
        case V_NUMBER:
            if (!isfinite(value.as.number)) return 0;
            snprintf(number, sizeof number, "%.17g", value.as.number);
            return buffer_text(buffer, number);
        case V_STRING:
            return buffer_string(buffer, value.as.string.data);
        case V_ARRAY: {
            size_t count = api->array_count(value);
            if (!buffer_char(buffer, '[')) return 0;
            for (size_t i = 0; i < count; i++) {
                if (i && !buffer_char(buffer, ',')) return 0;
                if (indent_width) {
                    if (!buffer_char(buffer, '\n') ||
                        !buffer_indent(buffer, depth + 1, indent_width)) return 0;
                }
                GSValue item = api->array_get(value, i);
                int ok = emit_value(buffer, item, depth + 1, indent_width);
                api->release(item);
                if (!ok) return 0;
            }
            if (count && indent_width) {
                if (!buffer_char(buffer, '\n') ||
                    !buffer_indent(buffer, depth, indent_width)) return 0;
            }
            return buffer_char(buffer, ']');
        }
        case V_OBJECT: {
            size_t count = api->object_count(value);
            if (!buffer_char(buffer, '{')) return 0;
            for (size_t i = 0; i < count; i++) {
                const char *key = api->object_key(value, i);
                if (i && !buffer_char(buffer, ',')) return 0;
                if (indent_width) {
                    if (!buffer_char(buffer, '\n') ||
                        !buffer_indent(buffer, depth + 1, indent_width)) return 0;
                }
                if (!key || !buffer_string(buffer, key) ||
                    !buffer_char(buffer, ':')) return 0;
                if (indent_width && !buffer_char(buffer, ' ')) return 0;
                GSValue item = api->object_get(value, key);
                int ok = emit_value(buffer, item, depth + 1, indent_width);
                api->release(item);
                if (!ok) return 0;
            }
            if (count && indent_width) {
                if (!buffer_char(buffer, '\n') ||
                    !buffer_indent(buffer, depth, indent_width)) return 0;
            }
            return buffer_char(buffer, '}');
        }
        default:
            return 0;
    }
}

static GSValue buffer_to_value(JsonBuffer *buffer) {
    if (!buffer->data) {
        buffer->data = malloc(1);
        if (!buffer->data) return api->null();
        buffer->data[0] = '\0';
    }
    GSValue result = api->string(buffer->data);
    free(buffer->data);
    buffer->data = NULL;
    return result;
}

static void skip_space(JsonParser *parser) {
    while (parser->position < parser->length) {
        char c = parser->source[parser->position];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        parser->position++;
    }
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int read_hex4(JsonParser *parser, unsigned *result) {
    if (parser->length - parser->position < 4) return 0;
    unsigned value = 0;
    for (int i = 0; i < 4; i++) {
        int digit = hex_value(parser->source[parser->position++]);
        if (digit < 0) return 0;
        value = (value << 4) | (unsigned)digit;
    }
    *result = value;
    return 1;
}

static int append_codepoint(JsonBuffer *buffer, unsigned codepoint) {
    char bytes[4];
    size_t count;

    if (codepoint == 0 || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff)) return 0;

    if (codepoint <= 0x7f) {
        bytes[0] = (char)codepoint;
        count = 1;
    } else if (codepoint <= 0x7ff) {
        bytes[0] = (char)(0xc0 | (codepoint >> 6));
        bytes[1] = (char)(0x80 | (codepoint & 0x3f));
        count = 2;
    } else if (codepoint <= 0xffff) {
        bytes[0] = (char)(0xe0 | (codepoint >> 12));
        bytes[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        bytes[2] = (char)(0x80 | (codepoint & 0x3f));
        count = 3;
    } else {
        bytes[0] = (char)(0xf0 | (codepoint >> 18));
        bytes[1] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
        bytes[2] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        bytes[3] = (char)(0x80 | (codepoint & 0x3f));
        count = 4;
    }
    return buffer_bytes(buffer, bytes, count);
}

static char *parse_string_raw(JsonParser *parser) {
    JsonBuffer output = {0};
    if (parser->position >= parser->length ||
        parser->source[parser->position++] != '"') return NULL;

    while (parser->position < parser->length) {
        unsigned char c = (unsigned char)parser->source[parser->position++];

        if (c == '"') {
            if (!output.data) {
                output.data = malloc(1);
                if (!output.data) return NULL;
                output.data[0] = '\0';
            }
            return output.data;
        }

        if (c < 0x20) goto fail;

        if (c != '\\') {
            if (!buffer_char(&output, (char)c)) goto fail;
            continue;
        }

        if (parser->position >= parser->length) goto fail;
        char escape = parser->source[parser->position++];
        switch (escape) {
            case '"': if (!buffer_char(&output, '"')) goto fail; break;
            case '\\': if (!buffer_char(&output, '\\')) goto fail; break;
            case '/': if (!buffer_char(&output, '/')) goto fail; break;
            case 'b': if (!buffer_char(&output, '\b')) goto fail; break;
            case 'f': if (!buffer_char(&output, '\f')) goto fail; break;
            case 'n': if (!buffer_char(&output, '\n')) goto fail; break;
            case 'r': if (!buffer_char(&output, '\r')) goto fail; break;
            case 't': if (!buffer_char(&output, '\t')) goto fail; break;
            case 'u': {
                unsigned first;
                if (!read_hex4(parser, &first)) goto fail;
                unsigned codepoint = first;
                if (first >= 0xd800 && first <= 0xdbff) {
                    unsigned second;
                    if (parser->length - parser->position < 6 ||
                        parser->source[parser->position] != '\\' ||
                        parser->source[parser->position + 1] != 'u') goto fail;
                    parser->position += 2;
                    if (!read_hex4(parser, &second) ||
                        second < 0xdc00 || second > 0xdfff) goto fail;
                    codepoint = 0x10000 + ((first - 0xd800) << 10) +
                                (second - 0xdc00);
                } else if (first >= 0xdc00 && first <= 0xdfff) {
                    goto fail;
                }
                if (!append_codepoint(&output, codepoint)) goto fail;
                break;
            }
            default:
                goto fail;
        }
    }

fail:
    free(output.data);
    return NULL;
}

static GSValue parse_value(JsonParser *parser, unsigned depth);

static GSValue parse_array(JsonParser *parser, unsigned depth) {
    GSValue array = api->array();
    parser->position++;
    skip_space(parser);

    if (parser->position < parser->length &&
        parser->source[parser->position] == ']') {
        parser->position++;
        return array;
    }

    for (;;) {
        GSValue item = parse_value(parser, depth + 1);
        if (parser->failed) {
            api->release(item);
            api->release(array);
            return api->null();
        }
        api->array_push(&array, item);
        api->release(item);
        skip_space(parser);

        if (parser->position >= parser->length) break;
        char c = parser->source[parser->position++];
        if (c == ']') return array;
        if (c != ',') break;
        skip_space(parser);
    }

    parser->failed = 1;
    api->release(array);
    return api->null();
}

static GSValue parse_object(JsonParser *parser, unsigned depth) {
    GSValue object = api->object();
    parser->position++;
    skip_space(parser);

    if (parser->position < parser->length &&
        parser->source[parser->position] == '}') {
        parser->position++;
        return object;
    }

    for (;;) {
        if (parser->position >= parser->length ||
            parser->source[parser->position] != '"') break;

        char *key = parse_string_raw(parser);
        if (!key) break;
        skip_space(parser);

        if (parser->position >= parser->length ||
            parser->source[parser->position++] != ':') {
            free(key);
            break;
        }

        skip_space(parser);
        GSValue item = parse_value(parser, depth + 1);
        if (parser->failed) {
            free(key);
            api->release(item);
            api->release(object);
            return api->null();
        }

        api->object_set(&object, key, item);
        free(key);
        api->release(item);
        skip_space(parser);

        if (parser->position >= parser->length) break;
        char c = parser->source[parser->position++];
        if (c == '}') return object;
        if (c != ',') break;
        skip_space(parser);
    }

    parser->failed = 1;
    api->release(object);
    return api->null();
}

static GSValue parse_number(JsonParser *parser) {
    size_t start = parser->position;

    if (parser->source[parser->position] == '-') parser->position++;
    if (parser->position >= parser->length) goto invalid;

    if (parser->source[parser->position] == '0') {
        parser->position++;
        if (parser->position < parser->length &&
            isdigit((unsigned char)parser->source[parser->position])) goto invalid;
    } else {
        if (parser->source[parser->position] < '1' ||
            parser->source[parser->position] > '9') goto invalid;
        while (parser->position < parser->length &&
               isdigit((unsigned char)parser->source[parser->position]))
            parser->position++;
    }

    if (parser->position < parser->length &&
        parser->source[parser->position] == '.') {
        parser->position++;
        size_t fraction_start = parser->position;
        while (parser->position < parser->length &&
               isdigit((unsigned char)parser->source[parser->position]))
            parser->position++;
        if (fraction_start == parser->position) goto invalid;
    }

    if (parser->position < parser->length &&
        (parser->source[parser->position] == 'e' ||
         parser->source[parser->position] == 'E')) {
        parser->position++;
        if (parser->position < parser->length &&
            (parser->source[parser->position] == '+' ||
             parser->source[parser->position] == '-'))
            parser->position++;
        size_t exponent_start = parser->position;
        while (parser->position < parser->length &&
               isdigit((unsigned char)parser->source[parser->position]))
            parser->position++;
        if (exponent_start == parser->position) goto invalid;
    }

    {
        size_t length = parser->position - start;
        char *text = malloc(length + 1);
        if (!text) goto invalid;
        memcpy(text, parser->source + start, length);
        text[length] = '\0';
        errno = 0;
        char *end = NULL;
        double value = strtod(text, &end);
        int valid = end && *end == '\0' && errno != ERANGE && isfinite(value);
        free(text);
        if (!valid) goto invalid;
        return api->number(value);
    }

invalid:
    parser->failed = 1;
    return api->null();
}

static GSValue parse_value(JsonParser *parser, unsigned depth) {
    if (depth > JSON_MAX_DEPTH) {
        parser->failed = 1;
        return api->null();
    }

    skip_space(parser);
    if (parser->position >= parser->length) {
        parser->failed = 1;
        return api->null();
    }

    char c = parser->source[parser->position];
    if (c == '"') {
        char *text = parse_string_raw(parser);
        if (!text) {
            parser->failed = 1;
            return api->null();
        }
        GSValue value = api->string(text);
        free(text);
        return value;
    }
    if (c == '[') return parse_array(parser, depth);
    if (c == '{') return parse_object(parser, depth);
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number(parser);

    if (parser->length - parser->position >= 4 &&
        memcmp(parser->source + parser->position, "true", 4) == 0) {
        parser->position += 4;
        return api->boolean(1);
    }
    if (parser->length - parser->position >= 5 &&
        memcmp(parser->source + parser->position, "false", 5) == 0) {
        parser->position += 5;
        return api->boolean(0);
    }
    if (parser->length - parser->position >= 4 &&
        memcmp(parser->source + parser->position, "null", 4) == 0) {
        parser->position += 4;
        return api->null();
    }

    parser->failed = 1;
    return api->null();
}

static int parse_document(const char *source, GSValue *result) {
    if (!source || !result) return 0;
    JsonParser parser = {source, 0, strlen(source), 0};
    GSValue value = parse_value(&parser, 0);
    skip_space(&parser);

    if (parser.failed || parser.position != parser.length) {
        api->release(value);
        return 0;
    }

    *result = value;
    return 1;
}

static GSValue json_parse(GSValue *arguments, size_t count) {
    if (count < 1) return api->null();
    const char *source = api->cstring(arguments[0]);
    GSValue result = api->null();
    if (!source || !parse_document(source, &result)) return api->null();
    return result;
}

static GSValue json_valid(GSValue *arguments, size_t count) {
    if (count < 1) return api->boolean(0);
    const char *source = api->cstring(arguments[0]);
    if (!source) return api->boolean(0);
    GSValue parsed = api->null();
    int valid = parse_document(source, &parsed);
    if (valid) api->release(parsed);
    return api->boolean(valid);
}

static GSValue json_stringify(GSValue *arguments, size_t count) {
    if (count < 1) return api->null();
    JsonBuffer buffer = {0};
    if (!emit_value(&buffer, arguments[0], 0, 0)) {
        free(buffer.data);
        return api->null();
    }
    return buffer_to_value(&buffer);
}

static GSValue json_pretty(GSValue *arguments, size_t count) {
    if (count < 1) return api->null();
    unsigned width = 2;
    if (count > 1 && arguments[1].type == V_NUMBER) {
        double requested = arguments[1].as.number;
        if (!isfinite(requested) || requested < 0 || requested > 8)
            return api->null();
        width = (unsigned)requested;
    }

    JsonBuffer buffer = {0};
    if (!emit_value(&buffer, arguments[0], 0, width)) {
        free(buffer.data);
        return api->null();
    }
    return buffer_to_value(&buffer);
}

static GSValue json_minify(GSValue *arguments, size_t count) {
    if (count < 1) return api->null();
    const char *source = api->cstring(arguments[0]);
    GSValue parsed = api->null();
    if (!source || !parse_document(source, &parsed)) return api->null();

    JsonBuffer buffer = {0};
    int ok = emit_value(&buffer, parsed, 0, 0);
    api->release(parsed);
    if (!ok) {
        free(buffer.data);
        return api->null();
    }
    return buffer_to_value(&buffer);
}

static GSValue json_type(GSValue *arguments, size_t count) {
    if (count < 1) return api->null();
    switch (arguments[0].type) {
        case V_NULL: return api->string("null");
        case V_BOOL: return api->string("boolean");
        case V_NUMBER: return api->string("number");
        case V_STRING: return api->string("string");
        case V_ARRAY: return api->string("array");
        case V_OBJECT: return api->string("object");
        default: return api->string("unsupported");
    }
}

static GSValue json_get(GSValue *arguments, size_t count) {
    if (count < 2) return api->null();

    GSValue target = arguments[0];
    if (target.type == V_OBJECT) {
        const char *key = api->cstring(arguments[1]);
        return key ? api->object_get(target, key) : api->null();
    }
    if (target.type == V_ARRAY && arguments[1].type == V_NUMBER) {
        double number = arguments[1].as.number;
        if (number < 0 || number > (double)SIZE_MAX ||
            (double)(size_t)number != number) return api->null();
        return api->array_get(target, (size_t)number);
    }
    return api->null();
}

static GSValue json_has(GSValue *arguments, size_t count) {
    if (count < 2 || arguments[0].type != V_OBJECT)
        return api->boolean(0);
    const char *key = api->cstring(arguments[1]);
    if (!key) return api->boolean(0);

    for (size_t i = 0; i < api->object_count(arguments[0]); i++) {
        const char *candidate = api->object_key(arguments[0], i);
        if (candidate && strcmp(candidate, key) == 0)
            return api->boolean(1);
    }
    return api->boolean(0);
}

static GSValue json_keys(GSValue *arguments, size_t count) {
    if (count < 1 || arguments[0].type != V_OBJECT) return api->null();
    GSValue keys = api->array();
    for (size_t i = 0; i < api->object_count(arguments[0]); i++) {
        const char *key = api->object_key(arguments[0], i);
        GSValue item = api->string(key ? key : "");
        api->array_push(&keys, item);
        api->release(item);
    }
    return keys;
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    api = native_api;
    GSValue module = api->object();

    api->object_set(&module, "parse", api->native(json_parse));
    api->object_set(&module, "valid", api->native(json_valid));
    api->object_set(&module, "stringify", api->native(json_stringify));
    api->object_set(&module, "pretty", api->native(json_pretty));
    api->object_set(&module, "minify", api->native(json_minify));
    api->object_set(&module, "type", api->native(json_type));
    api->object_set(&module, "get", api->native(json_get));
    api->object_set(&module, "has", api->native(json_has));
    api->object_set(&module, "keys", api->native(json_keys));

    return module;
}
