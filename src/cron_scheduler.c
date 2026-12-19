#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE) && !defined(_POSIX_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "cron_scheduler.h"
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    CRON_NAME_SIZE   = 64,
    CRON_INITIAL_CAP = 16
};

/*
 * 공개 CronScheduler ABI(232B 크기·필드 오프셋)와 힙 할당 횟수(인스턴스당 본체 1회 + jobs 1회)를
 * 유지하면서 전역 고정 용량이나 전역 뮤텍스 없이 종료 요청(running = false)과
 * 종료 확인(pthread_join == 0) 상태를 분리 추적하기 위한 인스턴스별 비공개 확장 구조체입니다.
 * 첫 멤버가 CronScheduler pub이므로 C 표준(§6.7.2.1)에 의해 &impl->pub와 impl의 주소가 일치하며,
 * join_state는 해당 인스턴스의 self->lock 내부에서만 접근합니다.
 */
typedef enum {
    CRON_JOIN_NONE        = 0,
    CRON_JOIN_IN_PROGRESS = 1,
    CRON_JOIN_UNCONFIRMED = 2
} CronJoinState;

typedef struct {
    CronScheduler pub;
    CronJoinState join_state;
} CronSchedulerImpl;

static const Class _cronSchedulerClass;

static CronSchedulerImpl* cron_get_impl(CronScheduler* self) {
    if (!self || ((const Object*)self)->type != &_cronSchedulerClass) {
        return NULL;
    }
    return (CronSchedulerImpl*)self;
}

typedef struct {
    TimerCallback cb;
    void* ud;
} CronFireArg;

static void cron_secure_zero(void* ptr, size_t len) {
    if (!ptr || len == 0) {
        return;
    }

    volatile unsigned char* p = (volatile unsigned char*)ptr;
    while (len > 0) {
        *p++ = 0;
        len--;
    }
}

static void* fire_callback_thread(void* arg) {
    if (!arg) {
        return NULL;
    }

    CronFireArg*  fire = (CronFireArg*)arg;
    TimerCallback cb   = fire->cb;
    void*         ud   = fire->ud;

    cron_secure_zero(fire, sizeof(CronFireArg));
    free(fire);

    if (cb) {
        cb(ud);
    }

    return NULL;
}

/*
 * 단일 패스 경계 복사: strlen/strcpy류 비경계 함수를 쓰지 않고 src를 최대
 * dst_size(64)바이트까지만 순차 스캔하여 첫 NUL 종료 시점까지 dst에 복사합니다.
 * (호출 중 src 버퍼의 수명 유지 및 불변성은 헤더 1항의 호출자 계약 사항입니다.)
 */
static bool cron_copy_name(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0 || !src) {
        return false;
    }

    memset(dst, 0, dst_size);
    for (size_t i = 0; i < dst_size; i++) {
        char c = src[i];
        if (c == '\0') {
            return true;
        }
        dst[i] = c;
    }

    cron_secure_zero(dst, dst_size);
    return false;
}

/*
 * 고정 상한(max_size) 내에서만 두 이름 버퍼를 비교하며, 상한 내에 반드시
 * NUL 종료가 존재할 때만 일치(true)로 판정합니다.
 */
static bool cron_name_equals(const char* a, const char* b, size_t max_size) {
    if (!a || !b || max_size == 0) {
        return false;
    }

    for (size_t i = 0; i < max_size; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }

    return false;
}

static bool cron_space(unsigned char c) {
    return c == (unsigned char)' '  ||
           c == (unsigned char)'\t' ||
           c == (unsigned char)'\r' ||
           c == (unsigned char)'\n';
}

static bool parse_nonneg_int(const char* s, size_t len, int* out) {
    if (!s || len == 0 || !out) {
        return false;
    }

    int val = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < (unsigned char)'0' || c > (unsigned char)'9') {
            return false;
        }
        int digit = (int)(c - (unsigned char)'0');
        if (val > (INT_MAX - digit) / 10) {
            return false;
        }
        val = val * 10 + digit;
    }

    *out = val;
    return true;
}

static bool parse_field(const char* field, size_t len, int min_val, int max_val, uint64_t* out_bitmap) {
    if (!field || len == 0 || !out_bitmap || min_val < 0 || max_val > 63 || min_val > max_val) {
        return false;
    }

    uint64_t bitmap = 0;
    const char* cur = field;
    const char* end = field + len;

    while (true) {
        if (cur >= end) {
            return false; /* 후행 쉼표("1,") 거부 */
        }

        const char* comma = (const char*)memchr(cur, ',', (size_t)(end - cur));
        const char* seg_end = comma ? comma : end;
        size_t seg_len = (size_t)(seg_end - cur);

        if (seg_len == 0) {
            return false; /* 선행 및 연속 쉼표(",1", "1,,2") 거부 */
        }

        const char* slash = (const char*)memchr(cur, '/', seg_len);
        const char* base_start = cur;
        size_t base_len = seg_len;
        bool has_slash = false;
        int step = 1;

        if (slash) {
            has_slash = true;
            base_len = (size_t)(slash - cur);
            const char* step_start = slash + 1;
            size_t step_len = (size_t)(seg_end - step_start);

            if (!parse_nonneg_int(step_start, step_len, &step) || step <= 0) {
                return false; /* step 0, 음수, 비숫자, 빈 값, 다중 슬래시 거부 */
            }
        }

        if (base_len == 0) {
            return false; /* 슬래시 앞 기준 값 누락("/5") 거부 */
        }

        int from = 0;
        int to   = 0;

        if (base_len == 1 && base_start[0] == '*') {
            from = min_val;
            to   = max_val;
        } else {
            const char* dash = (const char*)memchr(base_start, '-', base_len);
            if (dash) {
                const char* left_start  = base_start;
                size_t      left_len    = (size_t)(dash - base_start);
                const char* right_start = dash + 1;
                size_t      right_len   = (size_t)((base_start + base_len) - right_start);

                if (!parse_nonneg_int(left_start, left_len, &from) ||
                    !parse_nonneg_int(right_start, right_len, &to)) {
                    return false; /* "-5", "5-", "1-2-3", 비숫자 거부 */
                }
                if (from < min_val || to > max_val || from > to) {
                    return false; /* 범위 초과 및 역전 범위("5-2") 거부 */
                }
            } else {
                if (has_slash) {
                    return false; /* 단일 값에 대한 "N/step" 거부 (전체 또는 N-M만 허용) */
                }
                if (!parse_nonneg_int(base_start, base_len, &from)) {
                    return false;
                }
                if (from < min_val || from > max_val) {
                    return false;
                }
                to = from;
            }
        }

        for (int i = from; ; i += step) {
            bitmap |= (UINT64_C(1) << (unsigned int)i);
            if (step > to - i) {
                break;
            }
        }

        if (!comma) {
            break;
        }
        cur = comma + 1;
    }

    if (bitmap == 0) {
        return false;
    }

    *out_bitmap = bitmap;
    return true;
}

static bool parse_cron_expr(const char* expr, CronJob* job) {
    if (!expr || !job) {
        return false;
    }

    const char* fields[6];
    size_t      lens[6];
    int         count = 0;
    const char* p     = expr;

    while (*p != '\0') {
        while (cron_space((unsigned char)*p)) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (count >= 6) {
            return false; /* 7개 이상 필드 거부 */
        }
        fields[count] = p;
        while (*p != '\0' && !cron_space((unsigned char)*p)) {
            p++;
        }
        lens[count] = (size_t)(p - fields[count]);
        count++;
    }

    if (count != 6) {
        return false;
    }

    uint64_t sec = 0, min = 0, hour = 0, day = 0, mon = 0, wday = 0;
    if (!parse_field(fields[0], lens[0], 0, 59, &sec)  ||
        !parse_field(fields[1], lens[1], 0, 59, &min)  ||
        !parse_field(fields[2], lens[2], 0, 23, &hour) ||
        !parse_field(fields[3], lens[3], 1, 31, &day)  ||
        !parse_field(fields[4], lens[4], 1, 12, &mon)  ||
        !parse_field(fields[5], lens[5], 0,  6, &wday)) {
        return false;
    }

    if (sec == 0 || min == 0 || hour == 0 || day == 0 || mon == 0 || wday == 0) {
        return false;
    }

    job->seconds  = sec;
    job->minutes  = min;
    job->hours    = (uint32_t)hour;
    job->days     = (uint32_t)day;
    job->months   = (uint16_t)mon;
    job->weekdays = (uint8_t)wday;

    return true;
}

static bool cron_matches(const CronJob* job, const struct tm* t) {
    if (!job || !t) {
        return false;
    }
    if (t->tm_sec < 0 || t->tm_sec > 59 ||
        t->tm_min < 0 || t->tm_min > 59 ||
        t->tm_hour < 0 || t->tm_hour > 23 ||
        t->tm_mday < 1 || t->tm_mday > 31 ||
        t->tm_mon < 0 || t->tm_mon > 11 ||
        t->tm_wday < 0 || t->tm_wday > 6) {
        return false;
    }

    if (!(job->seconds & (UINT64_C(1) << (unsigned int)t->tm_sec))) {
        return false;
    }
    if (!(job->minutes & (UINT64_C(1) << (unsigned int)t->tm_min))) {
        return false;
    }
    if (!(job->hours & (UINT64_C(1) << (unsigned int)t->tm_hour))) {
        return false;
    }
    if (!(job->days & (UINT64_C(1) << (unsigned int)t->tm_mday))) {
        return false;
    }
    if (!(job->months & (UINT64_C(1) << (unsigned int)(t->tm_mon + 1)))) {
        return false;
    }
    if (!(job->weekdays & (UINT64_C(1) << (unsigned int)t->tm_wday))) {
        return false;
    }

    return true;
}

static void* cron_worker(void* arg) {
    if (!arg) {
        return NULL;
    }

    CronScheduler* self = (CronScheduler*)arg;
    const pthread_t self_tid = pthread_self();
    time_t last_sec = (time_t)-1;

    while (true) {
        time_t now = time(NULL);

        if (pthread_mutex_lock(&self->lock) != 0) {
            break;
        }
        if (!self->running || !pthread_equal(self->cron_worker, self_tid)) {
            pthread_mutex_unlock(&self->lock);
            break;
        }

        if (now != (time_t)-1 && now != last_sec) {
            last_sec = now;
            struct tm t;
            memset(&t, 0, sizeof(t));

            if (localtime_r(&now, &t) != NULL) {
                if (self->jobs != NULL && self->job_count > 0 && self->job_count <= self->job_capacity) {
                    for (int i = 0; i < self->job_count; i++) {
                        CronJob* job = &self->jobs[i];

                        if (cron_matches(job, &t)) {
                            if (job->cb) {
                                CronFireArg* fire = (CronFireArg*)malloc(sizeof(CronFireArg));

                                if (!fire) {
                                    continue;
                                }

                                fire->cb = job->cb;
                                fire->ud = job->ud;

                                pthread_t      tid;
                                pthread_attr_t attr;

                                if (pthread_attr_init(&attr) != 0) {
                                    cron_secure_zero(fire, sizeof(CronFireArg));
                                    free(fire);
                                    continue;
                                }

                                if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0 ||
                                    pthread_create(&tid, &attr, fire_callback_thread, fire) != 0) {
                                    cron_secure_zero(fire, sizeof(CronFireArg));
                                    free(fire);
                                }

                                (void)pthread_attr_destroy(&attr);
                            }
                        }
                    }
                }
            }
        }

        pthread_mutex_unlock(&self->lock);
        const struct timespec ts = { .tv_sec = 0, .tv_nsec = 200000000L };
        (void)nanosleep(&ts, NULL);
    }

    return NULL;
}

static bool CronScheduler_addCron(CronScheduler* self, const char* name, const char* expr, TimerCallback cb, void* ud) {
    if (!self || !name || !expr || !cb) {
        return false;
    }

    CronJob temp;
    (void)sizeof(char[(sizeof(temp.name) == CRON_NAME_SIZE) ? 1 : -1]);
    memset(&temp, 0, sizeof(CronJob));

    if (!cron_copy_name(temp.name, sizeof(temp.name), name)) {
        return false;
    }
    temp.cb = cb;
    temp.ud = ud;

    if (!parse_cron_expr(expr, &temp)) {
        return false;
    }

    if (pthread_mutex_lock(&self->lock) != 0) {
        return false;
    }

    if (self->job_count < 0 || self->job_capacity < 0 ||
        self->job_count > self->job_capacity ||
        (self->job_capacity > 0 && !self->jobs)) {
        pthread_mutex_unlock(&self->lock);
        return false;
    }

    for (int i = 0; i < self->job_count; i++) {
        if (cron_name_equals(self->jobs[i].name, temp.name, CRON_NAME_SIZE)) {
            pthread_mutex_unlock(&self->lock);
            return false;
        }
    }

    if (self->job_count >= self->job_capacity) {
        const size_t max_by_size_t = SIZE_MAX / sizeof(CronJob);
        const int max_cap = (max_by_size_t < (size_t)INT_MAX) ? (int)max_by_size_t : INT_MAX;

        if (self->job_capacity >= max_cap) {
            pthread_mutex_unlock(&self->lock);
            return false;
        }

        int old_cap = self->job_capacity;
        int new_cap = (old_cap <= 0)
            ? ((CRON_INITIAL_CAP <= max_cap) ? CRON_INITIAL_CAP : max_cap)
            : ((old_cap > max_cap / 2) ? max_cap : (old_cap * 2));

        if (new_cap <= old_cap || (size_t)new_cap > max_by_size_t) {
            pthread_mutex_unlock(&self->lock);
            return false;
        }

        CronJob* new_jobs = (CronJob*)realloc(self->jobs, sizeof(CronJob) * (size_t)new_cap);
        if (!new_jobs) {
            pthread_mutex_unlock(&self->lock);
            return false;
        }

        memset(new_jobs + old_cap, 0, sizeof(CronJob) * (size_t)(new_cap - old_cap));

        self->jobs         = new_jobs;
        self->job_capacity = new_cap;
    }

    memcpy(&self->jobs[self->job_count], &temp, sizeof(CronJob));
    self->job_count++;
    pthread_mutex_unlock(&self->lock);

    return true;
}

static bool CronScheduler_removeCron(CronScheduler* self, const char* name) {
    if (!self || !name) {
        return false;
    }

    char target_name[CRON_NAME_SIZE];
    if (!cron_copy_name(target_name, sizeof(target_name), name)) {
        return false;
    }

    if (pthread_mutex_lock(&self->lock) != 0) {
        return false;
    }

    if (self->job_count <= 0 || self->job_capacity <= 0 ||
        self->job_count > self->job_capacity || !self->jobs) {
        pthread_mutex_unlock(&self->lock);
        return false;
    }

    for (int i = 0; i < self->job_count; i++) {
        if (cron_name_equals(self->jobs[i].name, target_name, CRON_NAME_SIZE)) {
            int last = self->job_count - 1;
            if (i != last) {
                memcpy(&self->jobs[i], &self->jobs[last], sizeof(CronJob));
            }
            cron_secure_zero(&self->jobs[last], sizeof(CronJob));
            self->job_count = last;
            pthread_mutex_unlock(&self->lock);
            return true;
        }
    }

    pthread_mutex_unlock(&self->lock);
    return false;
}

static void CronScheduler_start(CronScheduler* self) {
    CronSchedulerImpl* impl = cron_get_impl(self);
    if (!impl) {
        return;
    }

    if (pthread_mutex_lock(&self->lock) != 0) {
        return;
    }
    if (self->running || impl->join_state != CRON_JOIN_NONE) {
        pthread_mutex_unlock(&self->lock);
        return;
    }

    pthread_t new_worker;
    self->running = true;
    if (pthread_create(&new_worker, NULL, cron_worker, self) != 0) {
        self->running = false;
        pthread_mutex_unlock(&self->lock);
        return;
    }
    self->cron_worker = new_worker;
    pthread_mutex_unlock(&self->lock);
}

/*
 * 인스턴스별 비공개 상태(impl->join_state)를 사용하여 워커 종료 요청(running = false)과
 * 종료 확인(pthread_join == 0)을 전역 자원 없이 분리 처리합니다.
 * 첫 pthread_mutex_lock() 실패 시에는 내부 상태를 변경하지 않고 false를 반환합니다.
 */
static bool cron_stop_and_join(CronScheduler* self) {
    CronSchedulerImpl* impl = cron_get_impl(self);
    if (!impl) {
        return false;
    }

    if (pthread_mutex_lock(&self->lock) != 0) {
        return false;
    }

    if (!self->running) {
        bool confirmed = (impl->join_state == CRON_JOIN_NONE);
        pthread_mutex_unlock(&self->lock);
        return confirmed;
    }

    if (pthread_equal(self->cron_worker, pthread_self())) {
        self->running    = false;
        impl->join_state = CRON_JOIN_UNCONFIRMED;
        pthread_mutex_unlock(&self->lock);
        return false;
    }

    self->running    = false;
    impl->join_state = CRON_JOIN_IN_PROGRESS;
    pthread_t worker = self->cron_worker;
    pthread_mutex_unlock(&self->lock);

    int join_rc = pthread_join(worker, NULL);

    if (pthread_mutex_lock(&self->lock) != 0) {
        return false;
    }

    if (join_rc != 0) {
        impl->join_state = CRON_JOIN_UNCONFIRMED;
        pthread_mutex_unlock(&self->lock);
        return false;
    }

    impl->join_state = CRON_JOIN_NONE;
    pthread_mutex_unlock(&self->lock);
    return true;
}

static void CronScheduler_stop(CronScheduler* self) {
    (void)cron_stop_and_join(self);
}

static void CronScheduler_finalize(Object* obj) {
    if (!obj) {
        return;
    }

    CronScheduler* self = (CronScheduler*)obj;
    if (!cron_stop_and_join(self)) {
        /*
         * 잠금 실패 또는 워커 종료 미확인 시 부분 격리 정책 (1.8.x ABI 유지):
         * 활성 워커와의 jobs 버퍼 경쟁 및 사용 중인 뮤텍스 파괴(UB)를 피하기 위해
         * 내부 jobs 해제와 pthread_mutex_destroy()를 보류합니다.
         */
        return;
    }

    if (pthread_mutex_lock(&self->lock) != 0) {
        return;
    }

    CronJob* jobs      = self->jobs;
    int      count     = self->job_count;
    int      cap       = self->job_capacity;
    self->jobs         = NULL;
    self->job_count    = 0;
    self->job_capacity = 0;
    self->addCron      = NULL;
    self->removeCron   = NULL;
    self->start        = NULL;
    self->stop         = NULL;
    pthread_mutex_unlock(&self->lock);

    if (jobs) {
        const size_t max_by_size_t = SIZE_MAX / sizeof(CronJob);
        if (count > 0 && cap > 0 && count <= cap && (size_t)count <= max_by_size_t) {
            cron_secure_zero(jobs, sizeof(CronJob) * (size_t)count);
        }
        free(jobs);
    }

    (void)pthread_mutex_destroy(&self->lock);
}

static const Class _cronSchedulerClass = {
    .name     = "CronScheduler",
    .size     = sizeof(CronSchedulerImpl),
    .finalize = CronScheduler_finalize
};

CronScheduler* new_CronScheduler(void) {
    CronSchedulerImpl* impl = (CronSchedulerImpl*)calloc(1, sizeof(CronSchedulerImpl));
    if (!impl) {
        return NULL;
    }

    CronScheduler* self = &impl->pub;
    impl->join_state    = CRON_JOIN_NONE;

    if (pthread_mutex_init(&self->lock, NULL) != 0) {
        free(impl);
        return NULL;
    }

    Object_Init((Object*)self, &_cronSchedulerClass);

    CronJob* jobs = (CronJob*)calloc(CRON_INITIAL_CAP, sizeof(CronJob));
    if (!jobs) {
        RELEASE((Object*)self);
        return NULL;
    }

    self->jobs         = jobs;
    self->job_capacity = CRON_INITIAL_CAP;
    self->job_count    = 0;
    self->running      = false;

    self->addCron    = CronScheduler_addCron;
    self->removeCron = CronScheduler_removeCron;
    self->start      = CronScheduler_start;
    self->stop       = CronScheduler_stop;

    return self;
}
