#include "http_client.h"
#include "http_transport_internal.h"
#include "http_syntax_internal.h"
#include "http_request_builder.h"
#include "multipart_writer.h"
#include "http_response_parser.h"
#include "arraylist.h"
#include "string_obj.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <ctype.h>
#include <errno.h>
#include <arpa/inet.h>

/* [2B-2B V4] Expect-100 클라이언트 헤더 소비 루프 리소스 상한 */
#define HTTP_EXPECT_MAX_HEADER_COUNT ((size_t)100)
#define HTTP_EXPECT_MAX_HEADER_BYTES ((size_t)64 * 1024)
#define HTTP_MAX_INFORMATIONAL ((size_t)10)

/* [2B-2B V4] 동일한 정책(100 fields / 64KiB)으로 헤더 블록을 소비하는 Helper */
static bool recv_expect_header_block(HttpTransport* transport, char* line_buf, size_t line_size) {
    size_t header_count = 0;
    size_t header_bytes = 0;

    for (;;) {
        int ret = HttpTransport_recv_line(transport, line_buf, (int)line_size);

        /* [HTTP-2B-2D] 임시 보수 가드(ret >= line_size - 1) 제거 -> recv_line 캘리 계약에 위임 */
        if (ret <= 0) {
            return false;
        }

        if (strlen(line_buf) == 0) {
            break;
        }

        if (header_count >= HTTP_EXPECT_MAX_HEADER_COUNT) {
            return false;
        }
        header_count++;

        if ((size_t)ret > HTTP_EXPECT_MAX_HEADER_BYTES - header_bytes) {
            return false;
        }
        header_bytes += (size_t)ret;
    }
    return true;
}

/* =========================================================
 *  ARC 객체 파괴자
 * ========================================================= */
static void HttpMultipartFile_finalize(Object* obj) {
    HttpMultipartFile* self = (HttpMultipartFile*)obj;
    if (self->filename) RELEASE((Object*)self->filename);
    if (self->content_type) RELEASE((Object*)self->content_type);
    if (self->data) free(self->data);
}
static const Class _HttpMultipartFile_Class = {
	.name = "HttpMultipartFile",
	.size = sizeof(HttpMultipartFile),
	.finalize = HttpMultipartFile_finalize
};

HttpMultipartFile* new_HttpMultipartFile(const char* filename, const char* content_type, const void* data, size_t size) {
    HttpMultipartFile* self = (HttpMultipartFile*)calloc(1, sizeof(HttpMultipartFile));
    if (!self) return NULL;
    Object_Init((Object*)self, &_HttpMultipartFile_Class);

    self->filename = new_String(filename ? filename : "unknown.bin");
    if (!self->filename) { RELEASE((Object*)self); return NULL; }

    if (content_type) {
        self->content_type = new_String(content_type);
        if (!self->content_type) { RELEASE((Object*)self); return NULL; }
    }
    self->size = size;

    if (data) {
        self->data = size > 0 ? malloc(size) : calloc(1, 1);
        if (!self->data) {
            RELEASE((Object*)self);
            return NULL;
        }
        if (size > 0) memcpy(self->data, data, size);
    }
    return self;
}

static void HttpCookie_finalize(Object* obj) {
    HttpCookie* self = (HttpCookie*)obj;
    if (self->name) free(self->name);
    if (self->value) free(self->value);
    if (self->domain) free(self->domain);
    if (self->path) free(self->path);
}
static const Class _HttpCookie_Class = { .name = "HttpCookie", .size = sizeof(HttpCookie), .finalize = HttpCookie_finalize };

static char* trim_cookie_part(char* s) {
    while (isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

HttpCookie* new_HttpCookie(const char* raw_str) {
    if (!http_is_field_value(raw_str)) return NULL;
    HttpCookie* cookie = (HttpCookie*)calloc(1, sizeof(HttpCookie));
    if (!cookie) return NULL;
    Object_Init((Object*)cookie, &_HttpCookie_Class);

    char* copy = strdup(raw_str);
    if (!copy) { RELEASE((Object*)cookie); return NULL; }

    char* p = copy;
    int is_first = 1;

    for (;;) {
        char* semi = strchr(p, ';');
        if (semi) *semi = '\0';

        char* eq = strchr(p, '=');
        if (is_first) {
            is_first = 0;
            if (!eq) {
                free(copy);
                RELEASE((Object*)cookie);
                return NULL;
            }
            *eq = '\0';
            char* name = trim_cookie_part(p);
            char* val = trim_cookie_part(eq + 1);
            if (name[0] == '\0') {
                free(copy);
                RELEASE((Object*)cookie);
                return NULL;
            }
            cookie->name = strdup(name);
            cookie->value = strdup(val);
            if (!cookie->name || !cookie->value) {
                free(copy);
                RELEASE((Object*)cookie);
                return NULL;
            }
        } else if (eq) {
            *eq = '\0';
            char* k = trim_cookie_part(p);
            char* v = trim_cookie_part(eq + 1);
            if (strcasecmp(k, "Path") == 0) {
                free(cookie->path);
                cookie->path = strdup(v);
                if (!cookie->path) {
                    free(copy);
                    RELEASE((Object*)cookie);
                    return NULL;
                }
            } else if (strcasecmp(k, "Domain") == 0) {
                free(cookie->domain);
                cookie->domain = strdup(v);
                if (!cookie->domain) {
                    free(copy);
                    RELEASE((Object*)cookie);
                    return NULL;
                }
            } else if (strcasecmp(k, "Secure") == 0) {
                cookie->secure = true;
            } else if (strcasecmp(k, "HttpOnly") == 0) {
                cookie->http_only = true;
            }
        } else {
            char* k = trim_cookie_part(p);
            if (strcasecmp(k, "Secure") == 0) {
                cookie->secure = true;
            } else if (strcasecmp(k, "HttpOnly") == 0) {
                cookie->http_only = true;
            }
        }

        if (!semi) break;
        p = semi + 1;
    }

    free(copy);
    return cookie;
}

static void HttpClientResponse_finalize(Object* obj) {
    HttpClientResponse* self = (HttpClientResponse*)obj;
    if (self->headers) RELEASE((Object*)self->headers);
    if (self->cookies) RELEASE((Object*)self->cookies);
    if (self->body) free(self->body);
}
static const Class _HttpClientResponse_Class = { .name = "HttpClientResponse", .size = sizeof(HttpClientResponse), .finalize = HttpClientResponse_finalize };

HttpClientResponse* new_HttpClientResponse(void) {
    HttpClientResponse* self = (HttpClientResponse*)calloc(1, sizeof(HttpClientResponse));
    if (!self) return NULL;
    Object_Init((Object*)self, &_HttpClientResponse_Class);
    self->headers = new_HashMap(16);
    self->cookies = new_ArrayList(4);
    if (!self->headers || !self->cookies) { RELEASE((Object*)self); return NULL; }
    return self;
}

static void HttpClient_finalize(Object* obj) {
    HttpClient* self = (HttpClient*)obj;
    if (self->default_headers) RELEASE((Object*)self->default_headers);
    if (self->cookie_jar) RELEASE((Object*)self->cookie_jar);
}
static const Class _HttpClient_Class = { .name = "HttpClient", .size = sizeof(HttpClient), .finalize = HttpClient_finalize };

typedef struct {
    const char* name;
    const char* found;
    const char* self_key;
} PickRemoveHeaderCiCtx;

static bool pick_remove_header_ci_cb(const char* key, Object* value, void* ctx) {
    PickRemoveHeaderCiCtx* fc = (PickRemoveHeaderCiCtx*)ctx;
    if (!key || strcasecmp(key, fc->name) != 0) return true;
    String* sv = (String*)value;
    bool aliases_val = sv && ((Object*)sv)->type == &stringClass &&
                       atomic_load(&((Object*)sv)->ref_count) <= 1 &&
                       sv->value && sv->length >= 0 &&
                       (uintptr_t)fc->name >= (uintptr_t)sv->value &&
                       (uintptr_t)fc->name <= (uintptr_t)sv->value + (size_t)sv->length;
    if (key == fc->name || aliases_val) {
        fc->self_key = key;
        return true;
    }
    fc->found = key;
    return false;
}

static void remove_header_ci(HashMap* headers, const char* name) {
    if (!headers || !name) return;
    int saved_errno = errno;
    for (;;) {
        PickRemoveHeaderCiCtx fc = { .name = name, .found = NULL, .self_key = NULL };
        headers->iterate(headers, pick_remove_header_ci_cb, &fc);
        if (fc.found) {
            headers->remove(headers, fc.found);
        } else {
            if (fc.self_key) headers->remove(headers, fc.self_key);
            break;
        }
    }
    errno = saved_errno;
}

static void impl_setHeader(HttpClient* self, const char* key, const char* value) {
    if (!self || !self->default_headers) return;
    if (!http_is_token(key)) {
        errno = EINVAL;
        return;
    }
    if (!value) {
        remove_header_ci(self->default_headers, key);
        return;
    }
    if (!http_is_field_value(value)) {
        remove_header_ci(self->default_headers, key);
        errno = EINVAL;
        return;
    }
    int saved_errno = errno;
    char* key_copy = strdup(key);
    String* v = key_copy ? new_String(value) : NULL;
    remove_header_ci(self->default_headers, key_copy ? key_copy : key);
    if (!key_copy || !v) {
        free(key_copy);
        if (v) RELEASE((Object*)v);
        errno = ENOMEM;
        return;
    }
    self->default_headers->put(self->default_headers, key_copy, (Object*)v);
    RELEASE((Object*)v);
    bool stored = self->default_headers->hasKey(self->default_headers, key_copy);
    free(key_copy);
    errno = stored ? saved_errno : ENOMEM;
}
static void impl_setBearerToken(HttpClient* self, const char* token) {
    if (!self) return;
    if (!token) {
        self->setHeader(self, "Authorization", NULL);
        return;
    }
    if (token[0] == '\0') {
        self->setHeader(self, "Authorization", NULL);
        errno = EINVAL;
        return;
    }
    size_t tlen = strlen(token);
    if (tlen > SIZE_MAX - 8) {
        remove_header_ci(self->default_headers, "Authorization");
        errno = ENOMEM;
        return;
    }
    int saved_errno = errno;
    char* buf = (char*)malloc(7 + tlen + 1);
    if (!buf) {
        remove_header_ci(self->default_headers, "Authorization");
        errno = ENOMEM;
        return;
    }
    memcpy(buf, "Bearer ", 7);
    memcpy(buf + 7, token, tlen + 1);
    errno = saved_errno;
    self->setHeader(self, "Authorization", buf);
    saved_errno = errno;
    free(buf);
    errno = saved_errno;
}

/* =========================================================
 *  [V1.5] 지능형 쿠키 정책
 * ========================================================= */
static bool is_ip_host(const char* host) {
    if (!host || host[0] == '\0') return false;
    struct in_addr ip4;
    if (inet_pton(AF_INET, host, &ip4) == 1) return true;
    struct in6_addr ip6;
    if (inet_pton(AF_INET6, host, &ip6) == 1) return true;
    size_t len = strlen(host);
    if (len > 2 && host[0] == '[' && host[len - 1] == ']') {
        char buf[INET6_ADDRSTRLEN];
        if (len - 2 < sizeof(buf)) {
            memcpy(buf, host + 1, len - 2);
            buf[len - 2] = '\0';
            if (inet_pton(AF_INET6, buf, &ip6) == 1) return true;
        }
    }
    return false;
}

static bool bind_cookie_domain(HttpCookie* cookie, const char* host) {
    if (!cookie || !host || host[0] == '\0') return false;

    if (!cookie->domain) {
        cookie->domain = strdup(host);
        return cookie->domain != NULL;
    }

    const char* d = cookie->domain;
    if (d[0] == '.') d++;
    if (d[0] == '\0') {
        free(cookie->domain);
        cookie->domain = strdup(host);
        return cookie->domain != NULL;
    }

    size_t d_len = strlen(d);
    if (d[0] == '.' || d[d_len - 1] == '.' || strstr(d, "..") != NULL) {
        return false;
    }

    if (is_ip_host(host) || strchr(d, '.') == NULL) {
        if (strcasecmp(d, host) != 0) return false;
        char* exact = strdup(host);
        if (!exact) return false;
        free(cookie->domain);
        cookie->domain = exact;
        return true;
    }

    size_t h_len = strlen(host);
    bool match = false;
    if (h_len == d_len) {
        match = (strcasecmp(host, d) == 0);
    } else if (h_len > d_len && host[h_len - d_len - 1] == '.') {
        match = (strcasecmp(host + h_len - d_len, d) == 0);
    }
    if (!match) return false;

    char* sub = (char*)malloc(d_len + 2);
    if (!sub) return false;
    sub[0] = '.';
    memcpy(sub + 1, d, d_len + 1);
    free(cookie->domain);
    cookie->domain = sub;
    return true;
}

static const char* effective_cookie_path(const char* path) {
    return (path && path[0] == '/') ? path : "/";
}

static bool same_cookie_key(const HttpCookie* existing, const HttpCookie* incoming) {
    if (!existing || !incoming || !existing->name || !incoming->name) return false;
    if (strcmp(existing->name, incoming->name) != 0) return false;
    if (strcmp(effective_cookie_path(existing->path), effective_cookie_path(incoming->path)) != 0) {
        return false;
    }
    if (!existing->domain) return true;
    if (!incoming->domain) return false;
    const char* d1 = (existing->domain[0] == '.') ? existing->domain + 1 : existing->domain;
    const char* d2 = (incoming->domain[0] == '.') ? incoming->domain + 1 : incoming->domain;
    return strcasecmp(d1, d2) == 0;
}

static void update_cookie_jar(ArrayList* jar, HttpCookie* new_c) {
    if (!jar || !new_c) return;
    for (int i = 0; i < jar->getSize(jar); i++) {
        HttpCookie* c = (HttpCookie*)jar->get(jar, i);
        if (same_cookie_key(c, new_c)) {
            jar->remove(jar, i);
            i--;
        }
    }
    jar->add(jar, (Object*)new_c);
}

static bool cookie_matches(const HttpCookie* c, const char* scheme, const char* host, const char* path) {
    if (!c || !host || !path) return false;
    if (c->secure && (!scheme || strcasecmp(scheme, "https") != 0)) return false;

    if (c->domain) {
        if (c->domain[0] == '.') {
            const char* dom = c->domain + 1;
            size_t h_len = strlen(host);
            size_t d_len = strlen(dom);
            if (d_len == 0) return false;
            if (strcasecmp(host, dom) != 0) {
                if (is_ip_host(host) || h_len <= d_len ||
                    host[h_len - d_len - 1] != '.' ||
                    strcasecmp(host + h_len - d_len, dom) != 0) {
                    return false;
                }
            }
        } else {
            if (strcasecmp(host, c->domain) != 0) return false;
        }
    }

    if (c->path && c->path[0] == '/') {
        size_t p_len = strlen(c->path);
        if (strncmp(path, c->path, p_len) != 0) return false;
        if (c->path[p_len - 1] != '/') {
            char next = path[p_len];
            if (next != '\0' && next != '/' && next != '?') return false;
        }
    }
    return true;
}

/* =========================================================
 *  동적 문자열 버퍼 및 요청 주소 해석
 * ========================================================= */
typedef struct {
    char* data;
    size_t len;
    size_t cap;
    bool oom;
} StrBuf;

static void sb_init(StrBuf* sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->oom = false;
}

static void sb_free(StrBuf* sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static bool sb_reserve(StrBuf* sb, size_t extra) {
    if (sb->oom) return false;
    if (extra > SIZE_MAX - sb->len - 1) {
        sb->oom = true;
        return false;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char* p = (char*)realloc(sb->data, ncap);
    if (!p) {
        sb->oom = true;
        return false;
    }
    sb->data = p;
    sb->cap = ncap;
    return true;
}

static void sb_append_n(StrBuf* sb, const char* s, size_t n) {
    if (!s || sb->oom) return;
    if (!sb_reserve(sb, n)) return;
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf* sb, const char* s) {
    if (!s) return;
    sb_append_n(sb, s, strlen(s));
}

static void sb_appendf(StrBuf* sb, const char* fmt_str, ...) {
    if (sb->oom) return;
    va_list ap, ap2;
    va_start(ap, fmt_str);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt_str, ap);
    va_end(ap);
    if (n < 0 || !sb_reserve(sb, (size_t)n)) {
        va_end(ap2);
        sb->oom = true;
        return;
    }
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt_str, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
}

/* 경로의 "."과 ".."만 정리하고 끝 '/'와 겹친 '/'는 그대로 둔다 (RFC 3986 5.2.4). */
static char* clean_request_path(const char* path, size_t path_len) {
    if (path_len == 0) return strdup("/");
    if (path_len > SIZE_MAX - 2) return NULL;

    char* out = (char*)malloc(path_len + 2);
    if (!out) return NULL;

    size_t i = 0;
    size_t olen = 0;
    while (i < path_len) {
        size_t rem = path_len - i;
        if (rem >= 3 && memcmp(path + i, "../", 3) == 0) {
            i += 3;
        } else if (rem >= 2 && memcmp(path + i, "./", 2) == 0) {
            i += 2;
        } else if (rem >= 3 && memcmp(path + i, "/./", 3) == 0) {
            i += 2;
        } else if (rem == 2 && memcmp(path + i, "/.", 2) == 0) {
            out[olen++] = '/';
            break;
        } else if ((rem >= 4 && memcmp(path + i, "/../", 4) == 0) ||
                   (rem == 3 && memcmp(path + i, "/..", 3) == 0)) {
            while (olen > 0 && out[olen - 1] != '/') olen--;
            if (olen > 0) olen--;
            if (rem >= 4) {
                i += 3;
            } else {
                out[olen++] = '/';
                break;
            }
        } else if ((rem == 1 && path[i] == '.') ||
                   (rem == 2 && memcmp(path + i, "..", 2) == 0)) {
            break;
        } else {
            size_t start = i;
            if (path[i] == '/') i++;
            while (i < path_len && path[i] != '/') i++;
            memcpy(out + olen, path + start, i - start);
            olen += (i - start);
        }
    }

    if (olen == 0) {
        out[olen++] = '/';
    } else if (out[0] != '/') {
        memmove(out + 1, out, olen);
        out[0] = '/';
        olen++;
    }
    out[olen] = '\0';
    return out;
}

typedef struct {
    char scheme[8];
    char* host;
    int port;
    char* path;
    char* query;
    char* target;
    char* connect_url;
} ParsedHttpUrl;

static void free_parsed_url(ParsedHttpUrl* u) {
    if (!u) return;
    free(u->host);
    free(u->path);
    free(u->query);
    free(u->target);
    free(u->connect_url);
    memset(u, 0, sizeof(*u));
}

static bool build_parsed_url_parts(ParsedHttpUrl* out, const char* scheme,
                                   const char* host, size_t host_len, int port,
                                   const char* raw_path, size_t raw_path_len,
                                   const char* raw_query, size_t raw_query_len,
                                   bool has_query, bool* out_oom) {
    memset(out, 0, sizeof(*out));
    if (out_oom) *out_oom = false;
    snprintf(out->scheme, sizeof(out->scheme), "%s", scheme);
    out->port = port;

    out->host = (char*)malloc(host_len + 1);
    if (!out->host) goto oom;
    memcpy(out->host, host, host_len);
    out->host[host_len] = '\0';

    out->path = clean_request_path(raw_path, raw_path_len);
    if (!out->path) goto oom;

    if (has_query) {
        out->query = (char*)malloc(raw_query_len + 1);
        if (!out->query) goto oom;
        if (raw_query_len > 0) memcpy(out->query, raw_query, raw_query_len);
        out->query[raw_query_len] = '\0';
    }

    {
        StrBuf tb;
        sb_init(&tb);
        sb_append(&tb, out->path);
        if (has_query) {
            sb_append_n(&tb, "?", 1);
            sb_append_n(&tb, out->query, raw_query_len);
        }
        if (tb.oom) {
            sb_free(&tb);
            goto oom;
        }
        out->target = tb.data;
    }

    {
        StrBuf cb;
        sb_init(&cb);
        sb_appendf(&cb, "%s://%s:%d/", out->scheme, out->host, out->port);
        if (cb.oom) {
            sb_free(&cb);
            goto oom;
        }
        out->connect_url = cb.data;
    }
    return true;

oom:
    if (out_oom) *out_oom = true;
    free_parsed_url(out);
    return false;
}

static bool parse_http_url(const char* raw_url, ParsedHttpUrl* out, bool* out_oom) {
    memset(out, 0, sizeof(*out));
    if (out_oom) *out_oom = false;
    if (!raw_url) return false;

    const char* hash = strchr(raw_url, '#');
    size_t eff_len = hash ? (size_t)(hash - raw_url) : strlen(raw_url);
    const char* end = raw_url + eff_len;
    for (const char* p = raw_url; p < end; p++) {
        if (*p == ' ' || http_is_ctl(*p)) {
            return false;
        }
    }

    const char* scheme = NULL;
    int default_port = 80;
    const char* rest = NULL;

    if (eff_len >= 7 && strncasecmp(raw_url, "http://", 7) == 0) {
        scheme = "http";
        default_port = 80;
        rest = raw_url + 7;
    } else if (eff_len >= 8 && strncasecmp(raw_url, "https://", 8) == 0) {
        scheme = "https";
        default_port = 443;
        rest = raw_url + 8;
    } else {
        return false;
    }

    const char* auth_end = rest;
    while (auth_end < end && *auth_end != '/' && *auth_end != '?') auth_end++;

    const char* colon = (const char*)memchr(rest, ':', (size_t)(auth_end - rest));
    size_t host_len = 0;
    int port = default_port;
    if (colon) {
        host_len = (size_t)(colon - rest);
        const char* pstr = colon + 1;
        if (!parse_port_strict_n(pstr, (size_t)(auth_end - pstr), &port)) {
            return false;
        }
    } else {
        host_len = (size_t)(auth_end - rest);
    }
    if (host_len == 0) return false;

    const char* qmark = (const char*)memchr(auth_end, '?', (size_t)(end - auth_end));
    const char* raw_path = auth_end;
    size_t raw_path_len = qmark ? (size_t)(qmark - auth_end) : (size_t)(end - auth_end);
    const char* raw_query = qmark ? (qmark + 1) : NULL;
    size_t raw_query_len = qmark ? (size_t)(end - (qmark + 1)) : 0;

    return build_parsed_url_parts(out, scheme, rest, host_len, port,
                                  raw_path, raw_path_len,
                                  raw_query, raw_query_len, qmark != NULL, out_oom);
}

typedef struct {
    const char* target;
    const char* found;
} HeaderLookupCtx;

static bool find_header_ci_cb(const char* key, Object* value, void* ctx) {
    HeaderLookupCtx* h = (HeaderLookupCtx*)ctx;
    if (key && value && ((Object*)value)->type == &stringClass &&
        strcasecmp(key, h->target) == 0) {
        String* s = (String*)value;
        h->found = s->c_str(s);
        return false;
    }
    return true;
}

static const char* find_header_ci(HashMap* headers, const char* target_key) {
    if (!headers || !target_key) return NULL;
    HeaderLookupCtx ctx = { .target = target_key, .found = NULL };
    headers->iterate(headers, find_header_ci_cb, &ctx);
    return ctx.found;
}

static bool has_uri_scheme(const char* s, size_t len, size_t* colon_pos) {
    if (len == 0 || !isalpha((unsigned char)s[0])) return false;
    for (size_t i = 1; i < len; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == ':') {
            *colon_pos = i;
            return true;
        }
        if (!(isalnum(ch) || ch == '+' || ch == '-' || ch == '.')) {
            return false;
        }
    }
    return false;
}

static char* format_full_url(const ParsedHttpUrl* u, bool* out_oom) {
    StrBuf sb;
    sb_init(&sb);
    sb_appendf(&sb, "%s://%s:%d%s", u->scheme, u->host, u->port, u->target);
    if (sb.oom) {
        sb_free(&sb);
        if (out_oom) *out_oom = true;
        return NULL;
    }
    return sb.data;
}

/* 따라갈 수 있는 Location이면 새 주소를 만들어 true를 돌려준다.
 * 빈 값, '#'만 있는 값, http/https가 아닌 스킴은 false(*out_oom == false)로 따라가지 않는다. */
static bool resolve_redirect_url(const ParsedHttpUrl* base, const char* loc,
                                 char** out_url, bool* out_oom) {
    *out_url = NULL;
    if (out_oom) *out_oom = false;
    if (!base || !loc) return false;

    const char* hash = strchr(loc, '#');
    size_t loc_len = hash ? (size_t)(hash - loc) : strlen(loc);
    if (loc_len == 0) return false;

    size_t colon_pos = 0;
    if (has_uri_scheme(loc, loc_len, &colon_pos)) {
        bool is_http = (colon_pos == 4 && strncasecmp(loc, "http", 4) == 0);
        bool is_https = (colon_pos == 5 && strncasecmp(loc, "https", 5) == 0);
        if ((!is_http && !is_https) || loc_len < colon_pos + 3 ||
            memcmp(loc + colon_pos, "://", 3) != 0) {
            return false;
        }
        ParsedHttpUrl next = {0};
        if (!parse_http_url(loc, &next, out_oom)) return false;
        *out_url = format_full_url(&next, out_oom);
        free_parsed_url(&next);
        return *out_url != NULL;
    }

    if (loc_len >= 2 && loc[0] == '/' && loc[1] == '/') {
        StrBuf tmp;
        sb_init(&tmp);
        sb_append(&tmp, base->scheme);
        sb_append_n(&tmp, ":", 1);
        sb_append_n(&tmp, loc, loc_len);
        if (tmp.oom) {
            sb_free(&tmp);
            if (out_oom) *out_oom = true;
            return false;
        }
        ParsedHttpUrl next = {0};
        bool ok = parse_http_url(tmp.data, &next, out_oom);
        sb_free(&tmp);
        if (!ok) return false;
        *out_url = format_full_url(&next, out_oom);
        free_parsed_url(&next);
        return *out_url != NULL;
    }

    ParsedHttpUrl next = {0};
    if (loc[0] == '?') {
        if (!build_parsed_url_parts(&next, base->scheme,
                                    base->host, strlen(base->host), base->port,
                                    base->path, strlen(base->path),
                                    loc + 1, loc_len - 1, true, out_oom)) {
            return false;
        }
        *out_url = format_full_url(&next, out_oom);
        free_parsed_url(&next);
        return *out_url != NULL;
    }

    const char* qmark = (const char*)memchr(loc, '?', loc_len);
    size_t ref_path_len = qmark ? (size_t)(qmark - loc) : loc_len;
    const char* ref_query = qmark ? (qmark + 1) : NULL;
    size_t ref_query_len = qmark ? (loc_len - ref_path_len - 1) : 0;

    if (loc[0] == '/') {
        if (!build_parsed_url_parts(&next, base->scheme,
                                    base->host, strlen(base->host), base->port,
                                    loc, ref_path_len,
                                    ref_query, ref_query_len, qmark != NULL, out_oom)) {
            return false;
        }
    } else {
        const char* base_path = (base->path && base->path[0] == '/') ? base->path : "/";
        const char* last_slash = strrchr(base_path, '/');
        size_t dir_len = last_slash ? (size_t)(last_slash - base_path) + 1 : 1;

        StrBuf merged;
        sb_init(&merged);
        sb_append_n(&merged, base_path, dir_len);
        sb_append_n(&merged, loc, ref_path_len);
        if (merged.oom) {
            sb_free(&merged);
            if (out_oom) *out_oom = true;
            return false;
        }
        bool ok = build_parsed_url_parts(&next, base->scheme,
                                         base->host, strlen(base->host), base->port,
                                         merged.data, merged.len,
                                         ref_query, ref_query_len, qmark != NULL, out_oom);
        sb_free(&merged);
        if (!ok) return false;
    }

    *out_url = format_full_url(&next, out_oom);
    free_parsed_url(&next);
    return *out_url != NULL;
}

static char* sanitize_location(const char* raw_loc, bool* out_oom) {
    if (out_oom) *out_oom = false;
    if (!raw_loc) return NULL;

    const char* s = raw_loc;
    size_t len = strlen(s);
    while (len > 0 && (*s == ' ' || *s == '\t')) {
        s++;
        len--;
    }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) {
        len--;
    }

    const char* hash = (const char*)memchr(s, '#', len);
    if (hash) {
        len = (size_t)(hash - s);
    }
    if (len == 0) return NULL;

    for (size_t i = 0; i < len; i++) {
        if (http_is_ctl(s[i])) {
            return NULL;
        }
    }

    size_t colon_pos = 0;
    size_t auth_start = 0;
    bool has_auth = false;
    if (len >= 2 && s[0] == '/' && s[1] == '/') {
        auth_start = 2;
        has_auth = true;
    } else if (has_uri_scheme(s, len, &colon_pos) &&
               len >= colon_pos + 3 &&
               memcmp(s + colon_pos, "://", 3) == 0) {
        auth_start = colon_pos + 3;
        has_auth = true;
    }
    if (has_auth) {
        size_t auth_end = auth_start;
        while (auth_end < len && s[auth_end] != '/' && s[auth_end] != '?') {
            if (s[auth_end] == ' ') {
                return NULL;
            }
            auth_end++;
        }
    }

    StrBuf sb;
    sb_init(&sb);
    size_t seg_start = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == ' ') {
            if (i > seg_start) {
                sb_append_n(&sb, s + seg_start, i - seg_start);
            }
            sb_append_n(&sb, "%20", 3);
            seg_start = i + 1;
        }
    }
    if (len > seg_start) {
        sb_append_n(&sb, s + seg_start, len - seg_start);
    }
    if (sb.oom) {
        sb_free(&sb);
        if (out_oom) *out_oom = true;
        return NULL;
    }
    return sb.data;
}

typedef struct {
    StrBuf* sb;
    bool keep_credentials;
    bool skip_content_type;
    bool seen_host;
    bool invalid;
} DefaultHeaderEmitCtx;

static bool is_library_only_header(const char* key) {
    return strcasecmp(key, "Content-Length") == 0 ||
           strcasecmp(key, "Transfer-Encoding") == 0 ||
           strcasecmp(key, "Connection") == 0 ||
           strcasecmp(key, "Expect") == 0;
}

static bool sb_has_header_ci(const StrBuf* sb, const char* key) {
    if (!sb || !sb->data || !key) return false;
    size_t klen = strlen(key);
    const char* p = strstr(sb->data, "\r\n");
    while (p) {
        p += 2;
        if (*p == '\0') break;
        if (strncasecmp(p, key, klen) == 0 && p[klen] == ':') {
            return true;
        }
        p = strstr(p, "\r\n");
    }
    return false;
}

static bool is_credential_header(const char* key) {
    if (!key) return false;
    return strcasecmp(key, "Authorization") == 0 ||
           strcasecmp(key, "Proxy-Authorization") == 0 ||
           strcasecmp(key, "Cookie") == 0;
}

static bool can_keep_credentials(const char* prev_scheme, const char* prev_host,
                                 int prev_port, const ParsedHttpUrl* next) {
    if (!prev_scheme || !prev_host || !next || !next->host) return false;
    if (strcasecmp(prev_host, next->host) != 0) return false;
    if (strcasecmp(prev_scheme, next->scheme) == 0 && prev_port == next->port) {
        return true;
    }
    if (strcasecmp(prev_scheme, "http") == 0 && prev_port == 80 &&
        strcasecmp(next->scheme, "https") == 0 && next->port == 443) {
        return true;
    }
    return false;
}

static bool emit_default_header_cb(const char* key, Object* value, void* ctx) {
    DefaultHeaderEmitCtx* ec = (DefaultHeaderEmitCtx*)ctx;
    String* v = (String*)value;
    if (!v) return true;
    const char* val = (((Object*)v)->type == &stringClass) ? v->c_str(v) : NULL;
    if (!http_is_token(key) || !http_is_field_value(val)) {
        ec->invalid = true;
        return false;
    }
    if (strcasecmp(key, "Host") == 0) {
        if (ec->seen_host) {
            ec->invalid = true;
            return false;
        }
        ec->seen_host = true;
        return true;
    }
    if (is_library_only_header(key) ||
        (ec->skip_content_type && strcasecmp(key, "Content-Type") == 0) ||
        (!ec->keep_credentials && is_credential_header(key))) {
        return true;
    }
    if (sb_has_header_ci(ec->sb, key)) {
        ec->invalid = true;
        return false;
    }
    sb_appendf(ec->sb, "%s: %s\r\n", key, val);
    return !ec->sb->oom;
}

typedef struct {
    StrBuf sb;
    size_t count;
    bool json;
    bool failed;
} BodyEncodeCtx;

static bool encode_body_entry_cb(const char* key, Object* value, void* ctx) {
    BodyEncodeCtx* bc = (BodyEncodeCtx*)ctx;
    String* v = (String*)value;
    if (!key || !v || !v->c_str(v)) return true;

    char* ek = bc->json ? json_escape(key) : url_encode(key);
    char* ev = bc->json ? json_escape(v->c_str(v)) : url_encode(v->c_str(v));
    if (!ek || !ev) {
        free(ek);
        free(ev);
        bc->failed = true;
        return false;
    }

    if (bc->count > 0) {
        sb_append_n(&bc->sb, bc->json ? "," : "&", 1);
    }
    if (bc->json) {
        sb_append_n(&bc->sb, "\"", 1);
        sb_append(&bc->sb, ek);
        sb_append_n(&bc->sb, "\":\"", 3);
        sb_append(&bc->sb, ev);
        sb_append_n(&bc->sb, "\"", 1);
    } else {
        sb_append(&bc->sb, ek);
        sb_append_n(&bc->sb, "=", 1);
        sb_append(&bc->sb, ev);
    }

    free(ek);
    free(ev);
    bc->count++;
    if (bc->sb.oom) {
        bc->failed = true;
        return false;
    }
    return true;
}

static bool encode_map_body(HashMap* data, bool json, char** out_buf, size_t* out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!data) return true;
    if (!json && data->getSize(data) == 0) return true;

    BodyEncodeCtx bc;
    sb_init(&bc.sb);
    bc.count = 0;
    bc.json = json;
    bc.failed = false;

    if (json) {
        sb_append_n(&bc.sb, "{", 1);
    }
    data->iterate(data, encode_body_entry_cb, &bc);
    if (json && !bc.failed) {
        sb_append_n(&bc.sb, "}", 1);
    }
    if (bc.failed || bc.sb.oom) {
        sb_free(&bc.sb);
        return false;
    }
    *out_buf = bc.sb.data;
    *out_len = bc.sb.len;
    return true;
}

/* =========================================================
 *  [V1.5] 통합 오케스트레이터 엔진
 * ========================================================= */
static HttpClientResponse* impl_execute(HttpClient* self, HttpClientRequest* req) {
    if (!self || !req || !req->url || !req->method) return NULL;

    char* current_url = strdup(req->url);
    if (!current_url) return NULL;

    const char* cur_method = req->method;
    PayloadType cur_payload = req->payload_type;
    int redirect_count = 0;
    int max_redirects = (self->options.max_redirects > 0) ? self->options.max_redirects : 0;
    HttpClientResponse* res = NULL;

    ParsedHttpUrl cur = {0};
    bool keep_credentials = true;
    char prev_scheme[8] = {0};
    char* prev_host = NULL;
    int prev_port = 0;
    HttpTransport* transport = NULL;
    int io_err = 0;
    char* body_buf = NULL;
    bool owned_buf = false;
    StrBuf head_buf;
    sb_init(&head_buf);

    if (!http_is_token(cur_method)) {
        io_err = EINVAL;
        goto fail;
    }

    for (;;) {
        bool url_oom = false;
        if (!parse_http_url(current_url, &cur, &url_oom)) {
            io_err = url_oom ? ENOMEM : EINVAL;
            goto fail;
        }
        if (prev_host) {
            if (keep_credentials &&
                !can_keep_credentials(prev_scheme, prev_host, prev_port, &cur)) {
                keep_credentials = false;
            }
            free(prev_host);
            prev_host = NULL;
        }

        size_t body_len = 0;
        const char* content_type = NULL;
        char boundary[64] = {0};
        char local_ct_buf[128] = {0};

        if (cur_payload == PAYLOAD_FORM) {
            if (!encode_map_body(req->data, false, &body_buf, &body_len)) {
                io_err = ENOMEM;
                goto fail;
            }
            content_type = "application/x-www-form-urlencoded";
            owned_buf = (body_buf != NULL);
        } else if (cur_payload == PAYLOAD_JSON) {
            if (!encode_map_body(req->data, true, &body_buf, &body_len)) {
                io_err = ENOMEM;
                goto fail;
            }
            content_type = "application/json";
            owned_buf = (body_buf != NULL);
        } else if (cur_payload == PAYLOAD_RAW) {
            if (req->raw_body_len > 0 && !req->raw_body) goto fail;
            if (req->raw_content_type && !http_is_field_value(req->raw_content_type)) {
                io_err = EINVAL;
                goto fail;
            }
            body_buf = (char*)req->raw_body;
            body_len = req->raw_body_len;
            content_type = req->raw_content_type;
            owned_buf = false;
        } else if (cur_payload == PAYLOAD_MULTIPART) {
            generate_multipart_boundary(boundary, sizeof(boundary));
            ssize_t clen = MultipartWriter_calculate_length(req->data, req->files, boundary);
            if (clen < 0) goto fail;
            body_len = (size_t)clen;
            snprintf(local_ct_buf, sizeof(local_ct_buf), "multipart/form-data; boundary=%s", boundary);
            content_type = local_ct_buf;
            owned_buf = false;
        } else if (cur_payload != PAYLOAD_NONE) {
            goto fail;
        }

        if (cur_payload != PAYLOAD_MULTIPART && body_len > 0 && !body_buf) {
            goto fail;
        }

        bool force_content_type = (cur_payload == PAYLOAD_MULTIPART) ||
                                  (cur_payload == PAYLOAD_RAW && content_type != NULL);
        const char* user_host = keep_credentials ? find_header_ci(self->default_headers, "Host") : NULL;

        sb_init(&head_buf);
        if (user_host) {
            sb_appendf(&head_buf, "%s %s HTTP/1.1\r\nHost: %s\r\n", cur_method, cur.target, user_host);
        } else {
            sb_appendf(&head_buf, "%s %s HTTP/1.1\r\nHost: %s", cur_method, cur.target, cur.host);
            if (cur.port != ((strcmp(cur.scheme, "https") == 0) ? 443 : 80)) {
                sb_appendf(&head_buf, ":%d", cur.port);
            }
            sb_append(&head_buf, "\r\n");
        }
        if (!find_header_ci(self->default_headers, "User-Agent")) {
            sb_append(&head_buf, "User-Agent: WebCore-Client/1.5\r\n");
        }
        if (!find_header_ci(self->default_headers, "Accept")) {
            sb_append(&head_buf, "Accept: */*\r\n");
        }
        if (self->options.enable_compression &&
            !find_header_ci(self->default_headers, "Accept-Encoding")) {
            sb_append(&head_buf, "Accept-Encoding: gzip, deflate\r\n");
        }

        if (self->default_headers) {
            DefaultHeaderEmitCtx hctx = {
                .sb = &head_buf,
                .keep_credentials = keep_credentials,
                .skip_content_type = force_content_type,
                .seen_host = false,
                .invalid = false
            };
            self->default_headers->iterate(self->default_headers, emit_default_header_cb, &hctx);
            if (hctx.invalid) {
                io_err = EINVAL;
                goto fail;
            }
        }

        if (self->cookie_jar && self->cookie_jar->getSize(self->cookie_jar) > 0) {
            int sent_cookies = 0;
            StrBuf ck_buf;
            sb_init(&ck_buf);
            sb_append(&ck_buf, "Cookie: ");
            for (int i = 0; i < self->cookie_jar->getSize(self->cookie_jar); i++) {
                HttpCookie* c = (HttpCookie*)self->cookie_jar->get(self->cookie_jar, i);
                if (c && c->name && c->value && cookie_matches(c, cur.scheme, cur.host, cur.path)) {
                    if (!http_is_field_value(c->name) || !http_is_field_value(c->value)) {
                        sb_free(&ck_buf);
                        io_err = EINVAL;
                        goto fail;
                    }
                    if (sent_cookies > 0) sb_append(&ck_buf, "; ");
                    sb_appendf(&ck_buf, "%s=%s", c->name, c->value);
                    sent_cookies++;
                }
            }
            if (ck_buf.oom) {
                sb_free(&ck_buf);
                io_err = ENOMEM;
                goto fail;
            }
            if (sent_cookies > 0) {
                sb_append(&ck_buf, "\r\n");
                if (ck_buf.oom) {
                    sb_free(&ck_buf);
                    io_err = ENOMEM;
                    goto fail;
                }
                sb_append_n(&head_buf, ck_buf.data, ck_buf.len);
            }
            sb_free(&ck_buf);
        }

        bool expect_100 = (cur_payload == PAYLOAD_MULTIPART && self->options.expect_100_continue);
        if (expect_100) sb_append(&head_buf, "Expect: 100-continue\r\n");

        if (content_type && (force_content_type || !sb_has_header_ci(&head_buf, "Content-Type"))) {
            sb_appendf(&head_buf, "Content-Type: %s\r\n", content_type);
        }
        sb_appendf(&head_buf, "Content-Length: %zu\r\nConnection: close\r\n\r\n", body_len);

        if (head_buf.oom) {
            io_err = ENOMEM;
            goto fail;
        }

        transport = HttpTransport_connect_timeout(cur.connect_url, self->options.timeout_ms);
        if (!transport) {
            io_err = errno;
            goto fail;
        }
        if (!transport->host || !transport->path ||
            transport->port != cur.port || strcasecmp(transport->host, cur.host) != 0) {
            goto fail;
        }

        if (HttpTransport_send(transport, head_buf.data, head_buf.len) < 0) {
            goto fail;
        }
        sb_free(&head_buf);

        if (expect_100) {
            char status_line[4096];
            size_t informational_count = 0;
            bool request_body_sent = false;

            /* [2B-2B V4] 파서로 넘기지 않고 Final Status까지 완벽히 클라이언트가 통제하는 상태 루프 */
            for (;;) {
                int ret1 = HttpTransport_recv_line(transport, status_line, sizeof(status_line));
                if (ret1 <= 0) goto fail;

                int parsed_status = 0;
                if (sscanf(status_line, "HTTP/1.%*d %d", &parsed_status) != 1) goto fail;
                if (parsed_status < 100 || parsed_status > 999 || parsed_status == 101) goto fail;

                if (parsed_status >= 100 && parsed_status < 200) {
                    informational_count++;
                    if (informational_count > HTTP_MAX_INFORMATIONAL) goto fail;
                    if (!recv_expect_header_block(transport, status_line, sizeof(status_line))) goto fail;

                    if (parsed_status == 100 && !request_body_sent) {
                        if (cur_payload == PAYLOAD_MULTIPART) {
                            if (MultipartWriter_stream_send(req->data, req->files, boundary, transport) < 0) goto fail;
                        } else if (body_len > 0 && body_buf) {
                            if (HttpTransport_send(transport, body_buf, body_len) < 0) goto fail;
                        }
                        request_body_sent = true;
                    }
                    continue;
                }

                res = HttpResponseParser_parse_with_options(transport, status_line, cur_method);
                break;
            }
        } else {
            if (cur_payload == PAYLOAD_MULTIPART) {
                if (MultipartWriter_stream_send(req->data, req->files, boundary, transport) < 0) goto fail;
            } else if (body_len > 0 && body_buf) {
                if (HttpTransport_send(transport, body_buf, body_len) < 0) goto fail;
            }
            res = HttpResponseParser_parse_with_options(transport, NULL, cur_method);
        }

        if (owned_buf && body_buf) {
            free(body_buf);
            body_buf = NULL;
        }
        owned_buf = false;

        if (!res) goto fail;

        HttpTransport_close(transport);
        transport = NULL;

        if (res->cookies && res->cookies->getSize(res->cookies) > 0) {
            for (int i = 0; i < res->cookies->getSize(res->cookies); i++) {
                String* ck_str = (String*)res->cookies->get(res->cookies, i);
                if (!ck_str || !ck_str->c_str(ck_str)) continue;
                HttpCookie* cookie = new_HttpCookie(ck_str->c_str(ck_str));
                if (cookie) {
                    if (bind_cookie_domain(cookie, cur.host)) {
                        update_cookie_jar(self->cookie_jar, cookie);
                    }
                    RELEASE((Object*)cookie);
                }
            }
        }

        if (self->options.follow_redirects && redirect_count < max_redirects &&
           (res->status_code == 301 || res->status_code == 302 || res->status_code == 303 ||
            res->status_code == 307 || res->status_code == 308)) {
            const char* loc = find_header_ci(res->headers, "Location");
            char* next_url = NULL;
            bool loc_oom = false;
            char* clean_loc = loc ? sanitize_location(loc, &loc_oom) : NULL;
            bool resolved = clean_loc && resolve_redirect_url(&cur, clean_loc, &next_url, &loc_oom);
            free(clean_loc);
            if (resolved) {
                if (res->status_code == 303) {
                    if (strcasecmp(cur_method, "HEAD") != 0) {
                        cur_method = "GET";
                    }
                    cur_payload = PAYLOAD_NONE;
                }
                if (keep_credentials) {
                    snprintf(prev_scheme, sizeof(prev_scheme), "%s", cur.scheme);
                    prev_port = cur.port;
                    free(prev_host);
                    prev_host = cur.host;
                    cur.host = NULL;
                }
                free(current_url);
                current_url = next_url;
                free_parsed_url(&cur);

                RELEASE((Object*)res);
                res = NULL;
                redirect_count++;
                continue;
            }
            if (loc_oom) {
                io_err = ENOMEM;
                goto fail;
            }
        }
        free_parsed_url(&cur);
        break;
    }

    free(prev_host);
    free(current_url);
    return res;

fail:
    sb_free(&head_buf);
    if (owned_buf && body_buf) free(body_buf);
    if (transport) {
        io_err = transport->io_errno;
        HttpTransport_close(transport);
    }
    free_parsed_url(&cur);
    free(prev_host);
    free(current_url);
    if (res) RELEASE((Object*)res);
    errno = io_err ? io_err : EIO;
    return NULL;
}

/* =========================================================
 * VTable 래퍼 모음
 * ========================================================= */
static HttpClientResponse* impl_GET(HttpClient* self, const char* url, HashMap* query_params) {
    if (!self || !url) return NULL;

    char* owned_url = NULL;
    const char* req_url = url;

    if (query_params && query_params->getSize(query_params) > 0) {
        size_t qs_len = 0;
        char* qs = build_form_body(query_params, &qs_len);
        if (!qs || qs_len == 0) {
            free(qs);
            return NULL;
        }

        const char* hash = strchr(url, '#');
        size_t base_len = hash ? (size_t)(hash - url) : strlen(url);
        bool has_q = (memchr(url, '?', base_len) != NULL);

        if (base_len > SIZE_MAX - qs_len - 2) {
            free(qs);
            return NULL;
        }
        owned_url = (char*)malloc(base_len + 1 + qs_len + 1);
        if (!owned_url) {
            free(qs);
            return NULL;
        }
        memcpy(owned_url, url, base_len);
        owned_url[base_len] = has_q ? '&' : '?';
        memcpy(owned_url + base_len + 1, qs, qs_len);
        owned_url[base_len + 1 + qs_len] = '\0';
        free(qs);
        req_url = owned_url;
    }

    HttpClientRequest req = {
        .method = "GET",
        .url = req_url,
        .payload_type = PAYLOAD_NONE
    };
    HttpClientResponse* res = self->execute(self, &req);
    free(owned_url);
    return res;
}
static HttpClientResponse* impl_POST(HttpClient* self, const char* url, HashMap* data, PayloadType type) {
    HttpClientRequest req = {
      .method = "POST",
      .url = url,
      .data = data,
      .payload_type = type
    };
    return self->execute(self, &req);
}
static HttpClientResponse* impl_PUT(HttpClient* self, const char* url, HashMap* data, PayloadType type) {
    HttpClientRequest req = {
      .method = "PUT",
      .url = url,
      .data = data,
      .payload_type = type
    };
    return self->execute(self, &req);
}
static HttpClientResponse* impl_DELETE(HttpClient* self, const char* url) {
    HttpClientRequest req = {
      .method = "DELETE",
      .url = url,
      .payload_type = PAYLOAD_NONE
    };
    return self->execute(self, &req);
}
static HttpClientResponse* impl_POST_RAW(HttpClient* self, const char* url, const void* body, size_t body_len, const char* content_type) {
    HttpClientRequest req = {
      .method = "POST",
      .url = url,
      .raw_body = body,
      .raw_body_len = body_len,
      .raw_content_type = content_type,
      .payload_type = PAYLOAD_RAW
    };
    return self->execute(self, &req);
}
static HttpClientResponse* impl_POST_MULTIPART(HttpClient* self, const char* url, HashMap* data, HashMap* files) {
    HttpClientRequest req = {
      .method = "POST",
      .url = url,
      .data = data,
      .files = files,
      .payload_type = PAYLOAD_MULTIPART
    };
    return self->execute(self, &req);
}

HttpClient* new_HttpClient(EventLoop* loop) {
    HttpClient* self = (HttpClient*)calloc(1, sizeof(HttpClient));
    if (!self) return NULL;
    Object_Init((Object*)self, &_HttpClient_Class);

    self->loop = loop;
    self->default_headers = new_HashMap(16);
    self->cookie_jar = new_ArrayList(16);
    if (!self->default_headers || !self->cookie_jar) {
      RELEASE((Object*)self);
      return NULL;
    }

    self->options.timeout_ms = 30000;
    self->options.max_redirects = 5;
    self->options.follow_redirects = true;
    self->options.enable_compression = false;
    self->options.expect_100_continue = false;

    self->setHeader      = impl_setHeader;
    self->setBearerToken = impl_setBearerToken;
    self->execute        = impl_execute;
    self->GET            = impl_GET;
    self->POST           = impl_POST;
    self->PUT            = impl_PUT;
    self->DELETE         = impl_DELETE;
    self->POST_RAW       = impl_POST_RAW;
    self->POST_MULTIPART = impl_POST_MULTIPART;

    return self;
}