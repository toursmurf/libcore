#ifndef UDP_SOCKET_H
#define UDP_SOCKET_H

#include "socket_base.h"

// UDP는 별도의 하위 메서드 없이 Socket 베이스의 통합 능력을 100% 활용
typedef struct UdpSocket {
    Socket base;
} UdpSocket;

/* 받을 주소를 정해 UDP 소켓을 연다. 실패하면 NULL이고 errno에 원인이 남는다.
 * host: IPv4 주소나 이름. NULL과 "0.0.0.0"은 모든 주소다. "localhost"는 항상 127.0.0.1이다.
 *       빈 문자열과 주소로 바꾸지 못하는 값은 실패다. */
UdpSocket* new_UdpServer(const char* host, int port);
UdpSocket* new_UdpClient(void);
UdpSocket* new_UdpSocket_from_fd(int fd);

const Class* udp_socket_class_ptr(void);

#endif
