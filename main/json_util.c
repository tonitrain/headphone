#include "json_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *json_escape(const char *s)
{
    if (s == NULL) {
        s = "";
    }

    size_t n = strlen(s);
    char *out = malloc(n * 6 + 1);
    if (out == NULL) {
        return NULL;
    }

    char *p = out;
    for (const unsigned char *q = (const unsigned char *)s; *q != '\0'; q++) {
        switch (*q) {
        case '"':  *p++ = '\\'; *p++ = '"';  break;
        case '\\': *p++ = '\\'; *p++ = '\\'; break;
        case '\n': *p++ = '\\'; *p++ = 'n';  break;
        case '\r': *p++ = '\\'; *p++ = 'r';  break;
        case '\t': *p++ = '\\'; *p++ = 't';  break;
        case '\b': *p++ = '\\'; *p++ = 'b';  break;
        case '\f': *p++ = '\\'; *p++ = 'f';  break;
        default:
            if (*q < 0x20) {
                p += sprintf(p, "\\u%04x", *q);
            } else {
                *p++ = (char)*q;
            }
            break;
        }
    }
    *p = '\0';
    return out;
}

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}

/* p points at the opening quote; returns the byte after the closing quote. */
static const char *skip_string(const char *p)
{
    p++;
    while (*p) {
        if (*p == '\\') {
            if (p[1] == '\0') {
                return p + 1;
            }
            p += 2;
            continue;
        }
        if (*p == '"') {
            return p + 1;
        }
        p++;
    }
    return p;
}

/* Returns the byte after the complete value starting at p. */
static const char *skip_value(const char *p)
{
    p = skip_ws(p);

    if (*p == '"') {
        return skip_string(p);
    }

    if (*p == '{' || *p == '[') {
        char open = *p;
        char close = (open == '{') ? '}' : ']';
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = skip_string(p);
                continue;
            }
            if (*p == open) {
                depth++;
            } else if (*p == close) {
                depth--;
                if (depth == 0) {
                    return p + 1;
                }
            }
            p++;
        }
        return p;
    }

    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
        p++;
    }
    return p;
}

const char *json_find_key(const char *obj, const char *key)
{
    if (obj == NULL || key == NULL) {
        return NULL;
    }

    const char *p = skip_ws(obj);
    if (*p != '{') {
        return NULL;
    }
    p++;

    size_t key_len = strlen(key);

    for (;;) {
        p = skip_ws(p);
        if (*p == '}' || *p == '\0') {
            return NULL;
        }
        if (*p != '"') {
            return NULL;
        }

        const char *name = p + 1;
        p = skip_string(p);
        if (*p == '\0') {
            return NULL;
        }
        size_t name_len = (size_t)((p - 1) - name);
        bool match = (name_len == key_len) && (memcmp(name, key, key_len) == 0);

        p = skip_ws(p);
        if (*p != ':') {
            return NULL;
        }
        p = skip_ws(p + 1);

        if (match) {
            return p;
        }

        p = skip_value(p);
        p = skip_ws(p);
        if (*p == ',') {
            p++;
            continue;
        }
        return NULL;
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static unsigned read_hex4(const char *p)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_value(p[i]);
        if (h < 0) {
            return 0xFFFFFFFFu;
        }
        v = (v << 4) | (unsigned)h;
    }
    return v;
}

static size_t emit_utf8(char *out, size_t room, unsigned cp)
{
    unsigned char tmp[4];
    size_t len;

    if (cp < 0x80) {
        tmp[0] = (unsigned char)cp;
        len = 1;
    } else if (cp < 0x800) {
        tmp[0] = (unsigned char)(0xC0 | (cp >> 6));
        tmp[1] = (unsigned char)(0x80 | (cp & 0x3F));
        len = 2;
    } else if (cp < 0x10000) {
        tmp[0] = (unsigned char)(0xE0 | (cp >> 12));
        tmp[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (unsigned char)(0x80 | (cp & 0x3F));
        len = 3;
    } else {
        tmp[0] = (unsigned char)(0xF0 | (cp >> 18));
        tmp[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (unsigned char)(0x80 | (cp & 0x3F));
        len = 4;
    }

    if (len > room) {
        return 0;
    }
    memcpy(out, tmp, len);
    return len;
}

bool json_decode_string(const char *p, char *out, size_t out_len, size_t *written)
{
    if (p == NULL || out == NULL || out_len == 0) {
        return false;
    }

    p = skip_ws(p);
    if (*p != '"') {
        return false;
    }
    p++;

    size_t n = 0;

    while (*p && *p != '"') {
        if (*p != '\\') {
            if (n + 1 < out_len) {
                out[n++] = *p;
            }
            p++;
            continue;
        }

        p++; /* consume backslash */
        char esc = *p;

        if (esc == 'u') {
            p++;
            unsigned cp = read_hex4(p);
            if (cp == 0xFFFFFFFFu) {
                break;
            }
            p += 4;

            /* Combine a UTF-16 surrogate pair. */
            if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                unsigned lo = read_hex4(p + 2);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    p += 6;
                }
            }

            n += emit_utf8(out + n, out_len - 1 - n, cp);
            continue;
        }

        char c;
        switch (esc) {
        case 'n':  c = '\n'; break;
        case 't':  c = '\t'; break;
        case 'r':  c = '\r'; break;
        case 'b':  c = '\b'; break;
        case 'f':  c = '\f'; break;
        case '"':  c = '"';  break;
        case '\\': c = '\\'; break;
        case '/':  c = '/';  break;
        case '\0':
            /* Truncated input. */
            out[n] = '\0';
            if (written) *written = n;
            return true;
        default:   c = esc; break;
        }
        p++;

        if (n + 1 < out_len) {
            out[n++] = c;
        }
    }

    out[n] = '\0';
    if (written) {
        *written = n;
    }
    return true;
}

bool json_get_int(const char *p, long *out)
{
    if (p == NULL) {
        return false;
    }
    p = skip_ws(p);

    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    if (out) {
        *out = v;
    }
    return true;
}
