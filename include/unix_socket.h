#ifndef UNIX_SOCKET_H
#define UNIX_SOCKET_H

#include "socket_base.h"
#include <sys/un.h>

/* 직접 할당하거나 스택에 두지 않는다. 아래 new_ 함수로만 만든다 */
typedef struct UnixSocket {
    Socket base;
    char bound_path[108]; // 👈 [수정] bind한 경로를 기억해야 나중에 unlink 합니다!
    /* path는 NULL이거나 sizeof(sockaddr_un.sun_path)바이트 이상이어야 한다 (Linux 108, macOS 104).
     * 크기를 받는 인자가 없어서, 더 작은 버퍼는 라이브러리가 막지 못한다 */
    struct UnixSocket* (*accept)(struct UnixSocket* self, char* path);
} UnixSocket;

/* 닫거나 해제할 때 이 객체가 만든 소켓 파일을 지운다. 다음 경우에는 파일이 남을 수 있다:
 * 상대 경로로 만든 뒤 작업 폴더를 바꾼 경우, 만든 프로세스가 아닌 곳에서 닫은 경우 */
UnixSocket* new_UnixServer(const char* path);
UnixSocket* new_UnixClient(const char* path);
UnixSocket* new_UnixSocket_from_fd(int fd);

const Class* unix_socket_class_ptr(void);

#endif
