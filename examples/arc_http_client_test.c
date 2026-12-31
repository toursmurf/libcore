/**
 * @file test_http_client.c
 * @brief libcore HttpClient 종합 검증 테스트 수트
 *
 * 검증 항목:
 *   TEST 1 — HTTPS GET + 302 리다이렉트 + Cookie Jar 수집
 *   TEST 2 — POST_RAW JSON 페이로드 + Content-Length 검증
 *   TEST 3 — update_cookie_jar 중복 방지 (session_token 단일 유지 및 값 갱신)
 *   TEST 4 — 다음 요청에 Cookie 헤더 자동 송신 검증
 *
 * 컴파일:
 *   gcc -o test_http test_http_client.c -lcore -luring -lssl -lcrypto -lpthread
 *
 * @note TEST 1/3/4 는 c1, TEST 2 는 c2 — 상태 간섭 차단
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "libcore.h"

/* ── 단언 매크로 ─────────────────────────────────────────────────
 * 조건 불충족 시 메시지 출력 후 지정 라벨로 점프.
 * 자원 해제는 호출 측 cleanup 라벨에서 일괄 처리.
 * ───────────────────────────────────────────────────────────── */
#define ASSERT(cond, msg, label) \
    do { \
        if (!(cond)) { \
            printf("  [FAIL] %s\n\n", msg); \
            goto label; \
        } \
    } while (0)

static int total = 0;
static int passed = 0;

/* 테스트 결과 집계 */
#define TEST_PASS(name) \
    do { total++; passed++; printf("  => [%s] PASS\n\n", name); } while(0)
#define TEST_FAIL(name) \
    do { total++;          printf("  => [%s] FAIL\n\n", name); } while(0)

#define TEST_TARGET_HOST "postman-echo.com"
#define TEST_TARGET_PORT "443"
#define REACH_ADDR_TIMEOUT_MS 5000
#define EXIT_NET_UNREACHABLE 77

typedef enum {
    REACH_OK = 0,
    REACH_UNREACHABLE = 1,
    REACH_LOCAL_ERR = 2
} ReachStatus;

static bool reach_monotonic_ms(int64_t* out_ms) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return false;
    }
    *out_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
    return true;
}

static bool is_local_connect_errno(int err) {
    return err == ENOMEM || err == ENOBUFS || err == EMFILE || err == ENFILE ||
           err == EBADF || err == ENOTSOCK || err == EFAULT || err == EINVAL;
}

static bool is_network_system_errno(int err) {
    return err == ENETDOWN || err == ENETUNREACH || err == EHOSTDOWN ||
           err == EHOSTUNREACH || err == ECONNREFUSED || err == ETIMEDOUT ||
           err == ECONNRESET || err == EADDRNOTAVAIL ||
           err == EAGAIN || err == EWOULDBLOCK || err == ENOENT;
}

/* libcore를 쓰지 않고 대상 호스트의 443 포트 TCP 접속 가능 여부를 확인한다.
 * 소켓 생성 실패·메모리 부족 같은 로컬 시스템 오류는 REACH_LOCAL_ERR로 구분해
 * 네트워크 미접속(77)으로 가리지 않고 실패(1)로 종료되게 한다. */
static ReachStatus check_site_reachability(const char* host, const char* port, int timeout_ms) {
    if (!host || !port || timeout_ms <= 0) return REACH_LOCAL_ERR;

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    struct addrinfo* res = NULL;
    errno = 0;
    int gai_rc = getaddrinfo(host, port, &hints, &res);
    if (gai_rc != 0) {
        int saved_err = errno;
        if (gai_rc == EAI_MEMORY || gai_rc == EAI_BADFLAGS ||
            gai_rc == EAI_FAMILY || gai_rc == EAI_SOCKTYPE ||
            gai_rc == EAI_SERVICE) {
            return REACH_LOCAL_ERR;
        }
#ifdef EAI_OVERFLOW
        if (gai_rc == EAI_OVERFLOW) return REACH_LOCAL_ERR;
#endif
        if (gai_rc == EAI_SYSTEM && !is_network_system_errno(saved_err)) {
            return REACH_LOCAL_ERR;
        }
        return REACH_UNREACHABLE;
    }
    if (!res) {
        return REACH_UNREACHABLE;
    }

    int tried_connect = 0;
    for (struct addrinfo* p = res; p != NULL; p = p->ai_next) {
        int fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            if (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT) {
                continue;
            }
            freeaddrinfo(res);
            return REACH_LOCAL_ERR;
        }

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            freeaddrinfo(res);
            return REACH_LOCAL_ERR;
        }

        int64_t start_ms = 0;
        if (!reach_monotonic_ms(&start_ms)) {
            close(fd);
            freeaddrinfo(res);
            return REACH_LOCAL_ERR;
        }
        int64_t deadline_ms = start_ms + (int64_t)timeout_ms;
        tried_connect++;

        int cr = connect(fd, p->ai_addr, p->ai_addrlen);
        if (cr == 0) {
            close(fd);
            freeaddrinfo(res);
            return REACH_OK;
        }

        if (errno != EINPROGRESS && errno != EINTR) {
            int cerr = errno;
            close(fd);
            if (is_local_connect_errno(cerr)) {
                freeaddrinfo(res);
                return REACH_LOCAL_ERR;
            }
            continue;
        }

        for (;;) {
            int64_t now_ms = 0;
            if (!reach_monotonic_ms(&now_ms)) {
                close(fd);
                freeaddrinfo(res);
                return REACH_LOCAL_ERR;
            }
            int64_t rem_ms = deadline_ms - now_ms;
            if (rem_ms <= 0) {
                break;
            }
            int wait_ms = (rem_ms > (int64_t)INT_MAX) ? INT_MAX : (int)rem_ms;

            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;

            int pr = poll(&pfd, 1, wait_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                close(fd);
                freeaddrinfo(res);
                return REACH_LOCAL_ERR;
            }
            if (pr == 0) {
                break;
            }
            if (pfd.revents & POLLNVAL) {
                close(fd);
                freeaddrinfo(res);
                return REACH_LOCAL_ERR;
            }

            int so_err = 0;
            socklen_t slen = (socklen_t)sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0) {
                close(fd);
                freeaddrinfo(res);
                return REACH_LOCAL_ERR;
            }
            if (so_err == 0 && !(pfd.revents & POLLERR)) {
                close(fd);
                freeaddrinfo(res);
                return REACH_OK;
            }
            if (is_local_connect_errno(so_err)) {
                close(fd);
                freeaddrinfo(res);
                return REACH_LOCAL_ERR;
            }
            break;
        }

        close(fd);
    }

    freeaddrinfo(res);
    return (tried_connect > 0) ? REACH_UNREACHABLE : REACH_LOCAL_ERR;
}

static int count_cookie_by_name(ArrayList* jar, const char* name, const char** out_val) {
    if (out_val) *out_val = NULL;
    if (!jar || !name) return 0;

    int count = 0;
    int sz = jar->getSize(jar);
    for (int i = 0; i < sz; i++) {
        HttpCookie* ck = (HttpCookie*)jar->get(jar, i);
        if (ck && ck->name && strcmp(ck->name, name) == 0) {
            count++;
            if (out_val) *out_val = ck->value;
        }
    }
    return count;
}

/* =========================================================
 * TEST 1 — HTTPS GET + 302 추적 + Cookie Jar 수집
 * postman-echo.com/cookies/set 은 302 → /cookies 로 리다이렉트.
 * 리다이렉트 후 최종 응답 200, cookie_jar 에 쿠키 1개 이상.
 * ========================================================= */
static int test1_get_redirect_cookie(void) {
    printf("▶ [TEST 1] HTTPS GET + Redirect + Cookie Jar 수집\n");

    HttpClient* c = new_HttpClient(NULL);
    if (!c) {
        printf("  [FAIL] HttpClient 생성 실패\n\n");
        TEST_FAIL("TEST 1");
        return -1;
    }
    c->options.timeout_ms = 10000;
    c->setHeader(c, "User-Agent", "ToosIT-TestBot/1.6.0");
    c->setHeader(c, "Accept",     "application/json, */*");

    //  [타겟 변경]: httpbin.org -> postman-echo.com
    HttpClientResponse* res =
        c->GET(c, "https://postman-echo.com/cookies/set?session_token=baaaaaaam_12345", NULL);

    /* 단언 1: 응답 존재 */
    ASSERT(res != NULL, "응답 NULL — 타임아웃 또는 연결 실패", t1_fail);

    /* 단언 2: 최종 상태 200 (리다이렉트 추적 완료) */
    printf("  - 응답 코드: %d\n", res->status_code);
    ASSERT(res->status_code == 200,
           "status_code != 200 — 리다이렉트 추적 실패", t1_fail);

    /* 단언 3: cookie_jar 에 쿠키 1개 이상 */
    {
        int sz = c->cookie_jar->getSize(c->cookie_jar);
        printf("  - Cookie Jar 크기: %d\n", sz);
        ASSERT(sz > 0, "쿠키 0개 — Cookie Jar 수집 실패", t1_fail);

        for (int i = 0; i < sz; i++) {
            HttpCookie* ck = (HttpCookie*)c->cookie_jar->get(c->cookie_jar, i);
            if (ck && ck->name)
                printf("    * [%s] = %s\n", ck->name, ck->value ? ck->value : "(null)");
        }
    }

    RELEASE((Object*)res);
    RELEASE((Object*)c);
    TEST_PASS("TEST 1");
    return 0;

t1_fail:
    if (res) RELEASE((Object*)res);
    RELEASE((Object*)c);
    TEST_FAIL("TEST 1");
    return -1;
}

/* =========================================================
 * TEST 2 — POST_RAW JSON 페이로드 + Content-Length 검증
 * postman-echo.com/post 는 수신한 body 를 json (또는 data) 필드에 Echo.
 * 응답 200, body 에 전송 페이로드 문자열 포함 여부 검증.
 * ========================================================= */
static int test2_post_raw_json(void) {
    printf("▶ [TEST 2] POST_RAW JSON 페이로드 + Content-Length 검증\n");

    HttpClient* c = new_HttpClient(NULL);
    if (!c) {
        printf("  [FAIL] HttpClient 생성 실패\n\n");
        TEST_FAIL("TEST 2");
        return -1;
    }
    c->options.timeout_ms = 10000;
    c->setHeader(c, "User-Agent", "ToosIT-TestBot/1.6.0");
    c->setHeader(c, "Accept",     "application/json");

    const char* payload =
        "{\"mission\":\"v1.6.0_complete\",\"status\":\"BAAAAAAAM!!!\"}";

    //  [타겟 변경]: httpbin.org -> postman-echo.com
    HttpClientResponse* res = c->POST_RAW(
        c, "https://postman-echo.com/post",
        payload, strlen(payload), "application/json");

    ASSERT(res != NULL, "응답 NULL — 타임아웃 또는 연결 실패", t2_fail);

    printf("  - 응답 코드: %d\n", res->status_code);
    ASSERT(res->status_code == 200, "status_code != 200", t2_fail);

    /* 단언: 서버 Echo 에 페이로드 문자열 포함 */
    ASSERT(res->body != NULL, "body NULL — 응답 본문 없음", t2_fail);
    ASSERT(strstr(res->body, "v1.6.0_complete") != NULL,
           "Echo 없음 — Content-Length 오류 또는 body 미전송", t2_fail);

    printf("  - Echo 확인: 페이로드 정상 수신\n");

    RELEASE((Object*)res);
    RELEASE((Object*)c);
    TEST_PASS("TEST 2");
    return 0;

t2_fail:
    if (res) RELEASE((Object*)res);
    RELEASE((Object*)c);
    TEST_FAIL("TEST 2");
    return -1;
}

/* =========================================================
 * TEST 3 — update_cookie_jar 중복 방지 검증
 * 사이트가 다른 쿠키를 함께 내려주더라도 session_token 의 개수와 값만 확인한다.
 * session_token 을 두 번 set → 개수는 1, 값은 두 번째 값이어야 함.
 * ========================================================= */
static int test3_cookie_dedup(void) {
    printf("▶ [TEST 3] update_cookie_jar 중복 방지 검증\n");

    HttpClient* c = new_HttpClient(NULL);
    if (!c) {
        printf("  [FAIL] HttpClient 생성 실패\n\n");
        TEST_FAIL("TEST 3");
        return -1;
    }
    c->options.timeout_ms = 10000;
    c->setHeader(c, "User-Agent", "ToosIT-TestBot/1.6.0");

    HttpClientResponse* r1 = NULL;
    HttpClientResponse* r2 = NULL;
    const char* token_val = NULL;

    /* 1차 세팅 */
    r1 = c->GET(c, "https://postman-echo.com/cookies/set?session_token=first_value", NULL);
    ASSERT(r1 != NULL, "1차 응답 NULL", t3_fail);
    printf("  - 1차 응답 코드: %d\n", r1->status_code);
    ASSERT(r1->status_code == 200, "1차 status_code != 200", t3_fail);
    RELEASE((Object*)r1);
    r1 = NULL;

    int cnt1 = count_cookie_by_name(c->cookie_jar, "session_token", &token_val);
    printf("  - 1차 session_token 개수: %d (기대값: 1), 값: %s\n",
           cnt1, token_val ? token_val : "(null)");
    ASSERT(cnt1 == 1, "1차 session_token 개수 != 1", t3_fail);
    ASSERT(token_val != NULL && strcmp(token_val, "first_value") == 0,
           "1차 session_token 값 불일치", t3_fail);

    /* 2차 세팅 — 동일 키, 값 덮어쓰기 */
    r2 = c->GET(c, "https://postman-echo.com/cookies/set?session_token=second_value", NULL);
    ASSERT(r2 != NULL, "2차 응답 NULL", t3_fail);
    printf("  - 2차 응답 코드: %d\n", r2->status_code);
    ASSERT(r2->status_code == 200, "2차 status_code != 200", t3_fail);
    RELEASE((Object*)r2);
    r2 = NULL;

    int cnt2 = count_cookie_by_name(c->cookie_jar, "session_token", &token_val);
    printf("  - 2차 session_token 개수: %d (기대값: 1, 2 이상이면 중복 누적 버그)\n", cnt2);
    ASSERT(cnt2 == 1, "session_token 개수 != 1 — 중복 누적 버그!", t3_fail);
    ASSERT(token_val != NULL, "session_token 값 NULL", t3_fail);
    printf("  - 갱신된 값: %s (기대값: second_value)\n", token_val);
    ASSERT(strcmp(token_val, "second_value") == 0,
           "값 갱신 실패 — update_cookie_jar 오동작", t3_fail);

    RELEASE((Object*)c);
    TEST_PASS("TEST 3");
    return 0;

t3_fail:
    if (r1) RELEASE((Object*)r1);
    if (r2) RELEASE((Object*)r2);
    RELEASE((Object*)c);
    TEST_FAIL("TEST 3");
    return -1;
}

/* =========================================================
 * TEST 4 — Cookie 헤더 자동 송신 검증
 * TEST 3 와 별도 c 사용. 쿠키 세팅 후 /cookies 호출.
 * postman-echo.com 은 수신한 쿠키를 body 에 그대로 반환.
 * body 에 session_token 없으면 Cookie 헤더 미전송 버그.
 * ========================================================= */
static int test4_cookie_send(void) {
    printf("▶ [TEST 4] Cookie 헤더 자동 송신 검증\n");

    HttpClient* c = new_HttpClient(NULL);
    if (!c) {
        printf("  [FAIL] HttpClient 생성 실패\n\n");
        TEST_FAIL("TEST 4");
        return -1;
    }
    c->options.timeout_ms = 10000;
    c->setHeader(c, "User-Agent", "ToosIT-TestBot/1.6.0");
    c->setHeader(c, "Accept",     "application/json");

    HttpClientResponse* r_set = NULL;
    HttpClientResponse* r_chk = NULL;

    /* 쿠키 세팅 (302 → /cookies 리다이렉트) */
    r_set = c->GET(c, "https://postman-echo.com/cookies/set?session_token=send_test", NULL);
    ASSERT(r_set != NULL, "쿠키 세팅 응답 NULL", t4_fail);
    RELEASE((Object*)r_set);
    r_set = NULL;

    /* Cookie Jar 확인 */
    int sz = c->cookie_jar->getSize(c->cookie_jar);
    printf("  - Jar 크기: %d\n", sz);
    ASSERT(sz > 0, "쿠키 미수집 — 송신 전제 실패", t4_fail);

    /* /cookies 호출 → 서버가 수신한 쿠키 반환 */
    r_chk = c->GET(c, "https://postman-echo.com/cookies", NULL);
    ASSERT(r_chk != NULL, "검증 응답 NULL", t4_fail);

    printf("  - 응답 코드: %d\n", r_chk->status_code);
    ASSERT(r_chk->status_code == 200, "status_code != 200", t4_fail);
    ASSERT(r_chk->body != NULL, "body NULL", t4_fail);

    /* 단언: 서버가 session_token 을 수신했는지 */
    ASSERT(strstr(r_chk->body, "session_token") != NULL,
           "session_token 없음 — Cookie 헤더 미전송 버그!", t4_fail);

    printf("  - 서버 수신 확인: session_token 존재\n");

    RELEASE((Object*)r_chk);
    RELEASE((Object*)c);
    TEST_PASS("TEST 4");
    return 0;

t4_fail:
    if (r_set) RELEASE((Object*)r_set);
    if (r_chk) RELEASE((Object*)r_chk);
    RELEASE((Object*)c);
    TEST_FAIL("TEST 4");
    return -1;
}

/* =========================================================
 * main
 * ========================================================= */
int main(void) {
    printf("\n");
    printf("========================================================\n");
    printf("  [TEST SUITE] libcore v1.6.0 HttpClient 종합 검증\n");
    printf("  Target  : postman-echo.com (HTTPS)\n");
    printf("  항목    : Redirect / Cookie Jar / POST / Dedup / Send\n");
    printf("========================================================\n\n");

    ReachStatus pre = check_site_reachability(
        TEST_TARGET_HOST, TEST_TARGET_PORT, REACH_ADDR_TIMEOUT_MS);
    if (pre == REACH_UNREACHABLE) {
        printf("  [NET] %s:%s 접속 불가 — 네트워크 시험 건너뜀 (exit %d)\n\n",
               TEST_TARGET_HOST, TEST_TARGET_PORT, EXIT_NET_UNREACHABLE);
        return EXIT_NET_UNREACHABLE;
    }
    if (pre != REACH_OK) {
        printf("  [FAIL] 접속 사전 확인 중 로컬 시스템 오류 발생\n\n");
        return 1;
    }

    test1_get_redirect_cookie();
    test2_post_raw_json();
    test3_cookie_dedup();
    test4_cookie_send();

    printf("========================================================\n");
    printf("  결과: %d / %d PASS%s\n",
           passed, total,
           (passed == total) ? " — 전항목 통과" : " — 실패 항목 있음");
    printf("========================================================\n\n");

    if (passed == total) {
        return 0;
    }

    ReachStatus post = check_site_reachability(
        TEST_TARGET_HOST, TEST_TARGET_PORT, REACH_ADDR_TIMEOUT_MS);
    if (post == REACH_UNREACHABLE) {
        printf("  [NET] 시험 실패 후 재확인 결과 %s:%s 접속 불가 (exit %d)\n\n",
               TEST_TARGET_HOST, TEST_TARGET_PORT, EXIT_NET_UNREACHABLE);
        return EXIT_NET_UNREACHABLE;
    }
    return 1;
}