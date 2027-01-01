#ifndef HTTP_TRANSPORT_INTERNAL_H
#define HTTP_TRANSPORT_INTERNAL_H

#include "http_transport.h"

/* 라이브러리 내부용. 공개 API가 아니다. */

/* HttpTransport_connect와 같고, 접속부터 송수신까지 아무것도 오가지 않는 시간을 timeout_ms로 제한한다.
 * 0 이하면 제한이 없다. 시간이 지나면 errno(접속)나 io_errno(송수신)가 ETIMEDOUT이다.
 * 소켓은 논블로킹 방식이다. */
HttpTransport* HttpTransport_connect_timeout(const char* url, int timeout_ms);

#endif /* HTTP_TRANSPORT_INTERNAL_H */
