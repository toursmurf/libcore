#ifndef HTTP_SYNTAX_INTERNAL_H
#define HTTP_SYNTAX_INTERNAL_H

#include <stdbool.h>

/* 라이브러리 내부용. 공개 API가 아니다. */

static inline bool http_is_ctl(char c) {
    unsigned char uc = (unsigned char)c;
    return uc <= 0x1Fu || uc == 0x7Fu;
}

static inline bool http_is_token(const char* s) {
    if (!s || s[0] == '\0') return false;
    for (const unsigned char* p = (const unsigned char*)s; *p != '\0'; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            continue;
        }
        switch (c) {
            case '!': case '#': case '$': case '%': case '&':
            case '\'': case '*': case '+': case '-': case '.':
            case '^': case '_': case '`': case '|': case '~':
                continue;
            default:
                return false;
        }
    }
    return true;
}

static inline bool http_is_field_value(const char* s) {
    if (!s) return false;
    for (const char* p = s; *p != '\0'; p++) {
        if (*p != '\t' && http_is_ctl(*p)) {
            return false;
        }
    }
    return true;
}

#endif /* HTTP_SYNTAX_INTERNAL_H */
