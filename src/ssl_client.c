#define _GNU_SOURCE
#include "ssl_client.h"
#include "socket_internal.h"
#include <stdio.h>       /* snprintf 직접 사용 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#if OPENSSL_VERSION_NUMBER < 0x10100000L
static int g_ssl_initialized = 0;
static void init_legacy_ssl(void) {
    if (!g_ssl_initialized) {
        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_all_algorithms();
        g_ssl_initialized = 1;
    }
}
#endif

static int ssl_set_peer_name(SSL* ssl, const char* host) {
    unsigned char buf[sizeof(struct in6_addr)];
    int is_ip = inet_pton(AF_INET, host, buf) == 1 ||
                inet_pton(AF_INET6, host, buf) == 1;

#if defined(OPENSSL_VERSION_MAJOR) && OPENSSL_VERSION_MAJOR >= 4
    return is_ip ? SSL_set1_ipaddr(ssl, host)
                 : SSL_set1_dnsname(ssl, host);
#else
    (void)is_ip;
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    /* [A-1 Backlog] DNS/IP 검증 계약 정리는 VERIFY_PEER 작업 시 별도 진행 */
    return SSL_set1_host(ssl, host);
#else
    (void)ssl; (void)host;
    return 1;
#endif
#endif
}

static int ssl_tcp_connect(const char* host, int port, int timeout_ms) {
    if (!host || port <= 0 || port > 65535) {
        errno = EINVAL;
        return -1;
    }

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints = {0};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        errno = EADDRNOTAVAIL;
        return -1;
    }

    int fd = -1;
    int err = EADDRNOTAVAIL;
    for (struct addrinfo* p = res; p != NULL; p = p->ai_next) {
#if defined(__linux__) || defined(__gnu_linux__)
        fd = socket(p->ai_family,
                    p->ai_socktype | SOCK_CLOEXEC,
                    p->ai_protocol);
#else
        fd = socket(p->ai_family,
                    p->ai_socktype,
                    p->ai_protocol);
#endif
        if (fd < 0) {
            err = errno;
            continue;
        }

        /* 시간 제한은 주소마다 새로 잰다. 앞 주소가 답하지 않아도 다음 주소를 시도할 수 있다 */
        if (Socket_set_nonblocking(fd) == 0 &&
            (connect(fd, p->ai_addr, p->ai_addrlen) == 0 ||
             ((errno == EINPROGRESS || errno == EINTR) &&
              Socket_wait_connected(fd, timeout_ms) == 0))) {
            break;
        }

        err = errno;
        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    if (fd < 0) errno = err;
    return fd;
}

/* 핸드셰이크를 끝까지 진행한다. 성공 0, 실패 -1(errno에 원인) */
static int ssl_handshake(SSL* ssl, int fd, int timeout_ms) {
    for (;;) {
        /* 이 스레드에 남은 예전 오류가 있으면 SSL_get_error가 그것을 이번 결과로 본다 */
        ERR_clear_error();
        errno = 0;
        int r = SSL_connect(ssl);
        int sys_err = errno;
        if (r == 1) return 0;

        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            short ev = (e == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            if (Socket_wait_ready(fd, ev, timeout_ms) != 0) return -1;
            continue;
        }
        errno = (e == SSL_ERROR_SYSCALL && sys_err != 0) ? sys_err : EPROTO;
        return -1;
    }
}

static Socket* ssl_connect_fail(SslSocket* self, int err) {
    RELEASE(self);
    errno = err;
    return NULL;
}

Socket* SslClient_connect(const char* host, int port, int timeout_ms) {
    if (!host || port <= 0 || port > 65535) {
        errno = EINVAL;
        return NULL;
    }

#if OPENSSL_VERSION_NUMBER < 0x10100000L
    init_legacy_ssl();
#endif

    int fd = ssl_tcp_connect(host, port, timeout_ms);
    if (fd < 0) return NULL;

    /*
     * TCP connect 성공 후 SslSocket 객체 조기 생성
     * 객체 생성 전 calloc 실패 시에만 수동 close(fd) (ARC 등록 전)
     */
    SslSocket* self = (SslSocket*)calloc(1, sizeof(SslSocket));
    if (!self) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }

    /*
     * 이 시점부터 fd ownership은 SslSocket(self)가 가짐
     * 이후 모든 실패 경로는 RELEASE(self) 뒤 errno 복원으로 통일
     */
    SslSocket_init_base(self, fd);

    /* [Patch V4] Silent Truncation 원천 차단 (Atomic Reject) */
    if (host) {
        int n = snprintf(self->host, sizeof(self->host), "%s", host);
        if (n < 0 || (size_t)n >= sizeof(self->host)) {
            return ssl_connect_fail(self, ENAMETOOLONG);
        }
    }

    /* self->ctx 바로 멤버에 저장 */
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    self->ctx = SSL_CTX_new(SSLv23_client_method());
#else
    self->ctx = SSL_CTX_new(TLS_client_method());
#endif

    if (!self->ctx) {
        return ssl_connect_fail(self, ENOMEM);
    }

#if OPENSSL_VERSION_NUMBER < 0x10100000L
    SSL_CTX_set_options(self->ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1);
#else
    SSL_CTX_set_min_proto_version(self->ctx, TLS1_2_VERSION);
#endif

    /* VERIFY_PEER는 이번 범위에서 제외 */
    SSL_CTX_set_verify(self->ctx, SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_default_verify_paths(self->ctx);

    /* self->ssl 바로 멤버에 저장 */
    self->ssl = SSL_new(self->ctx);
    if (!self->ssl) {
        return ssl_connect_fail(self, ENOMEM);
    }

    /*
     * A-1 계약: SslSocket owns fd / SSL/BIO borrows fd
     * SSL_set_fd 실패 시 RELEASE
     */
    if (SSL_set_fd(self->ssl, fd) != 1) {
        return ssl_connect_fail(self, EPROTO);
    }

    /* SNI 실패 시 RELEASE */
    if (SSL_set_tlsext_host_name(self->ssl, host) != 1) {
        return ssl_connect_fail(self, EPROTO);
    }

    /* peer_name 반환값 검사: 1이 아니면 RELEASE */
    if (ssl_set_peer_name(self->ssl, host) != 1) {
        return ssl_connect_fail(self, EPROTO);
    }

    /* SSL_connect 실패 시 RELEASE */
    if (ssl_handshake(self->ssl, fd, timeout_ms) != 0) {
        int err = errno;
        return ssl_connect_fail(self, err);
    }

    return &self->base;
}

SslSocket* new_SslClient(const char* host, int port) {
    return (SslSocket*)SslClient_connect(host, port, 0);
}
