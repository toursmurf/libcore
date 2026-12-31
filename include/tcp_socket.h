#ifndef TCP_SOCKET_H
#define TCP_SOCKET_H

#include "socket_base.h"

typedef struct TcpSocket {
    Socket base;
    struct TcpSocket* (*accept)(struct TcpSocket* self, char* ip, int* port);
} TcpSocket;

/* 서버를 연다. 실패하면 NULL이고 errno에 원인이 남는다.
 * host: 연결을 받을 IPv4 주소나 이름. NULL과 "0.0.0.0"은 모든 주소다.
 *       "localhost"는 항상 127.0.0.1이다. 빈 문자열과 주소로 바꾸지 못하는 값은 실패다. */
TcpSocket* new_TcpServer(const char* host, int port);

/* 접속을 시작한 논블로킹 소켓을 돌려준다. 접속이 끝났다는 뜻은 아니다.
 * 접속까지 마친 소켓이 필요하면 createSyncClient를 쓴다.
 * host: 접속할 IPv4 주소나 이름. NULL이면 접속하지 않은 소켓을 돌려준다.
 *       이름은 조회하는 동안 멈출 수 있으므로 EventLoop 안에서는 주소를 쓴다. */
TcpSocket* new_TcpClient(const char* host, int port);
TcpSocket* new_TcpSocket_from_fd(int fd);
const Class* tcp_socket_class_ptr(void);
#endif