/*
 * arc_test_http_sendfile.c
 * libcore http_message.c (MIME / HTTP 응답 프레이밍 / 스텁 기반 객체 재사용) 통합 회귀 검증 테스트
 *
 * [LINK CONTRACT]
 * This test overrides HttpConnection_append_send()
 * and HttpConnection_flush() to capture response bytes.
 *
 * Linking relies on http_server.o not being extracted
 * from libcore.a. Additional dependencies on http_server.o
 * may cause duplicate symbol errors.
 *
 *
 * [링크시 참고] 링크 전제: http_message.o가 http_server.c에서 append_send/flush 2개 심볼만
 *       참조하므로 스텁 대체가 동작함. 타 심볼 참조 추가 시 중복 심볼 에러 발생.
 *
 *
 * 검증 범위 (총 7개 섹션, 58개 케이스):
 *  [1] MIME 대소문자 혼합 14종 및 경계 조건 8종 (22건)
 *  [2] 사용자 지정 Content-Type 우선, 대소문자 LWW 정규화 및 headers->put() 직접 등록 방어 (5건)
 *  [3] HTTP 상태별 sendFile 응답 8건(101 독립 포함) + 미존재 파일 404 폴백 (9건)
 *  [4] 명시적 Content-Length / Transfer-Encoding 상시 차단 (200 포함 5건)
 *  [5] sendStatus / sendText 프레이밍 계약 통일 검증 (HEAD + sendStatus(200) 포함 6건)
 *  [6] 스텁 기반 동일 HttpConnection 객체 재사용 연속 응답 경계 (101 제외 4건)
 *      ※ 증명 범위: 동일 구조체/소켓 주소 재사용, 요청 교체·해제, append/flush 포인터 일치, 바이트 경계
 *      ※ 제외 범위: 실제 HttpServer Keep-Alive 생명주기 및 네트워크 소켓 전송 (별도 통합시험 영역)
 *  [7] Http_statusMessage() 주요 확장 상태 코드 검증 (502 Bad Gateway 포함 7건)
 */


/* macOS: _POSIX_C_SOURCE 정의 시 BSD 타입(u_int 등)이 숨겨져 시스템 헤더 컴파일 실패
 * Linux: -std=c99 엄격 모드에서 mkdtemp() 선언에 필요 */
#ifndef __APPLE__
#define _POSIX_C_SOURCE 200809L
#endif


#include "http_message.h"
#include "http_server.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =========================================================================
 * 테스트 카운터 및 출력 유틸리티
 * ========================================================================= */
static int g_assert_pass = 0;
static int g_assert_fail = 0;
static int g_case_pass   = 0;
static int g_case_fail   = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            g_assert_pass++;                                                \
        } else {                                                            \
            g_assert_fail++;                                                \
            fprintf(stderr, "    [ASSERT FAIL] %s:%d: ",                    \
                    __func__, __LINE__);                                    \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

static void print_section_header(int num, const char* title) {
    printf("\n========================================================================\n");
    printf("[Section %d] %s\n", num, title);
    printf("========================================================================\n");
}

static void record_case_result(int fail_before, const char* label, const char* detail) {
    bool ok = (g_assert_fail == fail_before);
    if (ok) {
        g_case_pass++;
    } else {
        g_case_fail++;
    }
    printf("  [%s] %-36s | %s\n", ok ? "PASS" : "FAIL", label, detail);
}

static void copy_str_safe(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* =========================================================================
 * HttpConnection 와이어 캡처 스텁
 * ========================================================================= */
#define MAX_FLUSH_LOG 16

typedef struct {
    uint8_t*                     data;
    size_t                       len;
    size_t                       cap;
    int                          flush_count;
    const struct HttpConnection* flush_conns[MAX_FLUSH_LOG];
    int                          append_count;
    const struct HttpConnection* first_append_conn;
    bool                         append_conn_consistent;
} WireBuf;

static WireBuf g_wire = { NULL, 0, 0, 0, { NULL }, 0, NULL, true };

static void wire_reset(void) {
    g_wire.len = 0;
    g_wire.flush_count = 0;
    memset(g_wire.flush_conns, 0, sizeof(g_wire.flush_conns));
    g_wire.append_count = 0;
    g_wire.first_append_conn = NULL;
    g_wire.append_conn_consistent = true;
    if (g_wire.data && g_wire.cap > 0) {
        g_wire.data[0] = '\0';
    }
}

static void wire_free(void) {
    free(g_wire.data);
    g_wire.data = NULL;
    g_wire.len = 0;
    g_wire.cap = 0;
    g_wire.flush_count = 0;
    memset(g_wire.flush_conns, 0, sizeof(g_wire.flush_conns));
    g_wire.append_count = 0;
    g_wire.first_append_conn = NULL;
    g_wire.append_conn_consistent = true;
}

static void wire_append(const uint8_t* src, size_t n) {
    if (!src || n == 0) {
        return;
    }

    size_t need = g_wire.len + n + 1;
    if (need > g_wire.cap) {
        size_t new_cap = (g_wire.cap == 0) ? 4096 : g_wire.cap;
        while (new_cap < need) {
            new_cap *= 2;
        }
        uint8_t* next = (uint8_t*)realloc(g_wire.data, new_cap);
        if (!next) {
            fprintf(stderr, "[FATAL] wire_append realloc failed\n");
            exit(2);
        }
        g_wire.data = next;
        g_wire.cap = new_cap;
    }

    memcpy(g_wire.data + g_wire.len, src, n);
    g_wire.len += n;
    g_wire.data[g_wire.len] = '\0';
}

void HttpConnection_append_send(struct HttpConnection* conn, const uint8_t* data, size_t len) {
    if (g_wire.append_count == 0) {
        g_wire.first_append_conn = conn;
    } else if (g_wire.first_append_conn != conn) {
        g_wire.append_conn_consistent = false;
    }
    g_wire.append_count++;
    wire_append(data, len);
}

void HttpConnection_flush(struct HttpConnection* conn) {
    if (g_wire.flush_count < MAX_FLUSH_LOG) {
        g_wire.flush_conns[g_wire.flush_count] = conn;
    }
    g_wire.flush_count++;
}

/* =========================================================================
 * HTTP 응답 파싱 유틸리티
 * ========================================================================= */
static bool ascii_ci_eq_n(const char* a, size_t a_len, const char* b) {
    size_t b_len = strlen(b);
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        unsigned char x = (unsigned char)a[i];
        unsigned char y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x + 32);
        }
        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y + 32);
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

static bool find_header_end(const uint8_t* buf, size_t len, size_t* hdr_len_out) {
    if (!buf || len < 4) {
        return false;
    }
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            *hdr_len_out = i + 4;
            return true;
        }
    }
    return false;
}

static void extract_status_line(const uint8_t* buf, size_t len, char* out, size_t out_cap) {
    if (!out || out_cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!buf || len == 0) {
        copy_str_safe(out, out_cap, "<empty>");
        return;
    }

    size_t line_len = len;
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n') {
            line_len = i;
            break;
        }
    }
    if (line_len >= out_cap) {
        line_len = out_cap - 1;
    }
    memcpy(out, buf, line_len);
    out[line_len] = '\0';
}

static int inspect_header(const char* hdr, size_t hdr_len,
                          const char* name,
                          char* first_val, size_t first_val_cap) {
    if (first_val && first_val_cap > 0) {
        first_val[0] = '\0';
    }

    const char* p = hdr;
    const char* end = hdr + hdr_len;

    const char* crlf = NULL;
    for (const char* q = p; q + 1 < end; q++) {
        if (q[0] == '\r' && q[1] == '\n') {
            crlf = q;
            break;
        }
    }
    if (!crlf) {
        return 0;
    }
    p = crlf + 2;

    int count = 0;
    while (p < end) {
        const char* line_end = NULL;
        for (const char* q = p; q + 1 < end; q++) {
            if (q[0] == '\r' && q[1] == '\n') {
                line_end = q;
                break;
            }
        }
        if (!line_end || line_end == p) {
            break;
        }

        const char* colon = NULL;
        for (const char* q = p; q < line_end; q++) {
            if (*q == ':') {
                colon = q;
                break;
            }
        }

        if (colon && ascii_ci_eq_n(p, (size_t)(colon - p), name)) {
            count++;
            if (count == 1 && first_val && first_val_cap > 0) {
                const char* v = colon + 1;
                while (v < line_end && (*v == ' ' || *v == '\t')) {
                    v++;
                }
                size_t vlen = (size_t)(line_end - v);
                if (vlen >= first_val_cap) {
                    vlen = first_val_cap - 1;
                }
                memcpy(first_val, v, vlen);
                first_val[vlen] = '\0';
            }
        }

        p = line_end + 2;
    }

    return count;
}

static bool status_line_starts_with(const uint8_t* buf, size_t len, const char* prefix) {
    size_t plen = strlen(prefix);
    return (buf && len >= plen && memcmp(buf, prefix, plen) == 0);
}

/* =========================================================================
 * 임시 픽스처 파일 관리
 * ========================================================================= */
#define MAX_FIXTURES 64

static char   g_tmp_dir[64] = "/tmp/libcore_sendfile_XXXXXX";
static char   g_created_files[MAX_FIXTURES][512];
static size_t g_created_file_cnt = 0;
static char   g_created_dirs[16][512];
static size_t g_created_dir_cnt = 0;

static void make_subdir(const char* rel_dir) {
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s", g_tmp_dir, rel_dir);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        fprintf(stderr, "[FATAL] subdir path overflow\n");
        exit(2);
    }
    if (mkdir(path, 0700) != 0 && errno != EEXIST) {
        perror("mkdir");
        exit(2);
    }
    if (g_created_dir_cnt < 16) {
        copy_str_safe(g_created_dirs[g_created_dir_cnt++], sizeof(g_created_dirs[0]), path);
    }
}

static void create_fixture(const char* rel_path, const char* content, char* out_path, size_t out_cap) {
    int n = snprintf(out_path, out_cap, "%s/%s", g_tmp_dir, rel_path);
    if (n < 0 || (size_t)n >= out_cap) {
        fprintf(stderr, "[FATAL] fixture path overflow\n");
        exit(2);
    }
    FILE* fp = fopen(out_path, "wb");
    if (!fp) {
        perror("fopen fixture");
        exit(2);
    }
    size_t clen = strlen(content);
    if (clen > 0 && fwrite(content, 1, clen, fp) != clen) {
        fclose(fp);
        fprintf(stderr, "[FATAL] fwrite fixture failed\n");
        exit(2);
    }
    fclose(fp);

    if (g_created_file_cnt < MAX_FIXTURES) {
        copy_str_safe(g_created_files[g_created_file_cnt++], sizeof(g_created_files[0]), out_path);
    }
}

static void cleanup_fixtures(void) {
    for (size_t i = 0; i < g_created_file_cnt; i++) {
        (void)unlink(g_created_files[i]);
    }
    for (size_t i = g_created_dir_cnt; i > 0; i--) {
        (void)rmdir(g_created_dirs[i - 1]);
    }
    (void)rmdir(g_tmp_dir);
}

/* =========================================================================
 * 응답 실행 헬퍼 (단일 요청 / 스텁 동일 객체 재사용)
 * ========================================================================= */
typedef struct {
    const char* key;
    const char* val;
} HeaderKV;

static void sendfile_on_conn(Socket* sock,
                             struct HttpConnection* conn,
                             const char* path,
                             int status_code,
                             bool is_head,
                             const HeaderKV* hdrs,
                             size_t hdr_cnt) {
    HttpRequest* req = new_HttpRequest();
    CHECK(req != NULL, "new_HttpRequest failed");
    if (!req) {
        return;
    }
    req->method = is_head ? HTTP_HEAD : HTTP_UNKNOWN;
    conn->req = req;

    HttpResponse* res = new_HttpResponse(sock, conn);
    CHECK(res != NULL, "new_HttpResponse failed");
    if (!res) {
        conn->req = NULL;
        RELEASE(req);
        return;
    }

    if (status_code != 0) {
        res->setStatus(res, status_code);
    }
    for (size_t i = 0; i < hdr_cnt; i++) {
        res->setHeader(res, hdrs[i].key, hdrs[i].val);
    }

    res->sendFile(res, path);

    RELEASE(res);
    conn->req = NULL;
    RELEASE(req);
}

static void invoke_sendfile_single(const char* path,
                                   int status_code,
                                   bool is_head,
                                   const HeaderKV* hdrs,
                                   size_t hdr_cnt) {
    wire_reset();

    struct HttpConnection conn;
    memset(&conn, 0, sizeof(conn));

    Socket sock;
    memset(&sock, 0, sizeof(sock));
    sock.is_open = true;

    sendfile_on_conn(&sock, &conn, path, status_code, is_head, hdrs, hdr_cnt);
}

/* =========================================================================
 * [Section 1] MIME 대소문자 혼합 14종 + 경계 조건 8종 (22건)
 * ========================================================================= */
static void test_mime_detection(void) {
    print_section_header(1, "MIME 대소문자 혼합 14종 및 경계 조건 8종 (22건)");

    static const struct {
        const char* rel_path;
        const char* expected_mime;
    } cases[] = {
        { "INDEX.HTML",              "text/html; charset=utf-8" },
        { "Page.HtM",                "text/html; charset=utf-8" },
        { "Style.CSS",               "text/css; charset=utf-8" },
        { "App.Js",                  "text/javascript; charset=utf-8" },
        { "Data.JSON",               "application/json" },
        { "ReadMe.TxT",              "text/plain; charset=utf-8" },
        { "Logo.Png",                "image/png" },
        { "photo.JPG",               "image/jpeg" },
        { "photo.JpEg",              "image/jpeg" },
        { "anim.GIF",                "image/gif" },
        { "vector.SvG",              "image/svg+xml" },
        { "favicon.ICO",             "image/x-icon" },
        { "a.html.bak",              "application/octet-stream" },
        { "v1.html_assets/logo.png", "image/png" },
        { "data.json.png",           "image/png" },
        { "dir.png/README",          "application/octet-stream" },
        { ".html",                   "application/octet-stream" },
        { "file.",                   "application/octet-stream" },
        { "noext",                   "application/octet-stream" },
        { "Report.CSV",  "text/csv; charset=utf-8" },
        { "feed.XmL",    "application/xml; charset=utf-8" },
        { "archive.tar.gz",          "application/octet-stream" }
    };

    make_subdir("v1.html_assets");
    make_subdir("dir.png");

    const char* payload = "mime-test-body";
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int fail_before = g_assert_fail;
        char full[512];
        create_fixture(cases[i].rel_path, payload, full, sizeof(full));
        invoke_sendfile_single(full, 0, false, NULL, 0);

        size_t hdr_len = 0;
        bool has_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(has_hdr, "[%s] missing CRLFCRLF", cases[i].rel_path);

        char ctype[128] = "<none>";
        int cnt = 0;
        if (has_hdr) {
            cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                 "Content-Type", ctype, sizeof(ctype));
            CHECK(cnt == 1, "[%s] expected 1 Content-Type header, got %d",
                  cases[i].rel_path, cnt);
            CHECK(strcmp(ctype, cases[i].expected_mime) == 0,
                  "[%s] expected '%s', got '%s'",
                  cases[i].rel_path, cases[i].expected_mime, ctype);
        }

        char detail[256];
        snprintf(detail, sizeof(detail), "CT=%s (cnt=%d)", ctype, cnt);
        record_case_result(fail_before, cases[i].rel_path, detail);
    }
}

/* =========================================================================
 * [Section 2] 사용자 지정 Content-Type 우선, LWW 정규화 및 직접 put 방어 (5건)
 * ========================================================================= */
static void test_custom_content_type(void) {
    print_section_header(2, "사용자 지정 Content-Type 우선, LWW 정규화 및 headers->put() 직접 등록 (5건)");

    char html_path[512];
    create_fixture("override.HTML", "<h1>override</h1>", html_path, sizeof(html_path));

    /* 2-1. 표준 대소문자 키 */
    {
        int fail_before = g_assert_fail;
        HeaderKV hdrs[] = { { "Content-Type", "application/x-custom-test" } };
        invoke_sendfile_single(html_path, 200, false, hdrs, 1);

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "custom CT missing header end");
        char ctype[128] = "<none>";
        int cnt = ok_hdr ? inspect_header((const char*)g_wire.data, hdr_len, "Content-Type", ctype, sizeof(ctype)) : 0;
        CHECK(cnt == 1, "custom Content-Type count=%d", cnt);
        CHECK(strcmp(ctype, "application/x-custom-test") == 0, "got '%s'", ctype);

        char detail[256];
        snprintf(detail, sizeof(detail), "CT=%s (cnt=%d)", ctype, cnt);
        record_case_result(fail_before, "explicit Content-Type", detail);
    }

    /* 2-2. 소문자 키 */
    {
        int fail_before = g_assert_fail;
        HeaderKV hdrs[] = { { "content-type", "text/csv; charset=utf-8" } };
        invoke_sendfile_single(html_path, 200, false, hdrs, 1);

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "lowercase ct missing header end");
        char ctype[128] = "<none>";
        int cnt = ok_hdr ? inspect_header((const char*)g_wire.data, hdr_len, "Content-Type", ctype, sizeof(ctype)) : 0;
        CHECK(cnt == 1, "lowercase content-type count=%d", cnt);
        CHECK(strcmp(ctype, "text/csv; charset=utf-8") == 0, "got '%s'", ctype);

        char detail[256];
        snprintf(detail, sizeof(detail), "CT=%s (cnt=%d)", ctype, cnt);
        record_case_result(fail_before, "explicit content-type (lower)", detail);
    }

    /* 2-3. 대문자 키 */
    {
        int fail_before = g_assert_fail;
        HeaderKV hdrs[] = { { "CONTENT-TYPE", "text/plain" } };
        invoke_sendfile_single(html_path, 200, false, hdrs, 1);

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "uppercase CT missing header end");
        char ctype[128] = "<none>";
        int cnt = ok_hdr ? inspect_header((const char*)g_wire.data, hdr_len, "Content-Type", ctype, sizeof(ctype)) : 0;
        CHECK(cnt == 1, "uppercase CONTENT-TYPE count=%d", cnt);
        CHECK(strcmp(ctype, "text/plain") == 0, "got '%s'", ctype);

        char detail[256];
        snprintf(detail, sizeof(detail), "CT=%s (cnt=%d)", ctype, cnt);
        record_case_result(fail_before, "explicit CONTENT-TYPE (UPPER)", detail);
    }

    /* 2-4. 대소문자 3종 중복 지정 -> 마지막 값 1개만 유지 (Last Write Wins) */
    {
        int fail_before = g_assert_fail;
        HeaderKV hdrs[] = {
            { "Content-Type", "image/png" },
            { "CONTENT-TYPE", "text/html" },
            { "content-type", "application/json" }
        };
        invoke_sendfile_single(html_path, 200, false, hdrs, 3);

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "3-way CT missing header end");
        char ctype[128] = "<none>";
        int cnt = ok_hdr ? inspect_header((const char*)g_wire.data, hdr_len, "Content-Type", ctype, sizeof(ctype)) : 0;
        CHECK(cnt == 1, "3-way duplicate CT must normalize to 1, got %d", cnt);
        CHECK(strcmp(ctype, "application/json") == 0, "expected LWW 'application/json', got '%s'", ctype);

        char detail[256];
        snprintf(detail, sizeof(detail), "LWW CT=%s (cnt=%d)", ctype, cnt);
        record_case_result(fail_before, "3-way mixed-case CT (LWW)", detail);
    }

    /* 2-5. setHeader() 우회: headers->put() 직접 등록 시 response_has_header_ci() 방어선 검증 */
    {
        int fail_before = g_assert_fail;
        wire_reset();

        struct HttpConnection conn;
        memset(&conn, 0, sizeof(conn));
        Socket sock;
        memset(&sock, 0, sizeof(sock));
        sock.is_open = true;

        HttpRequest* req = new_HttpRequest();
        CHECK(req != NULL, "new_HttpRequest failed");
        conn.req = req;

        HttpResponse* res = new_HttpResponse(&sock, &conn);
        CHECK(res != NULL, "new_HttpResponse failed");

        if (res) {
            String* raw_ct = new_String("application/x-direct-put");
            CHECK(raw_ct != NULL, "new_String failed");
            if (raw_ct) {
                res->headers->put(res->headers, "CONTENT-TYPE", (Object*)raw_ct);
                RELEASE(raw_ct);
            }
            res->sendFile(res, html_path);
            RELEASE(res);
        }
        conn.req = NULL;
        if (req) {
            RELEASE(req);
        }

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "direct headers->put CT missing header end");
        char ctype[128] = "<none>";
        int cnt = ok_hdr ? inspect_header((const char*)g_wire.data, hdr_len, "Content-Type", ctype, sizeof(ctype)) : 0;
        CHECK(cnt == 1, "direct headers->put CONTENT-TYPE must suppress auto MIME, got count=%d", cnt);
        CHECK(strcmp(ctype, "application/x-direct-put") == 0,
              "expected 'application/x-direct-put', got '%s'", ctype);

        char detail[256];
        snprintf(detail, sizeof(detail), "CT=%s (cnt=%d, bypass setHeader)", ctype, cnt);
        record_case_result(fail_before, "direct headers->put CONTENT-TYPE", detail);
    }
}

/* =========================================================================
 * [Section 3] HTTP 상태별 sendFile 응답 8건 + 미존재 404 폴백 (9건)
 * ========================================================================= */
static void test_status_responses(void) {
    print_section_header(3, "HTTP 상태별 sendFile 응답 8건 (101 독립 검증 포함) + 404 폴백 (9건)");

    const char* body = "<html><body>status-body-payload</body></html>";
    const size_t body_len = strlen(body);
    char expected_cl[32];
    snprintf(expected_cl, sizeof(expected_cl), "%zu", body_len);

    char fpath[512];
    create_fixture("status_page.html", body, fpath, sizeof(fpath));

    static const struct {
        const char* label;
        int         status;
        bool        is_head;
        const char* status_prefix;
        bool        expect_body;
        int         expect_cl_count;
        const char* expect_cl_val;
        bool        expect_auto_ctype;
    } cases[] = {
        { "GET 200",                 200, false, "HTTP/1.1 200 OK\r\n",                  true,  1, NULL, true  },
        { "GET 403",                 403, false, "HTTP/1.1 403 Forbidden\r\n",           true,  1, NULL, true  },
        { "GET 404",                 404, false, "HTTP/1.1 404 Not Found\r\n",           true,  1, NULL, true  },
        { "HEAD 200",                200, true,  "HTTP/1.1 200 OK\r\n",                  false, 1, NULL, true  },
        { "101 (standalone switch)", 101, false, "HTTP/1.1 101 Switching Protocols\r\n", false, 0, NULL, false },
        { "204 No Content",          204, false, "HTTP/1.1 204 No Content\r\n",          false, 0, NULL, false },
        { "205 Reset Content",       205, false, "HTTP/1.1 205 Reset Content\r\n",       false, 1, "0",  false },
        { "304 Not Modified",        304, false, "HTTP/1.1 304 Not Modified\r\n",        false, 0, NULL, false }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int fail_before = g_assert_fail;
        invoke_sendfile_single(fpath, cases[i].status, cases[i].is_head, NULL, 0);

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "[%s] missing CRLFCRLF", cases[i].label);

        char sline[64];
        extract_status_line(g_wire.data, g_wire.len, sline, sizeof(sline));

        char cl_val[64] = "<none>";
        int cl_cnt = 0;
        int te_cnt = 0;
        int ct_cnt = 0;
        size_t actual_body_len = 0;

        if (ok_hdr) {
            CHECK(status_line_starts_with(g_wire.data, hdr_len, cases[i].status_prefix),
                  "[%s] unexpected status line: %s", cases[i].label, sline);

            cl_cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                    "Content-Length", cl_val, sizeof(cl_val));
            if (cl_cnt == 0) {
                copy_str_safe(cl_val, sizeof(cl_val), "none");
            }
            CHECK(cl_cnt == cases[i].expect_cl_count,
                  "[%s] Content-Length count expected %d, got %d",
                  cases[i].label, cases[i].expect_cl_count, cl_cnt);

            if (cases[i].expect_cl_count == 1) {
                const char* want_cl = cases[i].expect_cl_val ? cases[i].expect_cl_val : expected_cl;
                CHECK(strcmp(cl_val, want_cl) == 0,
                      "[%s] Content-Length expected '%s', got '%s'",
                      cases[i].label, want_cl, cl_val);
            }

            te_cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                    "Transfer-Encoding", NULL, 0);
            CHECK(te_cnt == 0, "[%s] Transfer-Encoding must be 0, got %d", cases[i].label, te_cnt);

            ct_cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                    "Content-Type", NULL, 0);
            CHECK(ct_cnt == (cases[i].expect_auto_ctype ? 1 : 0),
                  "[%s] Content-Type count expected %d, got %d",
                  cases[i].label, cases[i].expect_auto_ctype ? 1 : 0, ct_cnt);

            actual_body_len = g_wire.len - hdr_len;
            if (cases[i].expect_body) {
                CHECK(actual_body_len == body_len,
                      "[%s] body len expected %zu, got %zu",
                      cases[i].label, body_len, actual_body_len);
                CHECK(actual_body_len == body_len &&
                      memcmp(g_wire.data + hdr_len, body, body_len) == 0,
                      "[%s] body bytes mismatch", cases[i].label);
            } else {
                CHECK(actual_body_len == 0,
                      "[%s] expected 0 body bytes, got %zu", cases[i].label, actual_body_len);
            }

            CHECK(g_wire.flush_count == 1,
                  "[%s] expected 1 flush, got %d", cases[i].label, g_wire.flush_count);
        }

        char detail[256];
        snprintf(detail, sizeof(detail), "%s | CL=%s(cnt=%d) CT=%d TE=%d body=%zuB",
                 sline, cl_val, cl_cnt, ct_cnt, te_cnt, actual_body_len);
        record_case_result(fail_before, cases[i].label, detail);
    }

    /* 미존재 파일 404 폴백 */
    {
        int fail_before = g_assert_fail;
        char missing[512];
        snprintf(missing, sizeof(missing), "%s/does_not_exist_404.html", g_tmp_dir);
        invoke_sendfile_single(missing, 200, false, NULL, 0);

        char sline[64];
        extract_status_line(g_wire.data, g_wire.len, sline, sizeof(sline));
        CHECK(status_line_starts_with(g_wire.data, g_wire.len, "HTTP/1.1 404 Not Found\r\n"),
              "[missing file] expected 404 fallback, got %s", sline);

        record_case_result(fail_before, "missing file -> 404 fallback", sline);
    }
}

/* =========================================================================
 * [Section 4] 명시적 CL/TE 혼합 대소문자 상시 차단 (200 + 101/204/205/304, 5건)
 * ========================================================================= */
static void test_framing_header_stripping(void) {
    print_section_header(4, "명시적 Content-Length / Transfer-Encoding 상시 차단 (5건)");

    const char* payload = "framing-payload-12345";
    const size_t payload_len = strlen(payload);
    char expected_200_cl[32];
    snprintf(expected_200_cl, sizeof(expected_200_cl), "%zu", payload_len);

    char fpath[512];
    create_fixture("framing.txt", payload, fpath, sizeof(fpath));

    HeaderKV hostile_hdrs[] = {
        { "cOnTeNt-LeNgTh",    "999" },
        { "CONTENT-LENGTH",    "5" },
        { "tRaNsFeR-eNcOdInG", "chunked" },
        { "X-Custom-Keep",     "preserved" }
    };

    static const struct {
        const char* label;
        int         status;
        int         expect_cl_cnt;
        const char* expect_cl_val;
        bool        expect_body;
    } cases[] = {
        { "200 + hostile CL(x2)/TE", 200, 1, NULL, true  },
        { "101 + hostile CL(x2)/TE", 101, 0, NULL, false },
        { "204 + hostile CL(x2)/TE", 204, 0, NULL, false },
        { "205 + hostile CL(x2)/TE", 205, 1, "0",  false },
        { "304 + hostile CL(x2)/TE", 304, 0, NULL, false }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int fail_before = g_assert_fail;
        invoke_sendfile_single(fpath, cases[i].status, false,
                               hostile_hdrs, sizeof(hostile_hdrs) / sizeof(hostile_hdrs[0]));

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "[%s] missing CRLFCRLF", cases[i].label);

        char cl_val[64] = "none";
        char keep_val[64] = "<missing>";
        int cl_cnt = 0;
        int te_cnt = 0;
        size_t actual_body_len = 0;

        if (ok_hdr) {
            cl_cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                    "Content-Length", cl_val, sizeof(cl_val));
            if (cl_cnt == 0) {
                copy_str_safe(cl_val, sizeof(cl_val), "none");
            }
            CHECK(cl_cnt == cases[i].expect_cl_cnt,
                  "[%s] CL count expected %d, got %d",
                  cases[i].label, cases[i].expect_cl_cnt, cl_cnt);

            if (cases[i].expect_cl_cnt == 1) {
                const char* want_cl = cases[i].expect_cl_val ? cases[i].expect_cl_val : expected_200_cl;
                CHECK(strcmp(cl_val, want_cl) == 0,
                      "[%s] CL expected '%s', got '%s'", cases[i].label, want_cl, cl_val);
            }

            te_cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                    "Transfer-Encoding", NULL, 0);
            CHECK(te_cnt == 0, "[%s] Transfer-Encoding leaked (%d)", cases[i].label, te_cnt);

            int keep_cnt = inspect_header((const char*)g_wire.data, hdr_len,
                                          "X-Custom-Keep", keep_val, sizeof(keep_val));
            CHECK(keep_cnt == 1 && strcmp(keep_val, "preserved") == 0,
                  "[%s] X-Custom-Keep lost", cases[i].label);

            actual_body_len = g_wire.len - hdr_len;
            if (cases[i].expect_body) {
                CHECK(actual_body_len == payload_len &&
                      memcmp(g_wire.data + hdr_len, payload, payload_len) == 0,
                      "[%s] body mismatch (len=%zu)", cases[i].label, actual_body_len);
            } else {
                CHECK(actual_body_len == 0,
                      "[%s] body leaked (%zu bytes)", cases[i].label, actual_body_len);
            }
        }

        char detail[256];
        snprintf(detail, sizeof(detail), "CL=%s(cnt=%d) TE=%d X-Custom-Keep=%s body=%zuB",
                 cl_val, cl_cnt, te_cnt, keep_val, actual_body_len);
        record_case_result(fail_before, cases[i].label, detail);
    }
}

/* =========================================================================
 * [Section 5] sendStatus / sendText 프레이밍 계약 통일 검증 (6건)
 * ========================================================================= */
static void test_send_internal_framing(void) {
    print_section_header(5, "sendStatus / sendText 프레이밍 계약 통일 검증 (HEAD 포함 6건)");

    static const struct {
        const char* label;
        int         status;
        bool        is_head;
        bool        use_send_text;
        const char* text_body;
        const char* status_prefix;
        int         expect_cl_cnt;
        const char* expect_cl_val;
        size_t      expect_body_len;
    } cases[] = {
        { "HEAD + sendStatus(200)",  200, true,  false, NULL,            "HTTP/1.1 200 OK\r\n",            1, "0",  0 },
        { "sendStatus(204)",         204, false, false, NULL,            "HTTP/1.1 204 No Content\r\n",    0, NULL, 0 },
        { "sendStatus(205)",         205, false, false, NULL,            "HTTP/1.1 205 Reset Content\r\n", 1, "0",  0 },
        { "sendStatus(304)",         304, false, false, NULL,            "HTTP/1.1 304 Not Modified\r\n",  0, NULL, 0 },
        { "204 + sendText(blocked)", 204, false, true,  "must-not-send", "HTTP/1.1 204 No Content\r\n",    0, NULL, 0 },
        { "200 + sendText + CL/TE",  200, false, true,  "abc",           "HTTP/1.1 200 OK\r\n",            1, "3",  3 }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int fail_before = g_assert_fail;
        wire_reset();

        struct HttpConnection conn;
        memset(&conn, 0, sizeof(conn));
        Socket sock;
        memset(&sock, 0, sizeof(sock));
        sock.is_open = true;

        HttpRequest* req = new_HttpRequest();
        CHECK(req != NULL, "new_HttpRequest failed");
        if (req) {
            req->method = cases[i].is_head ? HTTP_HEAD : HTTP_UNKNOWN;
        }
        conn.req = req;

        HttpResponse* res = new_HttpResponse(&sock, &conn);
        CHECK(res != NULL, "new_HttpResponse failed");

        if (res) {
            res->setHeader(res, "Content-Length", "999");
            res->setHeader(res, "Transfer-Encoding", "chunked");

            if (cases[i].use_send_text) {
                res->setStatus(res, cases[i].status);
                res->sendText(res, cases[i].text_body);
            } else {
                res->sendStatus(res, cases[i].status);
            }
            RELEASE(res);
        }
        conn.req = NULL;
        if (req) {
            RELEASE(req);
        }

        size_t hdr_len = 0;
        bool ok_hdr = find_header_end(g_wire.data, g_wire.len, &hdr_len);
        CHECK(ok_hdr, "[%s] missing CRLFCRLF", cases[i].label);

        char sline[64];
        extract_status_line(g_wire.data, g_wire.len, sline, sizeof(sline));
        char cl_val[32] = "none";
        int cl_cnt = 0;
        int te_cnt = 0;
        size_t actual_body_len = 0;

        if (ok_hdr) {
            CHECK(status_line_starts_with(g_wire.data, hdr_len, cases[i].status_prefix),
                  "[%s] unexpected status line: %s", cases[i].label, sline);

            cl_cnt = inspect_header((const char*)g_wire.data, hdr_len, "Content-Length", cl_val, sizeof(cl_val));
            if (cl_cnt == 0) {
                copy_str_safe(cl_val, sizeof(cl_val), "none");
            }
            CHECK(cl_cnt == cases[i].expect_cl_cnt, "[%s] CL cnt=%d", cases[i].label, cl_cnt);
            if (cases[i].expect_cl_cnt == 1) {
                CHECK(strcmp(cl_val, cases[i].expect_cl_val) == 0,
                      "[%s] CL expected '%s', got '%s'", cases[i].label, cases[i].expect_cl_val, cl_val);
            }

            te_cnt = inspect_header((const char*)g_wire.data, hdr_len, "Transfer-Encoding", NULL, 0);
            CHECK(te_cnt == 0, "[%s] TE leaked (%d)", cases[i].label, te_cnt);

            actual_body_len = g_wire.len - hdr_len;
            CHECK(actual_body_len == cases[i].expect_body_len,
                  "[%s] body len expected %zu, got %zu",
                  cases[i].label, cases[i].expect_body_len, actual_body_len);
            if (cases[i].expect_body_len > 0 && cases[i].text_body) {
                CHECK(memcmp(g_wire.data + hdr_len, cases[i].text_body, cases[i].expect_body_len) == 0,
                      "[%s] body mismatch", cases[i].label);
            }
        }

        char detail[256];
        snprintf(detail, sizeof(detail), "%s | CL=%s(cnt=%d) TE=%d body=%zuB",
                 sline, cl_val, cl_cnt, te_cnt, actual_body_len);
        record_case_result(fail_before, cases[i].label, detail);
    }
}

/* =========================================================================
 * [Section 6] 스텁 기반 동일 HttpConnection 객체 재사용 연속 응답 경계 (4건, 101 제외)
 *   - 증명 범위: 동일 struct HttpConnection/Socket 재사용, 요청 교체·해제,
 *                append_send/flush 포인터 일치, 연속 바이트 프레이밍 경계
 *   - 제외 범위: 실제 HttpServer Keep-Alive 생명주기 및 소켓 네트워크 전송
 * ========================================================================= */
static void test_stub_same_connection_boundary(void) {
    print_section_header(6, "스텁 기반 동일 HttpConnection 객체 재사용 연속 응답 경계 (101 제외, 4건)");
    printf("  [SCOPE] stub-level same-object reuse & byte boundary only (real HttpServer Keep-Alive excluded)\n");

    const char* first_body  = "SHOULD-NEVER-APPEAR-ON-WIRE";
    const char* second_body = "{\"ok\":true,\"seq\":2}";
    const size_t second_body_len = strlen(second_body);
    char expected_cl[32];
    snprintf(expected_cl, sizeof(expected_cl), "%zu", second_body_len);

    char path1[512];
    char path2[512];
    create_fixture("ka_first.txt", first_body, path1, sizeof(path1));
    create_fixture("ka_second.JSON", second_body, path2, sizeof(path2));

    HeaderKV noisy_hdrs[] = {
        { "Connection",        "keep-alive" },
        { "cOnTeNt-LeNgTh",    "777" },
        { "TrAnSfEr-EnCoDiNg", "chunked" }
    };
    HeaderKV ka_hdr[] = {
        { "Connection", "keep-alive" }
    };

    static const struct {
        const char* label;
        int         first_status;
        bool        first_is_head;
        bool        use_noisy_hdrs;
    } pairs[] = {
        { "204 -> GET 200 (stub same conn)",      204, false, true  },
        { "205 -> GET 200 (stub same conn)",      205, false, true  },
        { "304 -> GET 200 (stub same conn)",      304, false, true  },
        { "HEAD 200 -> GET 200 (stub same conn)", 200, true,  false }
    };

    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        int fail_before = g_assert_fail;
        wire_reset();

        /* 단일 HttpConnection / Socket 생성 후 두 응답에서 동일 인스턴스 재사용 */
        struct HttpConnection conn;
        memset(&conn, 0, sizeof(conn));

        Socket sock;
        memset(&sock, 0, sizeof(sock));
        sock.is_open = true;

        if (pairs[i].use_noisy_hdrs) {
            sendfile_on_conn(&sock, &conn, path1, pairs[i].first_status, pairs[i].first_is_head,
                             noisy_hdrs, sizeof(noisy_hdrs) / sizeof(noisy_hdrs[0]));
        } else {
            sendfile_on_conn(&sock, &conn, path1, pairs[i].first_status, pairs[i].first_is_head,
                             ka_hdr, 1);
        }

        /* 동일 conn으로 2번째 요청/응답 연속 처리 (내부에서 새 HttpRequest 교체·해제) */
        sendfile_on_conn(&sock, &conn, path2, 200, false, ka_hdr, 1);

        CHECK(g_wire.flush_count == 2,
              "[%s] expected 2 flushes, got %d", pairs[i].label, g_wire.flush_count);
        bool same_conn = (g_wire.flush_count == 2 &&
                          g_wire.flush_conns[0] == &conn &&
                          g_wire.flush_conns[1] == &conn &&
                          g_wire.append_count >= 2 &&
                          g_wire.first_append_conn == &conn &&
                          g_wire.append_conn_consistent);
        CHECK(same_conn, "[%s] HttpConnection pointer mismatch across append/flush", pairs[i].label);

        size_t r1_hdr_len = 0;
        bool ok1 = find_header_end(g_wire.data, g_wire.len, &r1_hdr_len);
        CHECK(ok1, "[%s] response 1 missing header end", pairs[i].label);

        char r2_sline[64] = "<none>";
        size_t r2_body_len = 0;

        if (ok1) {
            const uint8_t* r2 = g_wire.data + r1_hdr_len;
            size_t r2_total_len = g_wire.len - r1_hdr_len;
            extract_status_line(r2, r2_total_len, r2_sline, sizeof(r2_sline));

            CHECK(status_line_starts_with(r2, r2_total_len, "HTTP/1.1 200 OK\r\n"),
                  "[%s] response 2 boundary corrupted: %s", pairs[i].label, r2_sline);

            size_t r2_hdr_len = 0;
            bool ok2 = find_header_end(r2, r2_total_len, &r2_hdr_len);
            CHECK(ok2, "[%s] response 2 missing header end", pairs[i].label);

            if (ok2) {
                char r2_ct[64];
                char r2_cl[32];
                int ct_cnt = inspect_header((const char*)r2, r2_hdr_len, "Content-Type", r2_ct, sizeof(r2_ct));
                int cl_cnt = inspect_header((const char*)r2, r2_hdr_len, "Content-Length", r2_cl, sizeof(r2_cl));
                CHECK(ct_cnt == 1 && strcmp(r2_ct, "application/json") == 0,
                      "[%s] response 2 Content-Type mismatch ('%s')", pairs[i].label, r2_ct);
                CHECK(cl_cnt == 1 && strcmp(r2_cl, expected_cl) == 0,
                      "[%s] response 2 Content-Length mismatch ('%s')", pairs[i].label, r2_cl);

                r2_body_len = r2_total_len - r2_hdr_len;
                CHECK(r2_body_len == second_body_len &&
                      memcmp(r2 + r2_hdr_len, second_body, second_body_len) == 0,
                      "[%s] response 2 body mismatch (len=%zu)", pairs[i].label, r2_body_len);
            }
        }

        char detail[256];
        snprintf(detail, sizeof(detail), "same_ptr=%s(app=%d,fl=%d) | r2@+%zuB '%s' body=%zuB",
                 same_conn ? "YES" : "NO", g_wire.append_count, g_wire.flush_count,
                 r1_hdr_len, r2_sline, r2_body_len);
        record_case_result(fail_before, pairs[i].label, detail);
    }
}

/* =========================================================================
 * [Section 7] Http_statusMessage() 주요 확장 상태 코드 확인 (7건)
 * ========================================================================= */
static void test_status_messages(void) {
    print_section_header(7, "Http_statusMessage() 주요 확장 상태 코드 확인 (502 포함 7건)");

    static const struct {
        int         code;
        const char* expected;
    } cases[] = {
        { 205, "Reset Content" },
        { 304, "Not Modified" },
        { 307, "Temporary Redirect" },
        { 308, "Permanent Redirect" },
        { 429, "Too Many Requests" },
        { 502, "Bad Gateway" },
        { 503, "Service Unavailable" }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int fail_before = g_assert_fail;
        const char* actual = Http_statusMessage(cases[i].code);
        CHECK(actual != NULL && strcmp(actual, cases[i].expected) == 0,
              "[%d] expected '%s', got '%s'",
              cases[i].code, cases[i].expected, actual ? actual : "<null>");

        char label[64];
        char detail[128];
        snprintf(label, sizeof(label), "Http_statusMessage(%d)", cases[i].code);
        snprintf(detail, sizeof(detail), "got=\"%s\"", actual ? actual : "<null>");
        record_case_result(fail_before, label, detail);
    }
}

/* =========================================================================
 * main
 * ========================================================================= */
int main(void) {
    if (!mkdtemp(g_tmp_dir)) {
        perror("mkdtemp");
        return 2;
    }

    test_mime_detection();
    test_custom_content_type();
    test_status_responses();
    test_framing_header_stripping();
    test_send_internal_framing();
    test_stub_same_connection_boundary();
    test_status_messages();

    wire_free();
    cleanup_fixtures();

    printf("\n========================================================================\n");
    printf("FINAL SUMMARY | CASES: PASS=%d, FAIL=%d (TOTAL=%d) | ASSERTS: PASS=%d, FAIL=%d\n",
           g_case_pass, g_case_fail, g_case_pass + g_case_fail,
           g_assert_pass, g_assert_fail);
    printf("========================================================================\n");

    return (g_assert_fail == 0 && g_case_fail == 0) ? 0 : 1;
}
