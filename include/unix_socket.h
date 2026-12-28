#ifndef UNIX_SOCKET_H
#define UNIX_SOCKET_H

#include "socket_base.h"
#include <sys/un.h>

typedef struct UnixSocket {
    Socket base;
    char bound_path[108]; // 👈 [수정] bind한 경로를 기억해야 나중에 unlink 합니다!
    /* path는 NULL이거나 sizeof(sockaddr_un.sun_path)바이트 이상이어야 한다 (Linux 108, macOS 104).
     * 크기를 받는 인자가 없어서, 더 작은 버퍼는 라이브러리가 막지 못한다 */
    struct UnixSocket* (*accept)(struct UnixSocket* self, char* path);
} UnixSocket;

UnixSocket* new_UnixServer(const char* path);
UnixSocket* new_UnixClient(const char* path);
UnixSocket* new_UnixSocket_from_fd(int fd);

const Class* unix_socket_class_ptr(void);

#endif
