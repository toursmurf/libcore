#ifndef CRYPTO_H
	#define CRYPTO_H

	#include "object.h"
	#include "bytebuffer.h"
	#include "string_obj.h"
	#include <stdint.h>
	#include <stdbool.h>

	#ifdef __cplusplus
	extern "C" {
	#endif

	/* ==========================================
	 * 1. Hasher (단방향 메시지 다이제스트)
	 * 지원: OpenSSL digest 이름 (예: "SHA256", "SHA512")
	 * - hash(): 다이제스트를 hex 문자열로 반환
	 * - verify(): 다시 해시해서 hex 문자열 비교
	 * 주의: 비밀번호 저장용 KDF가 아님 (salt / stretching 없음).
	 *       BCRYPT 등 비밀번호 해시는 지원하지 않음.
	 * ========================================== */
	typedef struct Hasher Hasher;

	struct Hasher {
	    Object base; // ARC 호환

	    char algo[32]; // 알고리즘 이름
	    void* ctx;     // [PRIVATE] OpenSSL EVP_MD_CTX 은닉

	    // VTable
	    String* (*hash)(Hasher* self, const char* plain_text);
	    bool (*verify)(Hasher* self, const char* plain_text, const char* hashed_text);
	};

	Hasher* new_Hasher(const char* algo);

	/* ==========================================
	 * 2. Cipher (양방향 대칭키 암복호화)
	 * 지원: 고정 Key/IV 길이의 비-AEAD 대칭 cipher (예: "AES-256-CBC")
	 * 계약 (CRYPTO-1):
	 * - init() 호출 필수. init 전 encrypt/decrypt는 NULL (fail-closed)
	 * - key_len / iv_len은 cipher 요구 길이와 정확히 일치해야 함
	 *   (AES-256-CBC: key 32, iv 16). 불일치 시 init()은 false
	 * - init() 실패 시 이전 Key/IV도 지워짐 → 다시 init() 필요
	 * - init() 재호출 시 기존 Key/IV와 EVP Context 상태를 먼저 정리
	 * - 해제 시 Key/IV는 OPENSSL_cleanse로 지워짐
	 * - 입력 길이: len + block_size <= INT_MAX (초과 시 NULL)
	 * - 호출자 책임: CBC 등에서 같은 Key로 같은 IV를 재사용하지 말 것
	 *   (메시지마다 새 IV로 init. 자동 IV 생성은 제공하지 않음)
	 * 미지원 (new_Cipher가 NULL 반환):
	 * - AEAD (AES-GCM, CCM, OCB, ChaCha20-Poly1305 등) — 인증 태그 처리 없음
	 * - 가변 Key 길이 cipher (BF, RC4 등)
	 * - IV 없는 모드 (AES-ECB 등)
	 * - Key Wrap 모드 (id-aes*-wrap, id-aes*-wrap-pad)
	 * ========================================== */
	typedef struct Cipher Cipher;

	struct Cipher {
	    Object base; // ARC 호환

	    char algo[32];
	    void* ctx;   // [PRIVATE] OpenSSL EVP_CIPHER_CTX 포인터 은닉

	    //  SNMPv3 대응: 동적 Key/IV 저장 공간
	    uint8_t key[64];
	    uint8_t iv[64];
	    size_t key_len;
	    size_t iv_len;

	    // VTable ( init 시그니처 완벽 동기화 완료!!)
	    bool (*init)(Cipher* self, const uint8_t* key, size_t key_len, const uint8_t* iv, size_t iv_len);
	    ByteBuffer* (*encrypt)(Cipher* self, const uint8_t* plain_data, size_t len);
	    ByteBuffer* (*decrypt)(Cipher* self, const uint8_t* encrypted_data, size_t len);
	};

	Cipher* new_Cipher(const char* algo);

	/* ==========================================
	 * 3. Base64 유틸리티
	 * ========================================== */
	char* Base64_encode(const uint8_t* data, size_t len);
	uint8_t* Base64_decode(const char* base64_str, size_t* out_len);

	/* ==========================================
	 * 4. Pure Libcore Crypto (No External Dependency)
	 * ========================================== */
	void Crypto_SHA1(const uint8_t* data, size_t len, uint8_t out_hash[20]);
	char* Crypto_Base64Encode(const uint8_t* data, size_t len);

	#ifdef __cplusplus
	}
	#endif

	#endif // CRYPTO_H