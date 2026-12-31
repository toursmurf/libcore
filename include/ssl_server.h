#ifndef SSL_SERVER_H
#define SSL_SERVER_H

#include "ssl_socket.h"

/**
 * [SslServer]
 * 용도: HTTPS 서버
 * - bind() + listen()
 * - cert/key PEM 파일 필요
 * - ctx 소유권: new_SslServer() 가 생성/보유
 *
 * accept 후 반드시 SslSocket_accept() 호출!!
 * → SSL_CTX_up_ref() + SSL_new() + SSL_accept() 수행
 *
 * host: 연결을 받을 IPv4 주소나 이름. NULL이면 127.0.0.1(이 컴퓨터에서만 접속).
 *       밖에서도 받으려면 "0.0.0.0"을 쓴다. TCP, UDP 서버의 NULL과 다르다.
 *       "localhost"는 항상 127.0.0.1. 빈 문자열과 주소로 바꾸지 못하는 값은 실패(NULL).
 */
SslSocket* new_SslServer(const char* host, int port,
                         const char* cert, const char* key);

/**
 * [SslSocket_accept]
 * 서버 accept 이후 클라이언트 SslSocket 생성
 *
 * SSL_CTX Ownership:
 * SSL_CTX_up_ref(server->ctx) 호출
 * → 클라이언트 finalize 시 SSL_CTX_free() 안전!!
 * → 서버 ctx 먼저 해제되는 문제 방지!!
 */
SslSocket* SslSocket_accept(SslSocket* server);

#endif /* SSL_SERVER_H */