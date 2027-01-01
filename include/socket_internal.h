#ifndef SOCKET_INTERNAL_H
#define SOCKET_INTERNAL_H

#include "socket_base.h"
#include <netinet/in.h>

/* 라이브러리 내부용. 공개 API가 아니다. */

/* connect를 이미 시작한 TCP 소켓의 접속이 끝날 때까지 기다린다. 성공 0, 실패 -1(errno에 원인).
 * 잘못된 fd는 기다리지 않고 실패한다. 접속이 성공하거나, 거부되거나,
 * 운영체제의 접속 제한 시간이 지나면 끝난다. 시그널로는 끝나지 않는다. */
int Socket_wait_connected(int fd);

/* 블로킹 방식으로 바꾼다. 성공 0, 실패 -1(errno). */
int Socket_set_blocking(int fd);

/* 논블로킹 방식으로 바꾼다. 성공 0, 실패 -1(errno). */
int Socket_set_nonblocking(int fd);

/* IPv4 주소나 이름을 주소로 바꾼다. 성공 0, 실패 -1(errno).
 * 바꾸지 못하면 반드시 실패한다. 실패를 무시하면 0.0.0.0(모든 주소)이 된다.
 * "localhost"는 조회하지 않고 항상 127.0.0.1이다.
 * 그 밖의 이름은 조회하므로 그동안 멈출 수 있다. 주소가 여러 개면 첫 번째를 쓴다. */
int Socket_resolve_ipv4(const char* host, struct in_addr* out);

#endif /* SOCKET_INTERNAL_H */
