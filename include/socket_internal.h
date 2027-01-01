#ifndef SOCKET_INTERNAL_H
#define SOCKET_INTERNAL_H

#include "socket_base.h"
#include <netinet/in.h>

/* 라이브러리 내부용. 공개 API가 아니다. */

/* fd가 events(POLLIN, POLLOUT) 상태가 될 때까지 기다린다. 준비되면 0, 실패 -1(errno에 원인).
 * timeout_ms 동안 아무 변화가 없으면 ETIMEDOUT으로 실패한다. 0 이하면 제한 없이 기다린다.
 * 먼저 보낸 것을 상대가 받고 있으면 그때마다 시간을 새로 잰다.
 * 시그널이 와도 처음부터 다시 재지 않는다. 잘못된 fd는 기다리지 않고 실패한다. */
int Socket_wait_ready(int fd, short events, int timeout_ms);

/* connect를 이미 시작한 TCP 소켓의 접속이 끝날 때까지 기다린다. 성공 0, 실패 -1(errno에 원인).
 * timeout_ms는 Socket_wait_ready와 같다. 제한이 없어도 접속이 성공하거나, 거부되거나,
 * 운영체제의 접속 제한 시간이 지나면 끝난다. */
int Socket_wait_connected(int fd, int timeout_ms);

/* 블로킹 방식으로 바꾼다. 성공 0, 실패 -1(errno). */
int Socket_set_blocking(int fd);

/* 논블로킹 방식으로 바꾼다. 성공 0, 실패 -1(errno). */
int Socket_set_nonblocking(int fd);

/* new_SslClient와 같고, 접속(주소마다)과 핸드셰이크에서 기다리는 시간을 제한한다.
 * timeout_ms는 Socket_wait_ready와 같다. 실패하면 NULL이고 errno에 원인이 있다. */
Socket* SslClient_connect(const char* host, int port, int timeout_ms);

/* IPv4 주소나 이름을 주소로 바꾼다. 성공 0, 실패 -1(errno).
 * 바꾸지 못하면 반드시 실패한다. 실패를 무시하면 0.0.0.0(모든 주소)이 된다.
 * "localhost"는 조회하지 않고 항상 127.0.0.1이다.
 * 그 밖의 이름은 조회하므로 그동안 멈출 수 있다. 주소가 여러 개면 첫 번째를 쓴다. */
int Socket_resolve_ipv4(const char* host, struct in_addr* out);

#endif /* SOCKET_INTERNAL_H */
