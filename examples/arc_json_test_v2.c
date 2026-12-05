/* =================================================================
 * arc_json_test_v2.c — JSON V3 FINAL Runtime Gate 단위 시험
 *
 *   1. 제어 문자 32종 직렬화·왕복            (JSON-1)
 *   2. 임베디드 NUL·UTF-8 왕복               (JSON-1)
 *   3-4. double 정밀도·NaN/Inf/-0.0 정책·비정규수 (JSON-2, JSON-6)
 *   5. LC_NUMERIC 콤마 locale 직렬화 정규화  (JSON-2)
 *   6. 이스케이프·서로게이트                 (JSON-3)
 *   7. RFC 8259 숫자 문법 엄격 검사          (JSON-4)
 *   8. 콤마 locale "[1,25]" 오독 차단        (JSON-4)
 *
 * 빌드 (HDR-1: libcore include/locale.h 가 시스템 <locale.h> 를 가림):
 *   - make examples (-Iinclude)      : 5번·8번 locale 부분 SKIP, 나머지 수행
 *   - -iquote include -DJSON_TEST_LOCALE : 8개 전부 수행
 * ================================================================= */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <assert.h>
#include "json.h"

/* [HDR-1] -Iinclude 빌드(Makefile examples)에서는 <locale.h> 가 libcore
 * Locale 헤더로 가려진다. locale 시험(5번, 8번 후반)은 아래처럼 따로 돌린다:
 *   -iquote include -DJSON_TEST_LOCALE
 * 매크로가 없으면 locale 부분만 SKIP 하고 나머지는 모두 수행한다. */
#ifdef JSON_TEST_LOCALE
#include <locale.h>

/* 콤마 소수점 locale 적용 (없으면 NULL). saved 에 기존 값 보관 */
static const char *apply_comma_locale(char *saved, size_t saved_len) {
    const char *cur = setlocale(LC_NUMERIC, NULL);
    saved[0] = '\0';
    if (cur) snprintf(saved, saved_len, "%s", cur);

    const char *candidates[] = { "de_DE.UTF-8", "fr_FR.UTF-8", "de_DE", "fr_FR", NULL };
    for (int i = 0; candidates[i]; i++) {
        if (setlocale(LC_NUMERIC, candidates[i]) != NULL) {
            struct lconv *lc = localeconv();
            if (lc && lc->decimal_point && lc->decimal_point[0] == ',') {
                return candidates[i];
            }
        }
    }

    if (saved[0]) setlocale(LC_NUMERIC, saved);
    return NULL;
}

static void restore_locale(const char *saved) {
    if (saved && saved[0]) setlocale(LC_NUMERIC, saved);
}
#else
static const char *apply_comma_locale(char *saved, size_t saved_len) {
    if (saved && saved_len > 0) saved[0] = '\0';
    return NULL;
}

static void restore_locale(const char *saved) {
    (void)saved;
}
#endif

static void test_control_chars_32(void) {
    char *raw = (char *)malloc(33);
    assert(raw != NULL);
    for (int i = 0; i < 32; i++) {
        raw[i] = (char)i;
    }
    raw[32] = '\0';

    JSONNode *obj = new_JSON_Object();
    JsonValue *jv = new_json_string_exact(raw, 32);
    assert(obj && jv);
    obj->put(obj, "ctrl", (Object *)jv);
    RELEASE((Object *)jv);

    char *out = obj->toString(obj);
    assert(out != NULL);

    /* 직렬화 결과에 원시 제어 문자(0x00~0x1F)가 없어야 함 */
    for (size_t i = 0; out[i] != '\0'; i++) {
        assert((unsigned char)out[i] >= 0x20);
    }
    assert(strstr(out, "\\u0000") != NULL);
    assert(strstr(out, "\\u0001") != NULL);
    assert(strstr(out, "\\u001b") != NULL);
    assert(strstr(out, "\\u001f") != NULL);
    assert(strstr(out, "\\b") != NULL);
    assert(strstr(out, "\\f") != NULL);
    assert(strstr(out, "\\n") != NULL);
    assert(strstr(out, "\\r") != NULL);
    assert(strstr(out, "\\t") != NULL);

    ParseResult pr = parse_JSON(out);
    assert(pr.success == 1 && pr.root != NULL);

    size_t out_len = 0;
    const char *got = pr.root->getStringLen(pr.root, "ctrl", &out_len);
    assert(got != NULL && out_len == 32);
    for (int i = 0; i < 32; i++) {
        assert((unsigned char)got[i] == (unsigned char)i);
    }

    free(out);
    RELEASE((Object *)pr.root);
    RELEASE((Object *)obj);
    printf("[PASS] 1. control chars 32 roundtrip\n");
}

static void test_embedded_nul_and_utf8(void) {
    ParseResult pr = parse_JSON("{\"s\":\"ABC\\u0000DEF\",\"u\":\"투스🦊한글\"}");
    assert(pr.success == 1 && pr.root != NULL);

    size_t slen = 0;
    const char *s = pr.root->getStringLen(pr.root, "s", &slen);
    assert(s != NULL && slen == 7);
    assert(memcmp(s, "ABC\0DEF", 7) == 0);

    const char *u = pr.root->getString(pr.root, "u");
    assert(u != NULL && strcmp(u, "투스🦊한글") == 0);

    char *out = pr.root->toString(pr.root);
    assert(out != NULL);
    assert(strstr(out, "ABC\\u0000DEF") != NULL);
    assert(strstr(out, "투스🦊한글") != NULL);

    ParseResult pr2 = parse_JSON(out);
    assert(pr2.success == 1 && pr2.root != NULL);
    size_t slen2 = 0;
    const char *s2 = pr2.root->getStringLen(pr2.root, "s", &slen2);
    assert(s2 != NULL && slen2 == 7 && memcmp(s2, "ABC\0DEF", 7) == 0);

    free(out);
    RELEASE((Object *)pr2.root);
    RELEASE((Object *)pr.root);
    printf("[PASS] 2. embedded NUL (7 bytes) & UTF-8 roundtrip\n");
}

static void check_number_roundtrip(double val, const char *exact_expected) {
    JSONNode *obj = new_JSON_Object();
    JsonValue *jv = new_json_number(val);
    assert(obj && jv);
    obj->put(obj, "n", (Object *)jv);
    RELEASE((Object *)jv);

    char *out = obj->toString(obj);
    assert(out != NULL);
    if (exact_expected) {
        char expect_buf[128];
        snprintf(expect_buf, sizeof(expect_buf), "{\"n\":%s}", exact_expected);
        assert(strcmp(out, expect_buf) == 0);
    }

    ParseResult pr = parse_JSON(out);
    if (!pr.success) {
        fprintf(stderr, "  [FAIL] reparse %s : %s\n", out, pr.error);
    }
    assert(pr.success == 1 && pr.root != NULL);
    JsonValue *parsed = json_as_value(pr.root->get(pr.root, "n"));
    assert(parsed != NULL && parsed->type == J_NUMBER);
    assert(parsed->number == val);

    free(out);
    RELEASE((Object *)pr.root);
    RELEASE((Object *)obj);
}

static void test_numbers_and_specials(void) {
    check_number_roundtrip(123456789.123456, NULL);
    check_number_roundtrip(9007199254740991.0, "9007199254740991");
    check_number_roundtrip(-9007199254740991.0, "-9007199254740991");
    check_number_roundtrip(1796448267.0, "1796448267");
    check_number_roundtrip(0.1, "0.1");
    check_number_roundtrip(DBL_MAX, NULL);
    check_number_roundtrip(DBL_MIN, NULL);
    check_number_roundtrip(-0.0, "0");

    /* [JSON-6] 비정규수 직렬화 → 재파싱 왕복 (관측 → 시험으로 승격) */
    double sub = DBL_MIN / 1024.0;
    JSONNode *sobj = new_JSON_Object();
    JsonValue *sjv = new_json_number(sub);
    assert(sobj && sjv);
    sobj->put(sobj, "sub", (Object *)sjv);
    RELEASE((Object *)sjv);
    char *sout = sobj->toString(sobj);
    assert(sout != NULL && strstr(sout, "null") == NULL);
    ParseResult spr = parse_JSON(sout);
    printf("[INFO] subnormal serialized=%s reparse_success=%d (%s)\n",
           sout, spr.success, spr.success ? "OK" : spr.error);
    assert(spr.success == 1 && spr.root != NULL);
    JsonValue *sv = json_as_value(spr.root->get(spr.root, "sub"));
    assert(sv != NULL && sv->type == J_NUMBER && sv->number == sub);
    RELEASE((Object *)spr.root);
    free(sout);
    RELEASE((Object *)sobj);

    /* 비정규수 최솟값(DBL_TRUE_MIN) 왕복 */
    check_number_roundtrip(4.9406564584124654e-324, NULL);

    /* NaN / +Inf / -Inf -> null 정책 */
    double specials[3] = { (double)NAN, (double)INFINITY, -(double)INFINITY };
    for (int i = 0; i < 3; i++) {
        JSONNode *obj = new_JSON_Object();
        JsonValue *jv = new_json_number(specials[i]);
        assert(obj && jv);
        obj->put(obj, "x", (Object *)jv);
        RELEASE((Object *)jv);
        char *out = obj->toString(obj);
        assert(out != NULL && strcmp(out, "{\"x\":null}") == 0);
        free(out);
        RELEASE((Object *)obj);
    }

    printf("[PASS] 3-4. double precision, subnormal roundtrip & NaN/Inf/-0.0 policy\n");
}

static void test_lc_numeric_serialization(void) {
    char saved[128];
    const char *applied = apply_comma_locale(saved, sizeof(saved));

    if (!applied) {
        printf("[SKIP] 5. comma-decimal locale unavailable (not installed, or built without -DJSON_TEST_LOCALE)\n");
        return;
    }

    JSONNode *obj = new_JSON_Object();
    JsonValue *jv = new_json_number(1.25);
    assert(obj && jv);
    obj->put(obj, "value", (Object *)jv);
    RELEASE((Object *)jv);

    char *out = obj->toString(obj);
    assert(out != NULL);
    assert(strcmp(out, "{\"value\":1.25}") == 0);

    free(out);
    RELEASE((Object *)obj);

    /* 이후 테스트에 영향 없도록 즉시 복원 */
    restore_locale(saved);
    printf("[PASS] 5. LC_NUMERIC=%s serialization normalized to '.'\n", applied);
}

static void test_escapes_and_surrogates(void) {
    /* 정상 이스케이프 8종 */
    ParseResult ok = parse_JSON("{\"ok\":\"\\\"\\\\\\/\\b\\f\\n\\r\\t\"}");
    assert(ok.success == 1 && ok.root != NULL);
    const char *s = ok.root->getString(ok.root, "ok");
    assert(s != NULL && strcmp(s, "\"\\/\b\f\n\r\t") == 0);
    RELEASE((Object *)ok.root);

    /* 잘못된 이스케이프 거부 (JSON-3) */
    const char *bad_escapes[] = {
        "{\"e\":\"\\q\"}",
        "{\"e\":\"\\x41\"}",
        "{\"e\":\"\\v\"}",
        "{\"e\":\"\\a\"}",
        "{\"e\":\"\\'\"}",
        "{\"e\":\"\\\x01\"}",
        NULL
    };
    for (int i = 0; bad_escapes[i]; i++) {
        ParseResult pr = parse_JSON(bad_escapes[i]);
        assert(pr.success == 0 && pr.root == NULL);
        assert(strstr(pr.error, "Invalid escape sequence!") != NULL);
    }

    /* 잘못된 Unicode surrogate 기존 거부 정책 유지 */
    const char *bad_surrogates[] = {
        "{\"u\":\"\\uD800\"}",
        "{\"u\":\"\\uD800\\u0041\"}",
        "{\"u\":\"\\uDC00\"}",
        NULL
    };
    for (int i = 0; bad_surrogates[i]; i++) {
        ParseResult pr = parse_JSON(bad_surrogates[i]);
        assert(pr.success == 0 && pr.root == NULL);
    }

    printf("[PASS] 6. valid 8 escapes, invalid escapes rejected, invalid surrogates rejected\n");
}

/* [JSON-4] RFC 8259 숫자 문법 — 수용 13 / 거부 22 (클순 단독 프로브와 동일 집합) */
static void test_strict_number_grammar(void) {
    const char *good[] = {
        "[0]", "[-0]", "[10]", "[0.5]", "[-12.75e+3]", "[1E5]", "[1e-5]", "[0e0]",
        "[123456789012345678901234567890]",
        "[4.9406564584124654e-324]", "[2.2250738585072014e-308]", "[1e-400]",
        "[7 ]",
        NULL
    };
    const char *bad[] = {
        "[0x1A]", "[-0x10]", "[0x1p4]", "[-.5]", "[.5]", "[1.]", "[01]", "[-01]",
        "[-]", "[1e]", "[1e+]", "[+1]", "[1.e5]", "[00]", "[1ee5]",
        "[inf]", "[-inf]", "[nan]", "[-nan]", "[1e999]", "[-1e999]", "[1x]",
        NULL
    };

    int n_good = 0;
    int n_bad = 0;

    for (int i = 0; good[i]; i++) {
        ParseResult pr = parse_JSON(good[i]);
        if (!pr.success) {
            fprintf(stderr, "  [FAIL] should accept %s : %s\n", good[i], pr.error);
        }
        assert(pr.success == 1 && pr.root != NULL);
        assert(pr.root->length(pr.root) == 1);
        RELEASE((Object *)pr.root);
        n_good++;
    }

    for (int i = 0; bad[i]; i++) {
        ParseResult pr = parse_JSON(bad[i]);
        if (pr.success) {
            fprintf(stderr, "  [FAIL] should reject %s\n", bad[i]);
            RELEASE((Object *)pr.root);
        }
        assert(pr.success == 0 && pr.root == NULL);
        n_bad++;
    }

    /* 오류 메시지 계약 (기존 문구 유지 확인) */
    ParseResult lz = parse_JSON("[01]");
    assert(lz.success == 0 && strstr(lz.error, "Leading zero not allowed") != NULL);

    printf("[PASS] 7. JSON-4 strict number grammar (%d accept / %d reject)\n", n_good, n_bad);
}

/* [JSON-4] 콤마 소수점 locale 에서 "[1,25]" 를 [1.25] 로 오독하지 않음 */
static void test_locale_misread_blocked(void) {
    /* C locale: [1,25] 는 원소 2개 */
    ParseResult c = parse_JSON("[1,25]");
    assert(c.success == 1 && c.root != NULL);
    assert(c.root->length(c.root) == 2);
    JsonValue *a = json_as_value(c.root->getIndex(c.root, 0));
    JsonValue *b = json_as_value(c.root->getIndex(c.root, 1));
    assert(a && b && a->number == 1.0 && b->number == 25.0);
    RELEASE((Object *)c.root);

    char saved[128];
    const char *applied = apply_comma_locale(saved, sizeof(saved));

    if (!applied) {
        printf("[SKIP] 8. comma-decimal part unavailable (C locale part PASS)\n");
        return;
    }

    /* 오독([1.25]) 대신 명시적 실패여야 함 — JSON-5 해소 전까지의 계약 */
    ParseResult d = parse_JSON("[1,25]");
    if (d.success) {
        fprintf(stderr, "  [FAIL] [1,25] accepted under %s\n", applied);
        RELEASE((Object *)d.root);
    }
    assert(d.success == 0 && d.root == NULL);
    assert(strstr(d.error, "Number token mismatch") != NULL);

    restore_locale(saved);
    printf("[PASS] 8. LC_NUMERIC=%s : [1,25] misread blocked (explicit error)\n", applied);
}

int main(void) {
    test_control_chars_32();
    test_embedded_nul_and_utf8();
    test_numbers_and_specials();
    test_lc_numeric_serialization();
    test_escapes_and_surrogates();
    test_strict_number_grammar();
    test_locale_misread_blocked();
    printf("ALL JSON V3 GATE UNIT CHECKS PASSED\n");
    return 0;
}