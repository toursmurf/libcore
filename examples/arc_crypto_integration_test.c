/**
 * @file arc_crypto_integration_test.c
 * @brief 🇰🇷 OpenSSL 기반의 AES 암복호화, SHA 해시, Base64 인코딩/디코딩 통합 검증 예제입니다.
 * 🇬🇧 OpenSSL-based AES encryption/decryption, SHA hashing, and Base64 encoding/decoding integrated verification example.
 * @note  This example strictly follows the ARC memory management rules.
 */

#include "crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdint.h>

/* [CRYPTO-1] 계약 검증 카운터 */
static int g_fail = 0;

static void expect(bool cond, const char* name) {
    printf("  [%s] %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) g_fail++;
}

int main() {
    printf("==================================================\n");
    printf("🛡️ [libcore v1.0] Crypto 모듈 통합 검증 테스트 🛡️\n");
    printf("==================================================\n\n");

    /* --- Phase 1: Hash --- */
    printf(">>> [Phase 1] SHA-256 테스트...\n");
    Hasher* sha256 = new_Hasher("SHA256"); // 하이픈 제거 버전이 더 안전할 수 있음
    if (!sha256) sha256 = new_Hasher("SHA-256"); // 재시도

    if (sha256) {
        const char* pass = "Imperial_Password_123!";
        String* res = sha256->hash(sha256, pass);
        if (res) {
            printf("  [+] 원본: %s\n", pass);
            printf("  [+] 해시: %s\n", res->value);
            printf("  [+] 해시 길이: %zu 글자\n", strlen(res->value));
            bool ok = sha256->verify(sha256, pass, res->value);
            printf("  [+] 검증: %s\n", ok ? "SUCCESS" : "FAIL");
            RELEASE((Object*)res);
        }
        RELEASE((Object*)sha256);
    } else {
        printf("  [-] 에러: SHA-256 엔진 로드 실패!\n");
    }

		/* --- Phase 1.5: SHA-512 (중화기 추가 테스트) --- */
    printf("\n>>> [Phase 1.5] SHA-512 엔진 가동 (512-bit Power!)...\n");
    Hasher* sha512 = new_Hasher("SHA512");
    if (sha512) {
      const char* msg = "Imperial_Top_Secret_Data_512";
      String* res = sha512->hash(sha512, msg);
      if (res) {
        printf("  [+] 원본: %s\n", msg); // 256보다 훨씬 깁니다!
        printf("  [+] SHA-512 결과: %s\n", res->value); // 256보다 훨씬 깁니다!
        printf("  [+] 해시 길이: %zu 글자\n", strlen(res->value));
        bool ok = sha512->verify(sha512, msg, res->value);
        printf("  [+] 검증: %s\n", ok ? "SUCCESS" : "FAIL");
        RELEASE((Object*)res);
      }
      RELEASE((Object*)sha512);
    }


    /* --- Phase 2: AES --- */
    printf("\n>>> [Phase 2] AES-256-CBC 테스트...\n");
    Cipher* aes = new_Cipher("AES-256-CBC");
    if (aes) {
        /* [CRYPTO-1] 테스트용 고정 Key(32)/IV(16) — 실서비스에서는 안전한 난수 키 사용 */
        uint8_t key[32];
        uint8_t iv[16];
        for (int i = 0; i < 32; i++) key[i] = (uint8_t)(0xA0 + i);
        for (int i = 0; i < 16; i++) iv[i] = (uint8_t)(0x10 + i);

        if (!aes->init(aes, key, sizeof(key), iv, sizeof(iv))) {
            printf("  [-] 에러: AES init 실패!\n");
            g_fail++;
        }

        const char* msg = "Top Secret Message from Core!";
        printf("  [+] 평문: %s\n", msg);

        ByteBuffer* enc = aes->encrypt(aes, (uint8_t*)msg, strlen(msg));
        if (enc) {
            char* b64 = Base64_encode(enc->data, enc->write_pos);
            if (b64) {
                printf("  [+] 암호(B64): %s\n", b64);
                free(b64);
            }

            ByteBuffer* dec = aes->decrypt(aes, enc->data, enc->write_pos);
            if (dec) {
                printf("  [+] 복호화: %.*s\n", (int)dec->write_pos, (char*)dec->data);
                expect(dec->write_pos == strlen(msg) &&
                       memcmp(dec->data, msg, strlen(msg)) == 0, "왕복 복호화 일치");
                RELEASE((Object*)dec);
            } else {
                expect(false, "왕복 복호화 일치");
            }
            RELEASE((Object*)enc);
        } else {
            expect(false, "init 후 암호화 성공");
        }
        RELEASE((Object*)aes);
    } else {
        printf("  [-] 에러: AES 엔진 로드 실패!\n");
        g_fail++;
    }

    /* --- Phase 3: CRYPTO-1 Cipher 계약 (fail-closed) --- */
    printf("\n>>> [Phase 3] CRYPTO-1 Cipher 계약 검증...\n");
    Cipher* c = new_Cipher("AES-256-CBC");
    if (c) {
        const char* msg = "contract";
        uint8_t k32[32], k16[16], iv16[16], iv8[8];
        memset(k32, 0x11, sizeof(k32));
        memset(k16, 0x22, sizeof(k16));
        memset(iv16, 0x33, sizeof(iv16));
        memset(iv8, 0x44, sizeof(iv8));

        /* 1) init 미호출 → encrypt/decrypt NULL */
        ByteBuffer* r = c->encrypt(c, (const uint8_t*)msg, strlen(msg));
        expect(r == NULL, "init 미호출 encrypt → NULL");
        if (r) RELEASE((Object*)r);
        r = c->decrypt(c, k32, 16);
        expect(r == NULL, "init 미호출 decrypt → NULL");
        if (r) RELEASE((Object*)r);

        /* 2) 짧은 key / 짧은 IV / 0 길이 → init false */
        expect(!c->init(c, k16, sizeof(k16), iv16, sizeof(iv16)), "16바이트 key → init false");
        expect(!c->init(c, k32, sizeof(k32), iv8, sizeof(iv8)), "8바이트 IV → init false");
        expect(!c->init(c, k32, 0, iv16, sizeof(iv16)), "key_len 0 → init false");

        uint8_t k48[48], iv24[24];
        memset(k48, 0x55, sizeof(k48));
        memset(iv24, 0x66, sizeof(iv24));
        expect(!c->init(c, k48, sizeof(k48), iv16, sizeof(iv16)), "48바이트 key(긴 key) → init false");
        expect(!c->init(c, k32, sizeof(k32), iv24, sizeof(iv24)), "24바이트 IV(긴 IV) → init false");

        /* 3) 정상 init → 동작 */
        expect(c->init(c, k32, sizeof(k32), iv16, sizeof(iv16)), "32/16 init → true");
        r = c->encrypt(c, (const uint8_t*)msg, strlen(msg));
        expect(r != NULL, "정상 init 후 encrypt 성공");
        if (r) RELEASE((Object*)r);

        /* 4) 잘못된 재init → 이전 키 잔여 없이 fail-closed */
        expect(!c->init(c, k16, sizeof(k16), iv16, sizeof(iv16)), "재init 16바이트 key → false");
        expect(c->key_len == 0 && c->iv_len == 0, "실패한 재init 후 key_len/iv_len == 0");
        bool zeroed = true;
        for (size_t i = 0; i < sizeof(c->key); i++) if (c->key[i]) zeroed = false;
        for (size_t i = 0; i < sizeof(c->iv); i++) if (c->iv[i]) zeroed = false;
        expect(zeroed, "실패한 재init 후 key/iv 버퍼 0");
        r = c->encrypt(c, (const uint8_t*)msg, strlen(msg));
        expect(r == NULL, "실패한 재init 후 encrypt → NULL");
        if (r) RELEASE((Object*)r);

        /* 5) 정상 init 반복 → 새 키 적용 (같은 평문, 다른 암호문 + 새 키로 왕복) */
        uint8_t k32b[32];
        memset(k32b, 0x77, sizeof(k32b));
        ByteBuffer* e1 = NULL;
        ByteBuffer* e2 = NULL;
        if (c->init(c, k32, sizeof(k32), iv16, sizeof(iv16))) {
            e1 = c->encrypt(c, (const uint8_t*)msg, strlen(msg));
        }
        if (c->init(c, k32b, sizeof(k32b), iv16, sizeof(iv16))) {
            e2 = c->encrypt(c, (const uint8_t*)msg, strlen(msg));
        }
        expect(e1 && e2 && (e1->write_pos != e2->write_pos ||
               memcmp(e1->data, e2->data, e1->write_pos) != 0), "재init 후 새 키로 암호문 변경");
        ByteBuffer* d2 = e2 ? c->decrypt(c, e2->data, e2->write_pos) : NULL;
        expect(d2 && d2->write_pos == strlen(msg) &&
               memcmp(d2->data, msg, strlen(msg)) == 0, "새 키로 왕복 복호화 일치");
        if (d2) RELEASE((Object*)d2);
        if (e1) RELEASE((Object*)e1);
        if (e2) RELEASE((Object*)e2);

        /* 6) INT_MAX 경계 초과 길이 → 데이터 접근 전 거부
         *    (실제 버퍼는 8바이트뿐 — 길이 검사가 없으면 ASan/Valgrind가 잡음) */
        r = c->encrypt(c, (const uint8_t*)msg, (size_t)INT_MAX);
        expect(r == NULL, "encrypt len=INT_MAX → NULL");
        if (r) RELEASE((Object*)r);
        r = c->decrypt(c, (const uint8_t*)msg, (size_t)INT_MAX);
        expect(r == NULL, "decrypt len=INT_MAX → NULL");
        if (r) RELEASE((Object*)r);
        r = c->encrypt(c, (const uint8_t*)msg, SIZE_MAX);
        expect(r == NULL, "encrypt len=SIZE_MAX → NULL");
        if (r) RELEASE((Object*)r);

        RELEASE((Object*)c);
    } else {
        printf("  [-] 에러: AES 엔진 로드 실패!\n");
        g_fail++;
    }

    /* --- Phase 4: 미지원 cipher 거부 + 반복 생성·해제 --- */
    printf("\n>>> [Phase 4] 미지원 cipher 거부 / 반복 생성·해제...\n");
    const char* rejected[] = { "AES-256-GCM", "AES-128-GCM", "ChaCha20-Poly1305", "AES-256-ECB",
                               "id-aes128-wrap", "id-aes128-wrap-pad", "id-aes256-wrap-pad", NULL };
    for (int i = 0; rejected[i]; i++) {
        Cipher* x = new_Cipher(rejected[i]);
        char name[80];
        snprintf(name, sizeof(name), "미지원 %s → new_Cipher NULL", rejected[i]);
        expect(x == NULL, name);
        if (x) RELEASE((Object*)x);
    }

    {
        uint8_t k[32], v[16];
        memset(k, 0x5A, sizeof(k));
        memset(v, 0xA5, sizeof(v));
        const char* msg = "loop";
        int ok_count = 0;
        for (int i = 0; i < 1000; i++) {
            Cipher* x = new_Cipher("AES-256-CBC");
            if (!x) break;
            if (x->init(x, k, sizeof(k), v, sizeof(v))) {
                ByteBuffer* e = x->encrypt(x, (const uint8_t*)msg, strlen(msg));
                if (e) {
                    ByteBuffer* d = x->decrypt(x, e->data, e->write_pos);
                    if (d) {
                        if (d->write_pos == strlen(msg)) ok_count++;
                        RELEASE((Object*)d);
                    }
                    RELEASE((Object*)e);
                }
            }
            RELEASE((Object*)x);
        }
        expect(ok_count == 1000, "생성·init·왕복·해제 1000회");
    }

    printf("\n==================================================\n");
    if (g_fail == 0) {
        printf("✅ 모든 테스트 완료 (Segfault Zero!)\n");
    } else {
        printf("❌ 실패 %d건\n", g_fail);
    }
    printf("==================================================\n");

    return g_fail == 0 ? 0 : 1;
}