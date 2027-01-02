#ifndef HTTP_REQUEST_BUILDER_H
#define HTTP_REQUEST_BUILDER_H

#include "hashmap.h"
#include <stddef.h>

void normalize_path(char* path);
char* url_encode(const char* str);
char* json_escape(const char* str);
char* multipart_filename_escape(const char* str);

/* 맵의 문자열 항목을 본문 문자열로 만들어 돌려주며, 결과는 호출자가 free한다.
 * out_len은 NULL이어도 되고 실패하면 0이다. 메모리가 모자라면 잘린 본문 대신 NULL을 돌려주고
 * errno를 ENOMEM으로 둔다. data가 NULL이거나 build_form_body에서 맵이 비어 있어도 NULL이며
 * 이때 errno는 바꾸지 않는다. */
char* build_form_body(HashMap* data, size_t* out_len);
char* build_json_body(HashMap* data, size_t* out_len);

#endif /* HTTP_REQUEST_BUILDER_H */