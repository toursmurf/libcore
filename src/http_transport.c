#define _GNU_SOURCE
#include "http_transport_internal.h"
#include "socket_internal.h"
#include "ssl_client.h"
#include "tcp_socket.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>

HttpTransport* HttpTransport_connect_timeout(const char* url, int timeout_ms) {
    if (!url) return NULL;

    HashMap* url_info = parse_url(url);
    if (!url_info) return NULL;

    const char* scheme = hashmap_get_str(url_info, "scheme");
    const char* host = hashmap_get_str(url_info, "host");
    const char* port_str = hashmap_get_str(url_info, "port");
    const char* path = hashmap_get_str(url_info, "path");

    if (!scheme || !host) {
        RELEASE((Object*)url_info);
        return NULL;
    }

    /* [URL-1] atoi 제거: absent → 기본 포트, explicit → strict 검증, invalid → 즉시 실패
     *   - port_str == NULL : URL에 포트 없음 (parse_url URL-1 계약) → 80/443
     *   - port_str != NULL : ":0", ":-1", ":+80", ":aacc", ":", ":65536" 등은 전부 reject */
    int port = 0;
    if (!port_str) {
        port = (strcasecmp(scheme, "https") == 0) ? 443 : 80;
    }else if (!parse_port_strict(port_str, &port)) {
       RELEASE((Object*)url_info);
       return NULL;
    }

    Socket* sock = NULL;
    if (strcasecmp(scheme, "https") == 0) {
        sock = SslClient_connect(host, port, timeout_ms);
    } else if (strcasecmp(scheme, "http") == 0) {
        sock = (Socket*)new_TcpClient(host, port);
    }

    if (!sock) {
        int err = errno;
        RELEASE((Object*)url_info);
        errno = err;
        return NULL;
    }

    /* new_TcpClient는 접속을 시작만 한다. 끝나기 전에 보내면 macOS에서는 바로 실패한다.
     * SslClient_connect는 접속을 마친 소켓을 돌려주므로 바로 통과한다. */
    if (Socket_wait_connected(sock->fd, timeout_ms) != 0) {
        int err = errno;
        RELEASE((Object*)sock);
        RELEASE((Object*)url_info);
        errno = err;
        return NULL;
    }

    HttpTransport* transport = (HttpTransport*)calloc(1, sizeof(HttpTransport));
    if (transport) {
        transport->sock = sock;
        transport->timeout_ms = timeout_ms;
        transport->host = strdup(host);
        transport->path = strdup((path && strlen(path) > 0) ? path : "/");
        transport->port = port;
        strncpy(transport->scheme, scheme, sizeof(transport->scheme) - 1);
        transport->read_pos = 0;
        transport->read_end = 0;
        if (!transport->host || !transport->path) {
            HttpTransport_close(transport);
            transport = NULL;
        }
    } else {
        RELEASE((Object*)sock);
    }

    RELEASE((Object*)url_info);
    if (!transport) errno = ENOMEM;
    return transport;
}

HttpTransport* HttpTransport_connect(const char* url) {
    HttpTransport* transport = HttpTransport_connect_timeout(url, 0);
    if (transport && Socket_set_blocking(transport->sock->fd) != 0) {
        int err = errno;
        HttpTransport_close(transport);
        errno = err;
        return NULL;
    }
    return transport;
}

/* recv/send가 0이나 -1을 돌려줄 때 errno를 바꾸지 않는 경우가 있다(EOF, 이미 닫힌 소켓).
 * 그래서 호출하기 전에 errno를 0으로 두고, 다시 시도할지는 반환값으로 먼저 판단한다.
 * 다시 시도하지 않고 끝낼 때는 그때의 errno를 io_errno에 남긴다. */
static bool should_retry(HttpTransport* self, ssize_t n, short events) {
    if (n == -1 && errno == EINTR) {
        return true;
    }
    if (n == SOCKET_WOULD_BLOCK) {
        if (((Object*)self->sock)->type == ssl_socket_class_ptr()) {
            SSL* ssl = ((SslSocket*)self->sock)->ssl;
            if (ssl) {
                if (SSL_want_write(ssl)) events = POLLOUT;
                else if (SSL_want_read(ssl)) events = POLLIN;
            }
        }
        if (Socket_wait_ready(self->sock->fd, events, self->timeout_ms) == 0) {
            return true;
        }
    }
    self->io_errno = errno;
    return false;
}

ssize_t HttpTransport_send(HttpTransport* self, const void* buf, size_t len) {
    if (!self || !self->sock || !buf || len == 0) return 0;
    size_t total_sent = 0;
    const char* ptr = (const char*)buf;
    while (total_sent < len) {
        errno = 0;
        ssize_t n = self->sock->send(self->sock, ptr + total_sent, len - total_sent, NULL, 0);
        if (n <= 0) {
            if (should_retry(self, n, POLLOUT)) continue;
            return -1;
        }
        total_sent += n;
    }
    return (ssize_t)total_sent;
}

ssize_t HttpTransport_recv(HttpTransport* self, void* buf, size_t len) {
    if (!self || !self->sock || !buf || len == 0) return -1;
    while (1) {
        errno = 0;
        ssize_t n = self->sock->recv(self->sock, buf, len, NULL, NULL);
        if (n <= 0) {
            if (should_retry(self, n, POLLIN)) continue;
            return -1;
        }
        return n;
    }
}

int HttpTransport_getc(HttpTransport* self) {
    if (!self || !self->sock) return -1;
    if (self->read_pos >= self->read_end) {
        self->read_pos = 0;
        while (1) {
            errno = 0;
            self->read_end = self->sock->recv(self->sock, self->read_buf, sizeof(self->read_buf), NULL, NULL);
            if (self->read_end <= 0) {
                if (should_retry(self, self->read_end, POLLIN)) continue;
                return -1;
            }
            break;
        }
    }
    return (unsigned char)self->read_buf[self->read_pos++];
}

/* =========================================================
 * [HTTP-2B-2C V2.1] recv_line callee hardening
 * ========================================================= */
int HttpTransport_recv_line(HttpTransport* self, char* line_buf, int max_len) {
    int consumed = 0;
    int out_len = 0;

    if (!line_buf) return -1;

    if (max_len >= 1) {
        line_buf[0] = '\0';
    }

    if (!self || max_len < 2) {
        return -1;
    }

    while (consumed < max_len - 1) {
        int c = HttpTransport_getc(self);

        if (c < 0) {
            goto fail;
        }

        consumed++;

        /* Embedded NUL: wire != C string */
        if (c == '\0') {
            goto fail;
        }

        /* Bare LF is intentionally accepted. */
        if (c == '\n') {
            line_buf[out_len] = '\0';
            return consumed;
        }

        if (c == '\r') {
            /*
             * CR itself consumed the final byte in the input window.
             * Do not read/peek beyond max_len - 1.
             */
            if (consumed >= max_len - 1) {
                goto fail;
            }

            int next_c = HttpTransport_getc(self);
            if (next_c < 0) {
                goto fail;
            }

            consumed++;

            /* A CR not immediately followed by LF is invalid. */
            if (next_c != '\n') {
                goto fail;
            }

            line_buf[out_len] = '\0';
            return consumed;
        }

        line_buf[out_len++] = (char)c;
    }

fail:
    line_buf[0] = '\0';
    return -1;
}

void HttpTransport_close(HttpTransport* self) {
    if (!self) return;
    if (self->sock) {
        /* 블로킹이면 TLS를 닫을 때 상대의 종료 알림을 끝없이 기다린다.
         * 논블로킹으로 바꾸지 못했을 때만 종료 알림 교환을 건너뛴다. */
        if (Socket_set_nonblocking(self->sock->fd) != 0 &&
            ((Object*)self->sock)->type == ssl_socket_class_ptr()) {
            SslSocket* ssl_sock = (SslSocket*)self->sock;
            if (ssl_sock->ssl) {
                SSL_set_shutdown(ssl_sock->ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
            }
        }
        RELEASE((Object*)self->sock);
    }
    if (self->host) free(self->host);
    if (self->path) free(self->path);
    free(self);
}