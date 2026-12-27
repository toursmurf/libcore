#include "multipart_writer.h"
#include "http_request_builder.h"
#include "http_client.h"
#include "arraylist.h"
#include "string_obj.h"
#include <stdlib.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <stdatomic.h>

void generate_multipart_boundary(char* buf, size_t size) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    static _Atomic unsigned int multipart_counter = 0;
    unsigned int count = atomic_fetch_add(&multipart_counter, 1);
    snprintf(buf, size, "----WebCoreFormBoundary%08lX%04X%04X",
             (long)tv.tv_usec, getpid() & 0xFFFF, count & 0xFFFF);
}

static const char* infer_mime_type(const char* filename) {
    if (!filename) return "application/octet-stream";
    const char* ext = strrchr(filename, '.');
    if (!ext) return "application/octet-stream";
    if (strcasecmp(ext, ".json") == 0) return "application/json";
    if (strcasecmp(ext, ".png") == 0) return "image/png";
    if (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0) return "image/jpeg";
    if (strcasecmp(ext, ".txt") == 0) return "text/plain";
    return "application/octet-stream";
}

/* 필드 이름은 헤더의 따옴표 안에 그대로 들어간다. 따옴표, 역슬래시, 줄바꿈이 있으면 거부한다. */
static bool is_valid_field_name(const char* name) {
    return name && !strpbrk(name, "\"\\\r\n");
}

/* len바이트를 모두 보냈을 때만 true */
static bool send_all(HttpTransport* transport, const void* buf, size_t len) {
    return HttpTransport_send(transport, buf, len) == (ssize_t)len;
}

/* 합계가 ssize_t로 돌려줄 수 있는 범위를 넘으면 false */
static bool add_length(size_t* total, size_t len) {
    if (len > (size_t)(SIZE_MAX / 2) - *total) return false;
    *total += len;
    return true;
}

/* 서식 문자열을 잘림 없이 보내고 길이를 돌려준다. transport가 NULL이면 길이만 센다. 실패하면 -1. */
static ssize_t emit_format(HttpTransport* transport, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (len < 0) return -1;

    if (transport) {
        char* buf = (char*)malloc((size_t)len + 1);
        if (!buf) return -1;
        va_start(args, fmt);
        int written = vsnprintf(buf, (size_t)len + 1, fmt, args);
        va_end(args);
        bool ok = written == len && send_all(transport, buf, (size_t)len);
        free(buf);
        if (!ok) return -1;
    }
    return len;
}

/* 맵의 키를 모두 담은 목록. 메모리가 모자라 하나라도 빠지면 NULL. */
static ArrayList* get_all_keys(HashMap* map) {
    ArrayList* keys = map->keys(map);
    if (keys && keys->getSize(keys) != map->getSize(map)) {
        RELEASE((Object*)keys);
        return NULL;
    }
    return keys;
}

static ssize_t process_multipart(HashMap* data, HashMap* files, const char* boundary, HttpTransport* transport, bool action_send) {
    size_t total_len = 0;
    HttpTransport* out = action_send ? transport : NULL;
    ssize_t len;

    if (action_send && (!transport || !transport->sock)) return -1;

    if (data) {
        ArrayList* keys = get_all_keys(data);
        if (keys) {
            for (int i = 0; i < keys->getSize(keys); i++) {
                String* k = (String*)keys->get(keys, i);
                String* v = (String*)data->get(data, k->c_str(k));
                if (k && v) {
                    if (!is_valid_field_name(k->c_str(k))) {
                        RELEASE((Object*)keys);
                        return -1;
                    }
                    len = emit_format(out, "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n",
                                      boundary, k->c_str(k), v->c_str(v));
                    if (len < 0 || !add_length(&total_len, (size_t)len)) {
                        RELEASE((Object*)keys);
                        return -1;
                    }
                }
            }
            RELEASE((Object*)keys);
        } else {
            return -1;
        }
    }

    if (files) {
        ArrayList* keys = get_all_keys(files);
        if (keys) {
            for (int i = 0; i < keys->getSize(keys); i++) {
                String* k = (String*)keys->get(keys, i);
                HttpMultipartFile* f = (HttpMultipartFile*)files->get(files, k->c_str(k));

                if (k && f && f->filename) {
                    const char* fname_cstr = f->filename->c_str(f->filename);
                    const char* ctype_cstr = f->content_type ? f->content_type->c_str(f->content_type) : NULL;
                    if (!is_valid_field_name(k->c_str(k)) || (ctype_cstr && strpbrk(ctype_cstr, "\r\n"))) {
                        RELEASE((Object*)keys);
                        return -1;
                    }
                    size_t file_actual_size = f->size;

                    if (f->data == NULL) {
                        struct stat st;
                        if (stat(fname_cstr, &st) == 0) {
                            file_actual_size = st.st_size;
                        } else {
                            RELEASE((Object*)keys);
                            return -1;
                        }
                    }

                    char* safe_fname = multipart_filename_escape(fname_cstr);
                    if (!safe_fname) { RELEASE((Object*)keys); return -1; }

                    const char* mime = ctype_cstr ? ctype_cstr : infer_mime_type(safe_fname);

                    len = emit_format(out,
                             "--%s\r\n"
                             "Content-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                             "Content-Type: %s\r\n\r\n",
                             boundary, k->c_str(k), safe_fname, mime);
                    free(safe_fname);
                    if (len < 0 || !add_length(&total_len, (size_t)len) || !add_length(&total_len, file_actual_size)) {
                        RELEASE((Object*)keys);
                        return -1;
                    }

                    if (action_send) {
                        if (f->data) {
                            if (!send_all(transport, f->data, f->size)) {
                                RELEASE((Object*)keys);
                                return -1;
                            }
                        } else {
                            FILE* fp = fopen(fname_cstr, "rb");
                            if (!fp) { RELEASE((Object*)keys); return -1; }
                            char chunk[65536];
                            size_t remain = file_actual_size; /* 알린 길이만큼만 보낸다 */
                            while (remain > 0) {
                                size_t n = fread(chunk, 1, remain < sizeof(chunk) ? remain : sizeof(chunk), fp);
                                if (n == 0 || !send_all(transport, chunk, n)) {
                                    fclose(fp);
                                    RELEASE((Object*)keys);
                                    return -1;
                                }
                                remain -= n;
                            }
                            fclose(fp);
                        }
                    }

                    if (!add_length(&total_len, 2) || (action_send && !send_all(transport, "\r\n", 2))) {
                        RELEASE((Object*)keys);
                        return -1;
                    }
                }
            }
            RELEASE((Object*)keys);
        } else {
            return -1;
        }
    }

    len = emit_format(out, "--%s--\r\n", boundary);
    if (len < 0 || !add_length(&total_len, (size_t)len)) return -1;

    return (ssize_t)total_len;
}

/* 길이를 계산한 뒤 전송이 끝날 때까지 data, files와 디스크 파일의 내용이 바뀌지 않아야 한다.
 * 그 사이에 바뀌면 알린 Content-Length와 본문 길이가 어긋날 수 있다. */
ssize_t MultipartWriter_calculate_length(HashMap* data, HashMap* files, const char* boundary) {
    return process_multipart(data, files, boundary, NULL, false);
}

int MultipartWriter_stream_send(HashMap* data, HashMap* files, const char* boundary, HttpTransport* transport) {
    if (process_multipart(data, files, boundary, transport, true) < 0) return -1;
    return 0;
}
