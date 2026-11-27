#include "ps5dl.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

size_t json_escape(const char *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return 0;
    if (!src) { dst[0] = '\0'; return 0; }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 7 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
            case '"':  dst[j++] = '\\'; dst[j++] = '"';  break;
            case '\\': dst[j++] = '\\'; dst[j++] = '\\'; break;
            case '\b': dst[j++] = '\\'; dst[j++] = 'b';  break;
            case '\f': dst[j++] = '\\'; dst[j++] = 'f';  break;
            case '\n': dst[j++] = '\\'; dst[j++] = 'n';  break;
            case '\r': dst[j++] = '\\'; dst[j++] = 'r';  break;
            case '\t': dst[j++] = '\\'; dst[j++] = 't';  break;
            default:
                if (c < 0x20) {
                    j += (size_t)snprintf(dst + j, dst_size - j, "\\u%04x", c);
                } else {
                    dst[j++] = (char)c;
                }
                break;
        }
    }
    dst[j] = '\0';
    return j;
}

/* Locate "key" : value at top-level or anywhere inside a flat JSON object */
static const char *find_json_value(const char *json, const char *key) {
    if (!json || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = json;
    int depth = 0;
    while (*p) {
        if (*p == '{') { depth++; p++; continue; }
        if (*p == '}') { if (depth > 0) depth--; p++; continue; }
        if (*p == '"') {
            p++;
            const char *start = p;
            while (*p && !(*p == '"' && *(p - 1) != '\\')) p++;
            size_t len = (size_t)(p - start);
            if (*p == '"') p++;
            const char *after = p;
            while (*after && isspace((unsigned char)*after)) after++;
            if (depth == 1 && *after == ':' && len == klen && strncmp(start, key, klen) == 0) {
                after++;
                while (*after && isspace((unsigned char)*after)) after++;
                return after;
            }
            continue;
        }
        p++;
    }
    return NULL;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int json_get_string(const char *json, const char *key, char *out, size_t out_size) {
    if (!out || out_size == 0) return -1;
    out[0] = '\0';
    const char *v = find_json_value(json, key);
    if (!v || *v != '"') return -1;
    v++;
    size_t j = 0;
    while (*v && *v != '"' && j + 4 < out_size) {
        if (*v == '\\' && *(v + 1)) {
            v++;
            switch (*v) {
                case '"':  out[j++] = '"';  break;
                case '\\': out[j++] = '\\'; break;
                case '/':  out[j++] = '/';  break;
                case 'b':  out[j++] = '\b'; break;
                case 'f':  out[j++] = '\f'; break;
                case 'n':  out[j++] = '\n'; break;
                case 'r':  out[j++] = '\r'; break;
                case 't':  out[j++] = '\t'; break;
                case 'u': {
                    int h0 = v[1] ? hex_val(v[1]) : -1;
                    int h1 = v[2] ? hex_val(v[2]) : -1;
                    int h2 = v[3] ? hex_val(v[3]) : -1;
                    int h3 = v[4] ? hex_val(v[4]) : -1;
                    if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                        unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                        v += 4;
                        if (cp < 0x80) {
                            out[j++] = (char)cp;
                        } else if (cp < 0x800) {
                            out[j++] = (char)(0xC0 | (cp >> 6));
                            out[j++] = (char)(0x80 | (cp & 0x3F));
                        } else {
                            out[j++] = (char)(0xE0 | (cp >> 12));
                            out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[j++] = (char)(0x80 | (cp & 0x3F));
                        }
                    }
                    break;
                }
                default:
                    out[j++] = *v;
                    break;
            }
            v++;
        } else {
            out[j++] = *v++;
        }
    }
    out[j] = '\0';
    return 0;
}

int json_get_int(const char *json, const char *key, int *out) {
    if (!out) return -1;
    const char *v = find_json_value(json, key);
    if (!v) return -1;
    char *end = NULL;
    long val = strtol(v, &end, 10);
    if (end == v) return -1;
    *out = (int)val;
    return 0;
}

int json_get_bool(const char *json, const char *key, int *out) {
    if (!out) return -1;
    const char *v = find_json_value(json, key);
    if (!v) return -1;
    if (strncmp(v, "true", 4) == 0) { *out = 1; return 0; }
    if (strncmp(v, "false", 5) == 0) { *out = 0; return 0; }
    if (*v == '1') { *out = 1; return 0; }
    if (*v == '0') { *out = 0; return 0; }
    return -1;
}

void url_decode(const char *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_size; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            dst[j++] = ' ';
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
}

void sanitize_filename(const char *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return;
    dst[0] = '\0';
    if (!src) return;

    /* skip leading spaces/dots/slashes */
    while (*src && (*src == ' ' || *src == '/' || *src == '\\')) src++;

    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_size && j < 200; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' ||
            c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|') {
            dst[j++] = '_';
        } else {
            dst[j++] = (char)c;
        }
    }
    while (j > 0 && (dst[j - 1] == ' ' || dst[j - 1] == '.')) j--;
    dst[j] = '\0';

    /* Prevent . or .. */
    if (dst[0] == '\0' || strcmp(dst, ".") == 0 || strcmp(dst, "..") == 0) {
        snprintf(dst, dst_size, "download_%ld.bin", (long)time(NULL));
    }
}

int is_allowed_dir(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (strstr(path, "..") != NULL) return 0;
#ifdef PS5_BUILD
    if (strcmp(path, "/data/homebrew") == 0 || strncmp(path, "/data/homebrew/", 15) == 0) return 1;
    if (strcmp(path, "/data/ps5dl") == 0 || strncmp(path, "/data/ps5dl/", 12) == 0) return 1;
    if (strcmp(path, "/data") == 0 || strncmp(path, "/data/", 6) == 0) return 1;
    if (strncmp(path, "/mnt/usb", 8) == 0) return 1;
    if (strncmp(path, "/mnt/ext", 8) == 0) return 1;
    return 0;
#else
    /* On macOS host test builds allow our test directory or default dest */
    if (strncmp(path, g_default_dest, strlen(g_default_dest)) == 0) return 1;
    if (strncmp(path, "/tmp/", 5) == 0) return 1;
    return 0;
#endif
}

int is_allowed_file_path(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (strstr(path, "..") != NULL) return 0;
    size_t len = strlen(path);
    if (len < 2 || path[len - 1] == '/') return 0;
#ifdef PS5_BUILD
    /* Only allow deleting inside /data/homebrew/ or /mnt/usb* or /mnt/ext* */
    if (strncmp(path, "/data/homebrew/", 15) == 0 && len > 15) return 1;
    if (strncmp(path, "/mnt/usb", 8) == 0 && strchr(path + 8, '/') != NULL) return 1;
    if (strncmp(path, "/mnt/ext", 8) == 0 && strchr(path + 8, '/') != NULL) return 1;
    return 0;
#else
    if (strncmp(path, g_default_dest, strlen(g_default_dest)) == 0 && len > strlen(g_default_dest) + 1) return 1;
    if (strncmp(path, "/tmp/", 5) == 0 && len > 5) return 1;
    return 0;
#endif
}

int ensure_dir_recursive(const char *path) {
    if (!path || !path[0]) return -1;
    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
                /* keep going if parent exists or is read-only mount root like /mnt */
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
        struct stat st;
        if (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
        return -1;
    }
    return 0;
}
