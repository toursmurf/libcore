/*
 * http_message.c
 * HTTP 메시지 객체 및 응답 전송부
 */
#include "http_message.h"
#include "http_server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

const char* Http_statusMessage(int code) {
    switch (code) {
        case 100:
            return "Continue";
        case 101:
            return "Switching Protocols";
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 202:
            return "Accepted";
        case 203:
            return "Non-Authoritative Information";
        case 204:
            return "No Content";
        case 205:
            return "Reset Content";
        case 206:
            return "Partial Content";
        case 207:
            return "Multi-Status";
        case 208:
            return "Already Reported";
        case 301:
            return "Moved Permanently";
        case 302:
            return "Found";
        case 303:
            return "See Other";
        case 304:
            return "Not Modified";
        case 305:
            return "Use Proxy";
        case 307:
            return "Temporary Redirect";
        case 308:
            return "Permanent Redirect";
        case 400:
            return "Bad Request";
        case 401:
            return "Unauthorized";
        case 402:
            return "Payment Required";
        case 403:
            return "Forbidden";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 406:
            return "Not Acceptable";
        case 407:
            return "Proxy Authentication Required";
        case 408:
            return "Request Timeout";
        case 409:
            return "Conflict";
        case 410:
            return "Gone";
        case 411:
            return "Length Required";
        case 412:
            return "Precondition Failed";
        case 413:
            return "Payload Too Large";
        case 414:
            return "URI Too Long";
        case 415:
            return "Unsupported Media Type";
        case 416:
            return "Range Not Satisfiable";
        case 417:
            return "Expectation Failed";
        case 418:
            return "I'm a teapot";
        case 421:
            return "Misdirected Request";
        case 422:
            return "Unprocessable Entity";
        case 426:
            return "Upgrade Required";
        case 428:
            return "Precondition Required";
        case 429:
            return "Too Many Requests";
        case 431:
            return "Request Header Fields Too Large";
        case 444:
            return "Connection Closed Without Response";
        case 451:
            return "Unavailable For Legal Reasons";
        case 500:
            return "Internal Server Error";
        case 501:
            return "Not Implemented";
        case 502:
            return "Bad Gateway";
        case 503:
            return "Service Unavailable";
        case 504:
            return "Gateway Timeout";
        case 505:
            return "HTTP Version Not Supported";
        case 506:
            return "Variant Also Negotiates";
        case 507:
            return "Insufficient Storage";
        default:
            return "Unknown";
    }
}

static void HttpRequest_finalize(Object* obj) {
    HttpRequest* self = (HttpRequest*)obj;

    if (self->path) {
        RELEASE(self->path);
    }

    if (self->headers) {
        RELEASE(self->headers);
    }

    if (self->query) {
        RELEASE(self->query);
    }

    if (self->params) {
        RELEASE(self->params);
    }

    if (self->json) {
        RELEASE(self->json);
    }

    if (self->form) {
        RELEASE(self->form);
    }

    if (self->multipart) {
        RELEASE((Object*)self->multipart);
    }

    if (self->body) {
        free(self->body);
        self->body = NULL;
    }
}

static const Class _HttpRequest_Class = {
    .name = "HttpRequest",
    .size = sizeof(HttpRequest),
    .finalize = HttpRequest_finalize
};

HttpRequest* new_HttpRequest(void) {
    HttpRequest* self = (HttpRequest*)calloc(1, sizeof(HttpRequest));

    if (!self) {
        return NULL;
    }

    Object_Init((Object*)self, &_HttpRequest_Class);

    self->method = HTTP_UNKNOWN;
    self->headers = new_HashMap(32);
    self->query = new_HashMap(16);
    self->form = new_HashMap(16);
    self->params = new_HashMap(8);

    if (!self->headers || !self->query || !self->form || !self->params) {
        RELEASE(self);
        return NULL;
    }

    return self;
}

static void impl_setStatus(HttpResponse* self, int code) {
    if (self) {
        self->status_code = code;
    }
}

static int ascii_ieq(const char* a, const char* b) {
    if (!a || !b) {
        return 0;
    }

    for (; *a && *b; a++, b++) {
        unsigned char x = (unsigned char)*a;
        unsigned char y = (unsigned char)*b;

        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x + 32);
        }

        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y + 32);
        }

        if (x != y) {
            return 0;
        }
    }

    return (*a == '\0' && *b == '\0');
}

static void impl_setHeader(HttpResponse* self, const char* key, const char* value) {
    if (!self || !self->headers || !key || !value) {
        return;
    }

    if (ascii_ieq(key, "Content-Type")) {
        key = "Content-Type";
    }

    String* v = new_String(value);

    if (!v) {
        return;
    }

    self->headers->put(self->headers, key, (Object*)v);
    RELEASE(v);
}

typedef struct {
    const char* target;
    bool found;
} HdrFindCtx;

static bool find_hdr_ci_cb(const char* k, Object* v, void* ctx_ptr) {
    (void)v;
    HdrFindCtx* ctx = (HdrFindCtx*)ctx_ptr;

    if (ctx->found) {
        return false;
    }

    if (k && ascii_ieq(k, ctx->target)) {
        ctx->found = true;
        return false;
    }

    return true;
}

static bool response_has_header_ci(HttpResponse* self, const char* name) {
    if (!self || !self->headers || !name) {
        return false;
    }

    HdrFindCtx ctx = {
        .target = name,
        .found = false
    };

    self->headers->iterate(self->headers, find_hdr_ci_cb, &ctx);
    return ctx.found;
}

typedef struct {
    char* buf;
    size_t cap;
    int len;
    bool overflow;
    bool strip_framing_hdrs;
} HdrCtx;

static bool write_hdr_cb(const char* k, Object* v, void* ctx_ptr) {
    HdrCtx* ctx = (HdrCtx*)ctx_ptr;

    if (ctx->overflow) {
        return false;
    }

    if (ctx->strip_framing_hdrs && k &&
        (ascii_ieq(k, "Content-Length") || ascii_ieq(k, "Transfer-Encoding"))) {
        return true;
    }

    String* val_str = (String*)v;

    if (val_str && val_str->c_str) {
        int n = snprintf(ctx->buf + ctx->len, ctx->cap - ctx->len, "%s: %s\r\n", k, val_str->c_str(val_str));

        if (n < 0 || (size_t)n >= ctx->cap - ctx->len) {
            ctx->overflow = true;
            return false;
        }

        ctx->len += n;
    }

    return true;
}

static void send_internal(HttpResponse* self, const char* ctype, const char* body, size_t body_len) {
    if (!self || !self->socket || !self->socket->is_open) {
        return;
    }

    int status = self->status_code;
    bool is_1xx = (status >= 100 && status <= 199);
    bool is_204 = (status == 204);
    bool is_205 = (status == 205);
    bool is_304 = (status == 304);
    bool no_body_status = (is_1xx || is_204 || is_205 || is_304);

    char head_buf[4096];
    int len = snprintf(head_buf, sizeof(head_buf), "HTTP/1.1 %d %s\r\n", status, Http_statusMessage(status));

    if (len < 0 || (size_t)len >= sizeof(head_buf)) {
        return;
    }

    if (ctype && !no_body_status && !response_has_header_ci(self, "Content-Type")) {
        int n = snprintf(head_buf + len, sizeof(head_buf) - len, "Content-Type: %s\r\n", ctype);

        if (n < 0 || (size_t)n >= sizeof(head_buf) - len) {
            return;
        }

        len += n;
    }

    /* Content-Length — 1xx/204/304 생략, 205는 0 고정, 그 외 실제 body_len 고정 */
    if (is_205) {
        int n_len = snprintf(head_buf + len, sizeof(head_buf) - len, "Content-Length: 0\r\n");

        if (n_len < 0 || (size_t)n_len >= sizeof(head_buf) - len) {
            return;
        }

        len += n_len;
    } else if (!no_body_status) {
        int n_len = snprintf(head_buf + len, sizeof(head_buf) - len, "Content-Length: %zu\r\n", body_len);

        if (n_len < 0 || (size_t)n_len >= sizeof(head_buf) - len) {
            return;
        }

        len += n_len;
    }

    HdrCtx ctx = {
        .buf = head_buf,
        .cap = sizeof(head_buf),
        .len = len,
        .overflow = false,
        .strip_framing_hdrs = true
    };

    if (self->headers) {
        self->headers->iterate(self->headers, write_hdr_cb, &ctx);
    }

    if (ctx.overflow) {
        static const char err500[] =
            "HTTP/1.1 500 Internal Server Error\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n"
            "\r\n";

        if (self->conn) {
            HttpConnection_append_send(self->conn, (const uint8_t*)err500, sizeof(err500) - 1);
        } else {
            self->socket->send(self->socket, err500, sizeof(err500) - 1, NULL, 0);
        }

        return;
    }

    int n_end = snprintf(head_buf + ctx.len, sizeof(head_buf) - ctx.len, "\r\n");

    if (n_end < 0 || (size_t)n_end >= sizeof(head_buf) - ctx.len) {
        return;
    }

    ctx.len += n_end;

    /* 🚨 [NEW] HttpServer에 묶인 정상적인 Connection이며, 요청이 HEAD인지 구조체 역추적으로 확인 */
    bool is_head = (self->conn && self->conn->req && self->conn->req->method == HTTP_HEAD);
    bool suppress_body = (is_head || no_body_status);

    if (self->conn) {
        HttpConnection_append_send(self->conn, (const uint8_t*)head_buf, ctx.len);

        /* 🚨 [MODIFIED] HEAD 및 본문 금지 상태 코드(1xx/204/205/304)가 아닐 때만 실제 Body를 버퍼에 쓴다! (Body Suppression) */
        if (!suppress_body && body && body_len > 0) {
            HttpConnection_append_send(self->conn, (const uint8_t*)body, body_len);
        }

        HttpConnection_flush(self->conn);
    } else {
        self->socket->send(self->socket, head_buf, ctx.len, NULL, 0);

        /* 🚨 [CONTRACT] Standalone/raw socket response has no HttpRequest method context.
         * HEAD body suppression is guaranteed ONLY for HttpServer-bound responses. */
        if (!no_body_status && body && body_len > 0) {
            self->socket->send(self->socket, body, body_len, NULL, 0);
        }
    }
}

static void impl_sendText(HttpResponse* self, const char* text) {
    if (!self) {
        return;
    }

    if (!text) {
        text = "";
    }

    send_internal(self, "text/plain; charset=utf-8", text, strlen(text));
}

static void impl_sendJson(HttpResponse* self, JSONNode* json) {
    if (!self || !json) {
        return;
    }

    char* json_str = json->toString(json);

    if (!json_str) {
        impl_setStatus(self, 500);
        impl_sendText(self, "Internal Server Error: JSON Stringify failed");
        return;
    }

    send_internal(self, "application/json", json_str, strlen(json_str));

    free(json_str);
}

static void impl_sendStatus(HttpResponse* self, int code) {
    if (!self) {
        return;
    }

    self->status_code = code;

    send_internal(self, NULL, "", 0);
}

static void impl_redirect(HttpResponse* self, const char* url) {
    if (!self || !url) {
        return;
    }

    self->status_code = 302;

    impl_setHeader(self, "Location", url);
    send_internal(self, NULL, "", 0);
}

static const char* mime_from_path(const char* path) {
    static const struct {
        const char* ext;
        const char* type;
    } table[] = {
        { "html", "text/html; charset=utf-8" },
        { "htm",  "text/html; charset=utf-8" },
        { "css",  "text/css; charset=utf-8" },
        { "csv",  "text/csv; charset=utf-8" },
        { "js",   "text/javascript; charset=utf-8" },
        { "json", "application/json" },
        { "xml",  "application/xml; charset=utf-8" },
        { "txt",  "text/plain; charset=utf-8" },
        { "png",  "image/png" },
        { "jpg",  "image/jpeg" },
        { "jpeg", "image/jpeg" },
        { "gif",  "image/gif" },
        { "svg",  "image/svg+xml" },
        { "ico",  "image/x-icon" }
    };

    if (!path) {
        return "application/octet-stream";
    }

    const char* slash = strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    const char* dot = strrchr(base, '.');

    if (!dot || dot == base || dot[1] == '\0') {
        return "application/octet-stream";
    }

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (ascii_ieq(dot + 1, table[i].ext)) {
            return table[i].type;
        }
    }

    return "application/octet-stream";
}

static void impl_sendFile(HttpResponse* self, const char* path) {
    if (!self || !path) {
        return;
    }

    FILE* fp = fopen(path, "rb");

    if (!fp) {
        impl_sendStatus(self, 404);
        return;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }

    long size = ftell(fp);

    if (size < 0) {
        fclose(fp);
        return;
    }

    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }

    int status = self->status_code;
    bool is_1xx = (status >= 100 && status <= 199);
    bool is_204 = (status == 204);
    bool is_205 = (status == 205);
    bool is_304 = (status == 304);
    bool no_body_status = (is_1xx || is_204 || is_205 || is_304);

    char head_buf[4096];
    int len = snprintf(head_buf, sizeof(head_buf),
        "HTTP/1.1 %d %s\r\n",
        status, Http_statusMessage(status));

    if (len < 0 || (size_t)len >= sizeof(head_buf)) {
        fclose(fp);
        return;
    }

    /* Content-Type — 본문 금지 상태 코드(1xx/204/205/304)는 자동 추가 생략, 그 외 explicit 없으면 path 기반 기본값 */
    if (!no_body_status && !response_has_header_ci(self, "Content-Type")) {
        const char* ctype = mime_from_path(path);

        int n = snprintf(head_buf + len,
            sizeof(head_buf) - len,
            "Content-Type: %s\r\n", ctype);

        if (n < 0 || (size_t)n >= sizeof(head_buf) - len) {
            fclose(fp);
            return;
        }

        len += n;
    }

    /* Content-Length — 1xx/204/304 생략, 205는 0 고정, 그 외 실제 파일 사이즈 고정 */
    if (is_205) {
        int n = snprintf(head_buf + len,
            sizeof(head_buf) - len,
            "Content-Length: 0\r\n");

        if (n < 0 || (size_t)n >= sizeof(head_buf) - len) {
            fclose(fp);
            return;
        }

        len += n;
    } else if (!no_body_status) {
        int n = snprintf(head_buf + len,
            sizeof(head_buf) - len,
            "Content-Length: %ld\r\n", size);

        if (n < 0 || (size_t)n >= sizeof(head_buf) - len) {
            fclose(fp);
            return;
        }

        len += n;
    }

    /* self->headers 순회 — Content-Disposition 등!! (CL/TE는 대소문자 무관 상시 차단) */
    HdrCtx ctx = {
        .buf                = head_buf,
        .cap                = sizeof(head_buf),
        .len                = len,
        .overflow           = false,
        .strip_framing_hdrs = true
    };

    if (self->headers) {
        self->headers->iterate(self->headers, write_hdr_cb, &ctx);
    }

    if (ctx.overflow) {
        static const char err500[] =
            "HTTP/1.1 500 Internal Server Error\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n\r\n";

        if (self->conn) {
            HttpConnection_append_send(self->conn,
                (const uint8_t*)err500, sizeof(err500) - 1);
        } else {
            self->socket->send(self->socket,
                err500, sizeof(err500) - 1, NULL, 0);
        }

        fclose(fp);
        return;
    }

    /* \r\n 실패 시 종료!! */
    int n_end = snprintf(head_buf + ctx.len,
        sizeof(head_buf) - ctx.len, "\r\n");

    if (n_end < 0 || (size_t)n_end >= sizeof(head_buf) - ctx.len) {
        fclose(fp);
        return;
    }

    ctx.len += n_end;

    /* 🚨 [NEW] HttpServer에 묶인 정상적인 Connection이며, 요청이 HEAD인지 확인 */
    bool is_head = (self->conn && self->conn->req && self->conn->req->method == HTTP_HEAD);
    bool suppress_body = (is_head || no_body_status);

    if (self->conn) {
        HttpConnection_append_send(self->conn,
            (const uint8_t*)head_buf, ctx.len);
    } else {
        self->socket->send(self->socket,
            head_buf, ctx.len, NULL, 0);
    }

    /* 🚨 [NEW] HEAD 또는 본문 금지 상태 코드(1xx/204/205/304)면 파일 읽기도 전에 즉각 종료! 불필요한 File I/O 원천 차단! */
    if (suppress_body) {
        fclose(fp);
        if (self->conn) {
            HttpConnection_flush(self->conn);
        }
        return;
    }

    /* size까지만 전송!! */
    char chunk[8192];
    long remaining = size;

    while (remaining > 0) {
        size_t want = remaining > (long)sizeof(chunk)
            ? sizeof(chunk)
            : (size_t)remaining;

        size_t read_bytes = fread(chunk, 1, want, fp);

        if (read_bytes == 0) {
            break;
        }

        if (self->conn) {
            HttpConnection_append_send(self->conn,
                (const uint8_t*)chunk, read_bytes);
        } else {
            ssize_t sent = self->socket->send(self->socket,
                chunk, read_bytes, NULL, 0);

            if (sent < 0) {
                break;
            }
        }

        remaining -= (long)read_bytes;
    }

    fclose(fp);

    if (self->conn) {
        HttpConnection_flush(self->conn);
    }
}

static void HttpResponse_finalize(Object* obj) {
    HttpResponse* self = (HttpResponse*)obj;

    if (self->headers) {
        RELEASE(self->headers);
    }
}

static const Class _HttpResponse_Class = {
    .name = "HttpResponse",
    .size = sizeof(HttpResponse),
    .finalize = HttpResponse_finalize
};

HttpResponse* new_HttpResponse(Socket* sock, struct HttpConnection* conn) {
    HttpResponse* self = (HttpResponse*)calloc(1, sizeof(HttpResponse));

    if (!self) {
        return NULL;
    }

    Object_Init((Object*)self, &_HttpResponse_Class);

    self->socket = sock;
    self->conn = conn;
    self->status_code = 200;
    self->headers = new_HashMap(16);

    if (!self->headers) {
        RELEASE(self);
        return NULL;
    }

    self->setStatus = impl_setStatus;
    self->sendStatus = impl_sendStatus;
    self->sendText = impl_sendText;
    self->sendJson = impl_sendJson;
    self->sendFile = impl_sendFile;
    self->setHeader = impl_setHeader;
    self->redirect = impl_redirect;

    return self;
}