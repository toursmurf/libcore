#include "http_request_builder.h"
#include "string_obj.h"
#include "arraylist.h"
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* 경로의 ".", "..", 중복 '/'와 끝 '/'를 제자리에서 정리한다.
 * '/'로 시작하면 결과도 '/'로 시작하고, 아니면 붙이지 않는다. 결과는 입력보다 길어지지 않는다.
 * 더 올라갈 곳이 없는 ".."은 버린다. 문자열만 정리하며 파일 접근 권한을 검사하지 않는다. */
void normalize_path(char* path) {
    if (!path || path[0] == '\0') return;
    char *input = strdup(path);
    if (!input) return; /*  NULL 방어막 */

    ArrayList* stack = new_ArrayList(16);
    if (!stack) {
      free(input);
      return;
    }

    char *saveptr;
    char *token = strtok_r(input, "/", &saveptr);

    while (token) {
        if (strcmp(token, ".") == 0) {
            /* Do nothing */
        } else if (strcmp(token, "..") == 0) {
            if (stack->getSize(stack) > 0) {
                stack->remove(stack, stack->getSize(stack) - 1);
            }
        } else {
            String* token_str = new_String(token);
            if (token_str) {
                stack->add(stack, (Object*)token_str);
                RELEASE((Object*)token_str);
            }
        }
        token = strtok_r(NULL, "/", &saveptr);
    }

    char* p = path;
    if (*p == '/') p++;
    for (int i = 0; i < stack->getSize(stack); i++) {
        String* s = (String*)stack->get(stack, i);
        size_t slen = s->length_f(s);
        memcpy(p, s->c_str(s), slen);
        p += slen;
        if (i < stack->getSize(stack) - 1) *p++ = '/';
    }
    *p = '\0';
    RELEASE((Object*)stack);
    free(input);
}

char* url_encode(const char* str) {
    if (!str) return strdup("");
    char* buf = (char*)malloc(strlen(str) * 3 + 1);
    if (!buf) return NULL; /*  NULL 방어막 완비! */

    char* p = buf;
    while (*str) {
        if ((*str >= 'a' && *str <= 'z') || (*str >= 'A' && *str <= 'Z') ||
            (*str >= '0' && *str <= '9') || strchr("-_.~", *str)) *p++ = *str;
        else {
            snprintf(p, 4, "%%%02X", (unsigned char)*str);
            p += 3;
        }
        str++;
    }
    *p = '\0';
    return buf;
}

char* json_escape(const char* str) {
    if (!str) return strdup("");
    char* buf = (char*)malloc(strlen(str) * 6 + 1);
    if (!buf) return NULL; /*  NULL 방어막 완비! */

    char* p = buf;
    while (*str) {
        switch (*str) {
            case '\"': *p++ = '\\'; *p++ = '\"'; break;
            case '\\': *p++ = '\\'; *p++ = '\\'; break;
            case '\b': *p++ = '\\'; *p++ = 'b'; break;
            case '\f': *p++ = '\\'; *p++ = 'f'; break;
            case '\n': *p++ = '\\'; *p++ = 'n'; break;
            case '\r': *p++ = '\\'; *p++ = 'r'; break;
            case '\t': *p++ = '\\'; *p++ = 't'; break;
            default:
                if ((unsigned char)*str < 0x20) {
                    snprintf(p, 7, "\\u%04x", (unsigned char)*str);
                    p += 6;
                } else {
                    *p++ = *str;
                }
                break;
        }
        str++;
    }
    *p = '\0';
    return buf;
}

/* 줄바꿈이 든 이름은 헤더를 깨뜨리므로 고치지 않고 NULL로 거부한다. */
char* multipart_filename_escape(const char* str) {
    if (!str) return strdup("");
    if (strpbrk(str, "\r\n")) return NULL;
    char* buf = (char*)malloc(strlen(str) * 2 + 1);
    if (!buf) return NULL; /*  NULL 방어막 완비! */

    char* p = buf;
    while (*str) {
        if (*str == '\"' || *str == '\\') {
            *p++ = '\\'; *p++ = *str;
        } else { *p++ = *str; }
        str++;
    }
    *p = '\0';
    return buf;
}

static bool append_checked(String* s, const char* piece, size_t* expected_len) {
    size_t plen = strlen(piece);
    if (plen > (size_t)INT_MAX - *expected_len) return false;
    s->append(s, piece);
    *expected_len += plen;
    return (size_t)s->length_f(s) == *expected_len;
}

static char* build_map_body(HashMap* data, size_t* out_len, bool is_json) {
    if (out_len) *out_len = 0;
    if (!data || (!is_json && data->getSize(data) == 0)) return NULL;

    String* s = new_String(is_json ? "{" : "");
    if (!s) {
        errno = ENOMEM;
        return NULL;
    }
    size_t expected_len = is_json ? 1 : 0;

    ArrayList* keys = data->keys(data);
    if (!keys || keys->getSize(keys) != data->getSize(data)) {
        if (keys) RELEASE((Object*)keys);
        RELEASE((Object*)s);
        errno = ENOMEM;
        return NULL;
    }

    size_t count = 0;
    int key_count = keys->getSize(keys);
    for (int i = 0; i < key_count; i++) {
        String* k = (String*)keys->get(keys, i);
        const char* ks = (k && k->c_str) ? k->c_str(k) : NULL;
        String* v = ks ? (String*)data->get(data, ks) : NULL;
        const char* vs = (v && v->c_str) ? v->c_str(v) : NULL;
        if (!ks || !vs) continue;

        if (count > 0 && !append_checked(s, is_json ? "," : "&", &expected_len)) {
            RELEASE((Object*)keys);
            RELEASE((Object*)s);
            errno = ENOMEM;
            return NULL;
        }

        char* ek = is_json ? json_escape(ks) : url_encode(ks);
        char* ev = ek ? (is_json ? json_escape(vs) : url_encode(vs)) : NULL;
        bool ok = ek && ev;
        if (ok) {
            if (is_json) {
                ok = append_checked(s, "\"", &expected_len) &&
                     append_checked(s, ek, &expected_len) &&
                     append_checked(s, "\":\"", &expected_len) &&
                     append_checked(s, ev, &expected_len) &&
                     append_checked(s, "\"", &expected_len);
            } else {
                ok = append_checked(s, ek, &expected_len) &&
                     append_checked(s, "=", &expected_len) &&
                     append_checked(s, ev, &expected_len);
            }
        }
        free(ek);
        free(ev);
        if (!ok) {
            RELEASE((Object*)keys);
            RELEASE((Object*)s);
            errno = ENOMEM;
            return NULL;
        }
        count++;
    }
    RELEASE((Object*)keys);

    if (is_json && !append_checked(s, "}", &expected_len)) {
        RELEASE((Object*)s);
        errno = ENOMEM;
        return NULL;
    }

    char* res = strdup(s->c_str(s));
    RELEASE((Object*)s);
    if (!res) {
        errno = ENOMEM;
        return NULL;
    }
    if (out_len) *out_len = expected_len;
    return res;
}

char* build_form_body(HashMap* data, size_t* out_len) {
    return build_map_body(data, out_len, false);
}

char* build_json_body(HashMap* data, size_t* out_len) {
    return build_map_body(data, out_len, true);
}