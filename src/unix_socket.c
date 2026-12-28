#define _GNU_SOURCE 
#include "unix_socket.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h> /*  [패치] fcntl 추가 */
#include <stdbool.h>
#include <stddef.h>
#include <sys/stat.h>

/* 공개 구조체는 그대로 두고, bind로 만든 소켓 파일을 알아볼 정보만 뒤에 붙인다.
 * UnixSocket은 모두 new_UnixSocket_from_fd에서 할당한다 */
typedef struct {
    UnixSocket pub;
    void (*base_close)(Socket* s);
    bool  owns_file;
    dev_t dev;
    ino_t ino;
    pid_t pid;
} UnixSocketImpl;

/* bound_path가 어떤 소켓 경로보다도 작지 않은지 컴파일할 때 확인한다 (작으면 배열 크기가 -1이 됨) */
typedef char bound_path_holds_any_socket_path[
    sizeof(((UnixSocket*)0)->bound_path) >= sizeof(((struct sockaddr_un*)0)->sun_path) ? 1 : -1];

/* 주소에 다 들어가지 않는 경로는 자르지 않고 거부한다.
 * 빈 경로도 거부한다. Linux에서는 파일이 아닌 추상 소켓이 된다 */
static int set_address(struct sockaddr_un* addr, const char* path) {
    size_t len = strlen(path);
    if (len == 0) {
        errno = EINVAL;
        return -1;
    }
    if (len >= sizeof(addr->sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path, path, len);
    return 0;
}

/* 이 객체가 bind로 만든 파일일 때만 지운다. 같은 경로를 다른 서버가 이어받았거나
 * fork한 자식이 부른 경우에는 남긴다. 닫기 전에 불러야 inode가 재사용되지 않는다.
 * 확인하지 못하면(이미 없거나 권한이 없으면) 지우지 않고, 호출자의 errno를 바꾸지 않는다 */
static void remove_socket_file(UnixSocketImpl* self) {
    struct stat st;
    int err = errno;
    if (!self->owns_file) return;
    self->owns_file = false;
    if (self->pid == getpid() && lstat(self->pub.bound_path, &st) == 0 &&
        st.st_dev == self->dev && st.st_ino == self->ino) {
        unlink(self->pub.bound_path);
    }
    errno = err;
}

static void UnixSocket_close_impl(Socket* s) {
    if (!s) return;
    UnixSocketImpl* self = (UnixSocketImpl*)s;
    remove_socket_file(self);
    self->base_close(s);
}

// [1] 시그니처 수정: Object* 로 고정 (경고 해결)
static void UnixSocket_finalize(Object* obj) {
    Socket_finalize(obj);
}

static const Class _unixSocketClass = {
		.name =  "UnixSocket",
		.size = sizeof(UnixSocket),
    .finalize = UnixSocket_finalize
};

const Class* unix_socket_class_ptr(void) {
    return &_unixSocketClass;
}

// ----------------------------------------------------------------------------
// [VTable 구현부]
// ----------------------------------------------------------------------------

static int UnixSocket_bind_impl(Socket* s, const char* path, int port) {
    (void)port;
    if (!s || !path) return -1;
    UnixSocketImpl* self = (UnixSocketImpl*)s;

    /* 이미 bind했으면 아래에서 자기 파일부터 지우게 되므로 여기서 끝낸다 */
    if (self->pub.bound_path[0] != '\0') {
        errno = EINVAL;
        return -1;
    }

    struct sockaddr_un addr;
    if (set_address(&addr, path) != 0) return -1;

    /* 전에 남은 소켓 파일만 지운다. 일반 파일이면 bind가 실패하게 둔다 */
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode)) unlink(path);

    int ret = bind(s->fd, (struct sockaddr*)&addr, sizeof(addr));

    if (ret == 0) {
        // 성공 시 나중에 지우기 위해 경로 저장
        memcpy(self->pub.bound_path, addr.sun_path, sizeof(addr.sun_path));
        if (lstat(path, &st) == 0) {
            self->dev = st.st_dev;
            self->ino = st.st_ino;
            self->pid = getpid();
            self->owns_file = true;
        }
    }
    return ret;
}

static int UnixSocket_listen_impl(Socket* s, int backlog) {
    if (!s) return -1;
    return listen(s->fd, (backlog > 0) ? backlog : TCP_BACKLOG);
}

static int UnixSocket_connect_impl(Socket* s, const char* path, int port) {
    (void)port;
    if (!s || !path) return -1;

    struct sockaddr_un addr;
    if (set_address(&addr, path) != 0) return -1;

    int res = connect(s->fd, (struct sockaddr*)&addr, sizeof(addr));
    if (res < 0 && errno == EINPROGRESS) return SOCKET_WOULD_BLOCK;
    return res;
}

// [수정] 인자 2개 명시 (UnixSocket*, char*)
static UnixSocket* UnixSocket_accept_impl(UnixSocket* self, char* path) {
    if (!self) return NULL;

    //  [수정 1]: Valgrind 경고 방어를 위해 메모리 공간 0으로 초기화!
    struct sockaddr_un addr = {0};
    socklen_t addr_len = sizeof(addr);

    /*  [패치] macOS 호환성을 위한 accept 분기 처리 */
    int c_fd = -1;
#if defined(__linux__) || defined(__gnu_linux__)
    c_fd = accept4(self->base.fd, (struct sockaddr*)&addr, &addr_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    c_fd = accept(self->base.fd, (struct sockaddr*)&addr, &addr_len);
    if (c_fd >= 0) {
        int flags = fcntl(c_fd, F_GETFL, 0);
        fcntl(c_fd, F_SETFL, flags | O_NONBLOCK);
    }
#endif
    if (c_fd < 0) return NULL;

    if (path) {
        //  [수정 2]: 클라이언트가 bind를 안 해서 이름이 없는 경우(unnamed) 방어
        /* 상대의 이름에는 끝에 '\0'이 없을 수 있다. 커널이 알려 준 길이와 버퍼 크기 안에서만 센다 */
        size_t off = offsetof(struct sockaddr_un, sun_path);
        size_t max = addr_len > off ? addr_len - off : 0;
        if (max > sizeof(addr.sun_path) - 1) max = sizeof(addr.sun_path) - 1;
        size_t len = strnlen(addr.sun_path, max);
        memcpy(path, addr.sun_path, len);
        path[len] = '\0';
    }

    UnixSocket* client = new_UnixSocket_from_fd(c_fd);
    if (!client) close(c_fd);
    return client;
}
// ----------------------------------------------------------------------------
// [팩토리 메서드]
// ----------------------------------------------------------------------------

UnixSocket* new_UnixSocket_from_fd(int fd) {
    if (fd < 0) return NULL;
    UnixSocketImpl* impl = (UnixSocketImpl*)calloc(1, sizeof(UnixSocketImpl));
    if (!impl) return NULL;
    UnixSocket* self = &impl->pub;

    // [수정] 인자 3개: SOCKET_UNIX 명시
    Socket_init_base(&self->base, fd, SOCKET_UNIX);

    self->base.base.type = &_unixSocketClass;

    self->base.bind    = UnixSocket_bind_impl;
    self->base.listen  = UnixSocket_listen_impl;
    self->base.connect = UnixSocket_connect_impl;
    impl->base_close   = self->base.close;
    self->base.close   = UnixSocket_close_impl;
    self->accept       = UnixSocket_accept_impl;

    return self;
}

UnixSocket* new_UnixServer(const char* path) {
    /*  [패치] macOS 호환성을 위한 socket 분기 처리 */
    int fd = -1;
#if defined(__linux__) || defined(__gnu_linux__)
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
#endif
    if (fd < 0) return NULL;

    UnixSocket* self = new_UnixSocket_from_fd(fd);
    if (!self) { close(fd); return NULL; }

    if (self->base.bind(&self->base, path, 0) != 0 ||
        self->base.listen(&self->base, TCP_BACKLOG) != 0) {
        RELEASE(self);
        return NULL;
    }
    return self;
}

UnixSocket* new_UnixClient(const char* path) {
    /*  [패치] macOS 호환성을 위한 socket 분기 처리 */
    int fd = -1;
#if defined(__linux__) || defined(__gnu_linux__)
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
#endif
    if (fd < 0) return NULL;

    UnixSocket* self = new_UnixSocket_from_fd(fd);
    if (!self) { close(fd); return NULL; }

    if (path) {
        int ret = self->base.connect(&self->base, path, 0);
        if (ret < 0 && ret != SOCKET_WOULD_BLOCK) {
            RELEASE(self);
            return NULL;
        }
    }
    return self;
}