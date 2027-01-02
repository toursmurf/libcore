#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include "object.h"
#include "string_obj.h"
#include "hashmap.h"
#include "arraylist.h"
#include "event_loop.h"
#include <stddef.h>
#include <stdbool.h>

typedef struct HttpMultipartFile {
    Object base;
    String* filename;
    String* content_type;
    void* data;
    size_t size;
} HttpMultipartFile;

/* data를 복사해 메모리에 든 파일을 만들고, size가 0이면 빈 파일이다.
 * data가 NULL이면 보낼 때 filename을 이 컴퓨터의 파일 경로로 보고 그 내용을 읽어 보낸다.
 * 그러므로 외부에서 받은 이름을 쓸 때는 data를 NULL로 넘기지 않는다. */
HttpMultipartFile* new_HttpMultipartFile(const char* filename, const char* content_type, const void* data, size_t size);

/* 쿠키의 전송 범위(domain):
 *   "host"  - 그 호스트에만 보낸다 (Domain 속성 없이 서버에서 받은 쿠키 포함; 전에는 NULL이었음).
 *   ".host" - 그 도메인과 모든 하위 도메인에 보낸다.
 *   NULL    - 프로그램이 직접 넣은 쿠키로 모든 호스트에 보낸다. */
typedef struct HttpCookie {
    Object base;
    char* name;
    char* value;
    char* domain;
    char* path;
    bool secure;
    bool http_only;
} HttpCookie;

HttpCookie* new_HttpCookie(const char* raw_str);

typedef struct {
    /* 아무것도 오가지 않는 채로 기다리는 시간의 한도(ms). 기본 30000, 0 이하면 한도 없음.
     * 접속(주소마다), TLS 핸드셰이크, 송신, 수신에서 무엇이든 오갈 때마다 새로 잰다.
     * 요청 전체에 걸리는 시간의 한도가 아니며, 이름 조회에 걸리는 시간은 들어가지 않는다. */
    int timeout_ms;
    int max_redirects;
    bool follow_redirects;
    bool enable_compression;
    bool expect_100_continue;
} HttpClientOptions;

typedef enum { PAYLOAD_NONE, PAYLOAD_FORM, PAYLOAD_JSON, PAYLOAD_RAW, PAYLOAD_MULTIPART } PayloadType;

typedef struct {
    const char* method;
    const char* url;
    PayloadType payload_type;
    HashMap* data;
    HashMap* files;
    const void* raw_body;
    size_t raw_body_len;
    const char* raw_content_type;
} HttpClientRequest;

typedef struct HttpClientResponse {
    Object base;
    int status_code;
    HashMap* headers;
    ArrayList* cookies;
    char* body;
    size_t body_len;
} HttpClientResponse;

HttpClientResponse* new_HttpClientResponse(void);

typedef struct HttpClient HttpClient;
struct HttpClient {
    Object base;
    EventLoop* loop;
    HttpClientOptions options;
    HashMap* default_headers;
    ArrayList* cookie_jar;

    /* 요청을 보내고 [OWNED] 응답 객체를 돌려준다. 호출자가 RELEASE를 한 번 한다.
     * NULL은 응답을 끝까지 받지 못했다는 뜻이다. 시간이 지나서 그만두었으면 errno가 ETIMEDOUT이다
     * (다른 실패와 구분하려면 호출하기 전에 errno를 0으로 둔다). 리다이렉트를 끝까지 따라가지 못하면
     * 3xx 응답이 돌아올 수 있으므로 성공 여부는 status_code로 판단한다. */
    HttpClientResponse* (*execute)(HttpClient* self, HttpClientRequest* req);

    HttpClientResponse* (*GET)   (HttpClient* self, const char* url, HashMap* query_params);
    HttpClientResponse* (*POST)  (HttpClient* self, const char* url, HashMap* data, PayloadType type);
    HttpClientResponse* (*PUT)   (HttpClient* self, const char* url, HashMap* data, PayloadType type);
    HttpClientResponse* (*DELETE)(HttpClient* self, const char* url);
    HttpClientResponse* (*POST_RAW)(HttpClient* self, const char* url, const void* body, size_t body_len, const char* content_type);
    HttpClientResponse* (*POST_MULTIPART)(HttpClient* self, const char* url, HashMap* data, HashMap* files);

    /* 리다이렉트로 출처(스킴·호스트·포트)가 바뀌면 setHeader·setBearerToken으로 설정한
     * Authorization, Proxy-Authorization, Cookie 헤더는 전송에서 제외한다
     * (단, 같은 호스트의 http:80 → https:443 이동은 유지하며 default_headers 원본은 바꾸지 않는다).
     * X-API-Key 등 사용자 정의 비밀 헤더는 이름으로 구분할 수 없어 그대로 전송된다. */
    /* setHeader는 이름의 대소문자를 구분하지 않으며 같은 이름의 헤더를 새 값으로 바꾼다.
     * 이름이 잘못되었으면 아무것도 바꾸지 않는다. 값에 줄바꿈 같은 제어문자가 있거나 메모리가
     * 모자라면 새 값을 넣지 않고 옛 값도 남기지 않으며, 값이 NULL이면 지우기만 한다.
     * 실패하면 errno가 EINVAL이나 ENOMEM이다 (확인하려면 호출하기 전에 errno를 0으로 둔다). */
    void (*setHeader)(HttpClient* self, const char* key, const char* value);
    /* Authorization을 새 Bearer 토큰으로 바꾼다. token이 NULL이면 지우기만 하고, 빈 문자열이면 EINVAL이다.
     * 실패하면 setHeader와 같이 옛 토큰도 남지 않는다. 그러므로 실패하면 다음 요청은 인증 없이 나간다. */
    void (*setBearerToken)(HttpClient* self, const char* token);
};

HttpClient* new_HttpClient(EventLoop* loop);

void execute_step7_wireless_control(EventLoop* loop);

#endif /* HTTP_CLIENT_H */