/**
 * @file arc_cron_v21_verify.c
 * @brief CronScheduler V2.1 실측 검증 V3
 *
 * 빌드 (libcore 루트, examples/에 두면 make가 자동 빌드):
 *   make clean examples DEBUG=1 USE_ASAN=1 && ./examples/arc_cron_v21_verify; echo "exit=$?"
 *   장시간 시험:  ./examples/arc_cron_v21_verify --soak 600
 *   자체 시간 제한: alarm()으로 기본 180초(soak는 +N초) 초과 시 SIGALRM 종료 → 교착 검출
 *
 * 종료 코드:
 *   0 = 전부 PASS
 *   1 = FAIL 존재 (시험 실패)
 *   2 = FAIL 없음, KNOWN(알려진 본체 결함/미결정 계약) 존재 → SOURCE LOCK 불가, 메인테이너 결정 필요
 *
 * [시험 코드 원칙]
 *   - 콜백 기록은 Phase마다 별도의 static 컨텍스트(ud)로 분리 → 늦은 콜백이 다음 시험에 섞이지 않고,
 *     컨텍스트를 해제하지 않으므로 시험 코드 쪽 UAF도 없음.
 *   - drain = 관측 기반 안정화 확인(확정적 종료 동기화 아님): entered == exited 이고 일정 시간 변화가 없을 때까지 대기.
 *     단, "스레드는 생성됐지만 콜백에 아직 진입하지 않은" 상태는 공개 API로 관측할 수 없음
 *     (본체에 in-flight 카운터/대기 API가 없음 — 감사 소견 CRON-F3).
 *   - 타이밍 수치는 "발화 결정 시각"이 아니라 "콜백 스레드 진입 시각" 기준.
 *   - Phase 5(달력 매칭)는 본체의 static 함수(parse_cron_expr, cron_matches)를 직접 시험하기 위해
 *     소스를 포함하고 new_CronScheduler 심볼만 이름을 바꿈 (라이브러리 심볼과 충돌 없음).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include "libcore.h"
#include "cron_scheduler.h"

/* Phase 5 전용: 본체 static 함수 접근 */
#define new_CronScheduler cronverify_internal_new_CronScheduler
#include "../src/cron_scheduler.c"
#undef new_CronScheduler

static int g_pass = 0, g_fail = 0, g_known = 0;

#define EXPECT(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else      { g_fail++; printf("  [FAIL] %s\n", msg); } \
} while (0)

#define KNOWN(cond_ok, msg) do { \
    if (cond_ok) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else         { g_known++; printf("  [KNOWN] %s\n", msg); } \
} while (0)

/* ---------- 공통 유틸 ---------- */
static void sleep_ms(long ms) {                      /* TEST-6: usleep 대신 nanosleep (EINTR 재시도) */
    struct timespec req = { ms / 1000, (ms % 1000) * 1000000L }, rem;
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) req = rem;
}

static void wait_seconds_boundary(void) {           /* 다음 초 경계 + 50ms 까지 대기 */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    sleep_ms((1000000000L - ts.tv_nsec) / 1000000L + 50);
}

static void noop_cb(void* ud) { (void)ud; }

/* Phase별 콜백 기록 컨텍스트 (CRON-TEST-1, 2) */
#define MAX_FIRES 256
typedef struct {
    pthread_mutex_t lock;
    struct timespec fires[MAX_FIRES];
    int             nfire;       /* lock 보호 */
    atomic_int      entered;
    atomic_int      exited;
    atomic_int      active;
    atomic_int      max_active;
    long            hold_ms;     /* 콜백 내부 대기 시간 */
} FireCtx;

static bool ctx_init(FireCtx* x, long hold_ms) {
    memset(x, 0, sizeof(*x));
    atomic_init(&x->entered, 0);
    atomic_init(&x->exited, 0);
    atomic_init(&x->active, 0);
    atomic_init(&x->max_active, 0);
    x->hold_ms = hold_ms;
    if (pthread_mutex_init(&x->lock, NULL) != 0) {
        printf("  [FATAL] FireCtx mutex 초기화 실패 → 시험 중단\n");
        exit(EXIT_FAILURE);              /* fail-fast: 초기화 안 된 mutex로 진행 금지 */
    }
    return true;
}

static void record_cb(void* ud) {
    FireCtx* x = (FireCtx*)ud;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    atomic_fetch_add(&x->entered, 1);
    int a = atomic_fetch_add(&x->active, 1) + 1;
    int m = atomic_load(&x->max_active);
    while (a > m && !atomic_compare_exchange_weak(&x->max_active, &m, a)) {}

    pthread_mutex_lock(&x->lock);
    if (x->nfire < MAX_FIRES) x->fires[x->nfire] = ts;
    x->nfire++;
    pthread_mutex_unlock(&x->lock);

    if (x->hold_ms > 0) sleep_ms(x->hold_ms);
    atomic_fetch_sub(&x->active, 1);
    atomic_fetch_add(&x->exited, 1);
}

/* entered == exited 상태가 quiet_ms 동안 유지되면 true, timeout_ms 초과 시 false */
static bool drain(FireCtx* x, long quiet_ms, long timeout_ms) {
    long waited = 0, quiet = 0;
    int last = -1;
    while (waited < timeout_ms) {
        int e = atomic_load(&x->entered), d = atomic_load(&x->exited);
        if (e == d && e == last) { quiet += 50; if (quiet >= quiet_ms) return true; }
        else quiet = 0;
        last = (e == d) ? e : -1;
        sleep_ms(50); waited += 50;
    }
    return false;
}

/* ---------- Phase 1: 표현식 파서 (고유 이름 사용 — CRON-TEST-4) ---------- */
static void phase1_parser(void) {
    printf("\n>>> [Phase 1] 표현식 파서 (addCron 반환값)\n");
    CronScheduler* c = new_CronScheduler();
    EXPECT(c != NULL, "new_CronScheduler != NULL");
    if (!c) return;

    const char* ok[] = {
        "* * * * * *", "*/10 * * * * *", "0 0 12 * * 1-5", "0,30 * * * * *",
        "0 0 0 1-31/2 * *", "\t0\n0 0 * * *\r\n", "59 59 23 31 12 6",
        "0-59/59 * * * * *", "0 0 0 * * 0", "1,2,3 4-5 6 7 8 0-6/3"
    };
    const char* bad[] = {
        "* * * * *", "* * * * * * *", "60 * * * * *", "-1 * * * * *",
        "*/0 * * * * *", "1,,2 * * * * *", ",1 * * * * *", "1, * * * * *",
        "5-2 * * * * *", "5/2 * * * * *", "/5 * * * * *", "a * * * * *",
        "1-2-3 * * * * *", "* * * 0 * *", "* * * * 13 *", "* * * * * 7",
        "99999999999 * * * * *", "", "   ", "* * * * 0 *", "* * 24 * * *",
        "*/-1 * * * * *", "1/ * * * * *", "+1 * * * * *", "1.5 * * * * *"
    };
    const size_t n_ok = sizeof(ok) / sizeof(ok[0]);
    char msg[160], name[32];

    for (size_t i = 0; i < n_ok; i++) {
        snprintf(name, sizeof(name), "parser_ok_%zu", i);
        snprintf(msg, sizeof(msg), "허용: \"%s\"", ok[i]);
        for (char* p = msg; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = '_';
        EXPECT(c->addCron(c, name, ok[i], noop_cb, NULL), msg);
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(name, sizeof(name), "parser_bad_%zu", i);
        snprintf(msg, sizeof(msg), "거부: \"%s\"", bad[i]);
        EXPECT(!c->addCron(c, name, bad[i], noop_cb, NULL), msg);
    }
    EXPECT(!c->addCron(c, NULL, "* * * * * *", noop_cb, NULL), "거부: name=NULL");
    EXPECT(!c->addCron(c, "nul_expr", NULL, noop_cb, NULL), "거부: expr=NULL");
    EXPECT(!c->addCron(c, "nul_cb", "* * * * * *", NULL, NULL), "거부: cb=NULL");
    EXPECT(c->job_count == (int)n_ok, "거부된 항목은 job_count에 추가되지 않음");

    int grown = 0;
    for (int i = 0; i < 100; i++) {
        snprintf(name, sizeof(name), "grow_%d", i);
        if (c->addCron(c, name, "* * * * * *", noop_cb, NULL)) grown++;
    }
    EXPECT(grown == 100, "고유 이름 100개 addCron 전부 성공");                     /* TEST-10 */
    EXPECT(c->job_count == (int)n_ok + 100 && c->job_capacity >= c->job_count, "용량 확장 후 job_count/capacity 정합");

    int removed = 0;
    for (int i = 0; i < 100; i++) {
        snprintf(name, sizeof(name), "grow_%d", i);
        if (c->removeCron(c, name)) removed++;
    }
    EXPECT(removed == 100 && c->job_count == (int)n_ok, "고유 이름 100개 removeCron 전부 성공");
    RELEASE_NULL(c);
}

/* ---------- Phase 2: 이름 계약 (정책 중립 — TEST-8) ---------- */
static void phase2_names(void) {
    printf("\n>>> [Phase 2] 이름 계약 (removeCron)\n");
    CronScheduler* c = new_CronScheduler();
    if (!c) { g_fail++; return; }

    EXPECT(c->addCron(c, "dup", "* * * * * *", noop_cb, NULL), "dup 1차 추가");
    bool dup2 = c->addCron(c, "dup", "* * * * * *", noop_cb, NULL);
    if (dup2) {
        bool r1 = c->removeCron(c, "dup");
        int after1 = c->job_count;
        bool r2 = c->removeCron(c, "dup");
        printf("  [INFO] 같은 이름 중복 추가: 허용 / remove 1회 후 job_count=%d\n", after1);
        EXPECT(r1 && r2 && c->job_count == 0, "중복 허용 시 remove 2회로 모두 제거");
        KNOWN(false, "중복 이름 정책 미규정 (허용 중) — 계약 명시 필요 [CRON-F2]");
    } else {
        EXPECT(c->removeCron(c, "dup") && c->job_count == 0, "중복 거부 정책: remove 1회로 제거");
    }
    EXPECT(!c->removeCron(c, "nope"), "없는 이름 removeCron → false");

    char longname[80];
    memset(longname, 'L', 70); longname[70] = '\0';
    bool added = c->addCron(c, longname, "* * * * * *", noop_cb, NULL);
    if (!added) {
        EXPECT(c->job_count == 0, "길이 초과 이름 거부 정책: job 미추가");
    } else {
        bool by_orig = c->removeCron(c, longname);
        KNOWN(by_orig, "70자 이름이 허용됐다면 원래 이름으로 remove 가능해야 함 [CRON-F1]");
        if (!by_orig) {
            char cut[64]; memcpy(cut, longname, 63); cut[63] = '\0';
            bool by_cut = c->removeCron(c, cut);
            printf("  [INFO] 63자로 잘린 이름으로 removeCron: %s\n", by_cut ? "가능" : "불가");
        }
    }
    RELEASE_NULL(c);
}

/* ---------- Phase 3: 발화 타이밍 (Phase별 컨텍스트 분리 — CRON-TEST-1, 2) ---------- */
static FireCtx g_ctx_every, g_ctx_even;

static void sort_fires(struct timespec* f, int n) {
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++)
        if (f[j].tv_sec < f[i].tv_sec || (f[j].tv_sec == f[i].tv_sec && f[j].tv_nsec < f[i].tv_nsec)) {
            struct timespec t = f[i]; f[i] = f[j]; f[j] = t;
        }
}

static void phase3_timing(void) {
    printf("\n>>> [Phase 3] 발화 타이밍 (콜백 진입 시각 기준)\n");
    CronScheduler* c = new_CronScheduler();
    if (!c) { g_fail++; return; }
    char msg[160];

    ctx_init(&g_ctx_every, 0);
    EXPECT(c->addCron(c, "every", "* * * * * *", record_cb, &g_ctx_every), "매초 job 등록");
    wait_seconds_boundary();
    c->start(c);
    sleep_ms(6000);
    c->stop(c);
    EXPECT(drain(&g_ctx_every, 1500, 5000), "매초 job: stop 후 관측 기반 안정화 (entered==exited, 1.5s 무변화)");

    pthread_mutex_lock(&g_ctx_every.lock);
    int n = g_ctx_every.nfire < MAX_FIRES ? g_ctx_every.nfire : MAX_FIRES;
    sort_fires(g_ctx_every.fires, n);
    int dup = 0, gap = 0; long max_late = 0;
    for (int i = 0; i < n; i++) {
        long late = g_ctx_every.fires[i].tv_nsec / 1000000L;
        if (late > max_late) max_late = late;
        if (i > 0) {
            time_t d = g_ctx_every.fires[i].tv_sec - g_ctx_every.fires[i - 1].tv_sec;
            if (d == 0) dup++;
            if (d > 1) gap++;
        }
    }
    pthread_mutex_unlock(&g_ctx_every.lock);

    printf("  [INFO] 6초 동안 발화 %d회, 초 경계 대비 콜백 진입 지연 최대 %ld ms\n", n, max_late);
    EXPECT(n >= 5 && n <= 7, "매초 job: 6초에 5~7회 발화");
    EXPECT(dup == 0, "같은 초 중복 발화 없음");
    EXPECT(gap == 0, "초 건너뛰기 없음 (정상 부하, 시계 변경 없음 가정 — TEST-7)");
    snprintf(msg, sizeof(msg), "콜백 진입 지연 < 500ms (폴링 200ms + 스레드 생성, 실측 %ld ms)", max_late);
    EXPECT(max_late < 500, msg);

    EXPECT(c->removeCron(c, "every"), "매초 job 제거");
    const int every_snapshot = atomic_load(&g_ctx_every.entered);   /* V2-3: 이후 시험 동안 변화 여부 비교 */
    ctx_init(&g_ctx_even, 0);
    EXPECT(c->addCron(c, "even", "*/2 * * * * *", record_cb, &g_ctx_even), "*/2 job 등록");
    wait_seconds_boundary();
    c->start(c);
    sleep_ms(6000);
    c->stop(c);
    EXPECT(drain(&g_ctx_even, 1500, 5000), "*/2 job: stop 후 관측 기반 안정화");

    pthread_mutex_lock(&g_ctx_even.lock);
    n = g_ctx_even.nfire < MAX_FIRES ? g_ctx_even.nfire : MAX_FIRES;
    int odd = 0;
    for (int i = 0; i < n; i++) {
        struct tm t;
        localtime_r(&g_ctx_even.fires[i].tv_sec, &t);
        if (t.tm_sec % 2) odd++;
    }
    pthread_mutex_unlock(&g_ctx_even.lock);
    printf("  [INFO] */2 job: 6초 동안 발화 %d회\n", n);
    EXPECT(n >= 2 && n <= 4, "*/2 job: 6초에 2~4회 발화");
    EXPECT(odd == 0, "*/2 job: 짝수 초에만 진입");
    EXPECT(c->removeCron(c, "even"), "*/2 job 제거");

    /* 3-3. 다중 job ud 분리 발화 주기가 다른 3개 job을 동시에 돌려 횟수로 오배달 검출 */
    static FireCtx ua, ub, uc;
    ctx_init(&ua, 0); ctx_init(&ub, 0); ctx_init(&uc, 0);
    EXPECT(c->addCron(c, "ud_a", "* * * * * *",   record_cb, &ua) &&
           c->addCron(c, "ud_b", "*/2 * * * * *", record_cb, &ub) &&
           c->addCron(c, "ud_c", "0 0 0 1 1 *",   record_cb, &uc), "ud 분리 시험 job 3개 등록");
    wait_seconds_boundary();
    c->start(c);
    sleep_ms(4000);
    c->stop(c);
    EXPECT(drain(&ua, 1500, 5000) && drain(&ub, 1500, 5000) && drain(&uc, 1500, 5000), "ud 분리 시험 관측 기반 안정화");
    int na = atomic_load(&ua.entered), nb = atomic_load(&ub.entered), nc = atomic_load(&uc.entered);
    snprintf(msg, sizeof(msg), "ud 분리: 매초 %d회 / */2 %d회 / 1월1일 %d회 (기대 3~5 / 1~3 / 0)", na, nb, nc);
    EXPECT(na >= 3 && na <= 5 && nb >= 1 && nb <= 3 && nc == 0, msg);
    snprintf(msg, sizeof(msg), "매초 job 제거 후 약 13초 관측 동안 해당 컨텍스트 발화 변화 없음 (%d → %d)",
             every_snapshot, atomic_load(&g_ctx_every.entered));
    EXPECT(atomic_load(&g_ctx_every.entered) == every_snapshot, msg);
    RELEASE_NULL(c);
}

/* ---------- Phase 4: 수명주기 / 동시성 ---------- */
typedef struct { CronScheduler* c; int id; int add_ok; int rm_ok; } Churn;

static void* churn_thread(void* arg) {
    Churn* ch = (Churn*)arg;
    char name[32];
    snprintf(name, sizeof(name), "churn_%d", ch->id);          /* 스레드별 고유 이름 */
    for (int i = 0; i < 2000; i++) {
        if (ch->c->addCron(ch->c, name, "* * * * * *", noop_cb, NULL)) ch->add_ok++;
        if (ch->c->removeCron(ch->c, name)) ch->rm_ok++;
    }
    return NULL;
}

/* 계약 2 시험용: 콜백을 조건변수로 붙잡아 둔다 (CRON-TEST-3) */
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t  cv;
    bool            entered;
    bool            release;
    atomic_int      done;
    atomic_int      held_done;   /* 붙잡힌 첫 콜백 전용 완료 플래그 (V2-2) */
} Gate;
static Gate g_gate;

static void gate_cb(void* ud) {
    Gate* g = (Gate*)ud;
    bool held = false;
    pthread_mutex_lock(&g->m);
    if (!g->entered) {                       /* 첫 콜백만 붙잡음, 나머지는 즉시 통과 */
        g->entered = true;
        held = true;
        pthread_cond_broadcast(&g->cv);
        while (!g->release) pthread_cond_wait(&g->cv, &g->m);
    }
    pthread_mutex_unlock(&g->m);
    if (held) atomic_store(&g->held_done, 1);
    atomic_fetch_add(&g->done, 1);
}

typedef struct { CronScheduler* c; atomic_int returned; } StopArg;
static void* stop_thread(void* arg) {
    StopArg* s = (StopArg*)arg;
    s->c->stop(s->c);
    atomic_store(&s->returned, 1);
    return NULL;
}

static FireCtx g_ctx_slow, g_ctx_auto;

static void phase4_lifecycle(void) {
    printf("\n>>> [Phase 4] 수명주기 / 동시성\n");
    CronScheduler* c = new_CronScheduler();
    if (!c) { g_fail++; return; }

    for (int i = 0; i < 20; i++) { c->start(c); c->start(c); c->stop(c); c->stop(c); }
    EXPECT(!c->running, "start/stop 20회 반복(중복 호출 포함) 후 running=false");

    /* 4-1. 실행 중 동시 add/remove (CRON-TEST-5) */
    EXPECT(c->addCron(c, "hb", "* * * * * *", noop_cb, NULL), "hb job 등록");
    c->start(c);
    Churn ch1 = { c, 1, 0, 0 }, ch2 = { c, 2, 0, 0 };
    pthread_t t1, t2;
    int rc1 = pthread_create(&t1, NULL, churn_thread, &ch1);
    int rc2 = pthread_create(&t2, NULL, churn_thread, &ch2);
    EXPECT(rc1 == 0 && rc2 == 0, "churn 스레드 2개 생성");
    int j1 = (rc1 == 0) ? pthread_join(t1, NULL) : -1;
    int j2 = (rc2 == 0) ? pthread_join(t2, NULL) : -1;
    EXPECT(j1 == 0 && j2 == 0, "churn 스레드 2개 join");
    if (rc1 != 0 || rc2 != 0 || j1 != 0 || j2 != 0) {
        printf("  [FATAL] churn 스레드 생성/join 실패 → 시험 중단\n");
        exit(EXIT_FAILURE);
    }
    c->stop(c);
    char msg[160];
    snprintf(msg, sizeof(msg), "동시 add/remove 성공 횟수 (add %d+%d, remove %d+%d / 각 2000)",
             ch1.add_ok, ch2.add_ok, ch1.rm_ok, ch2.rm_ok);
    EXPECT(ch1.add_ok == 2000 && ch2.add_ok == 2000 && ch1.rm_ok == 2000 && ch2.rm_ok == 2000, msg);
    EXPECT(c->job_count == 1, "동시 반복 후 job_count=1 (hb만 남음)");
    EXPECT(c->removeCron(c, "hb"), "hb job 제거");

    /* 4-2. 계약 2: stop()은 실행 중 detached 콜백을 기다리지 않는다 */
    memset(&g_gate, 0, sizeof(g_gate));
    atomic_init(&g_gate.done, 0);
    atomic_init(&g_gate.held_done, 0);
    if (pthread_mutex_init(&g_gate.m, NULL) != 0 || pthread_cond_init(&g_gate.cv, NULL) != 0) {
        printf("  [FATAL] gate mutex/cond 초기화 실패 → 시험 중단\n");
        exit(EXIT_FAILURE);
    }
    EXPECT(c->addCron(c, "gate", "* * * * * *", gate_cb, &g_gate), "gate job 등록");
    c->start(c);

    pthread_mutex_lock(&g_gate.m);
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_sec += 3;
    int wrc = 0;
    while (!g_gate.entered && wrc == 0) wrc = pthread_cond_timedwait(&g_gate.cv, &g_gate.m, &dl);
    bool entered = g_gate.entered;
    pthread_mutex_unlock(&g_gate.m);
    EXPECT(entered, "gate 콜백 진입 확인 (3초 이내)");

    StopArg sa = { c, 0 };
    pthread_t ts;
    int src = pthread_create(&ts, NULL, stop_thread, &sa);
    EXPECT(src == 0, "stop 제어 스레드 생성");
    for (int i = 0; i < 40 && !atomic_load(&sa.returned); i++) sleep_ms(50);
    const bool returned_while_held = (atomic_load(&sa.returned) == 1);
    EXPECT(returned_while_held, "콜백이 붙잡혀 있는 동안 stop() 반환 (계약 2: 콜백 대기 안 함)");

    /* V2-1: 판정 결과와 무관하게 콜백을 먼저 해제한 뒤 join → 계약 위반 구현에서도 순환 교착 없음 */
    pthread_mutex_lock(&g_gate.m);
    g_gate.release = true;
    pthread_cond_broadcast(&g_gate.cv);
    pthread_mutex_unlock(&g_gate.m);

    if (src == 0) {
        int jrc = pthread_join(ts, NULL);
        EXPECT(jrc == 0, "stop 제어 스레드 join (콜백 해제 후)");
        if (jrc != 0) { printf("  [FATAL] stop 제어 스레드 join 실패 → 시험 중단\n"); exit(EXIT_FAILURE); }
    } else {
        c->stop(c);
    }

    for (int i = 0; i < 40 && atomic_load(&g_gate.held_done) == 0; i++) sleep_ms(50);
    EXPECT(atomic_load(&g_gate.held_done) == 1, "붙잡았던 첫 콜백 자체의 완료 확인 (held_done)");
    sleep_ms(1500);  /* stop 이전에 생성됐을 수 있는 gate 콜백(즉시 통과형) 여유 — g_gate는 static이라 UAF 없음 */
    EXPECT(c->removeCron(c, "gate"), "gate job 제거");

    /* 4-3. 느린 콜백 누적 관찰 (상한 없음 — 설계 특성) */
    ctx_init(&g_ctx_slow, 3000);
    EXPECT(c->addCron(c, "slow", "* * * * * *", record_cb, &g_ctx_slow), "slow job 등록");
    wait_seconds_boundary();
    c->start(c);
    sleep_ms(4000);
    c->stop(c);
    int left = atomic_load(&g_ctx_slow.active);
    EXPECT(drain(&g_ctx_slow, 1500, 8000), "slow job: stop 후 관측 기반 안정화");
    printf("  [INFO] 3초 콜백 매초 발화 → 동시 실행 최대 %d개, stop 직후 진행 중 %d개 [CRON-F3]\n",
           atomic_load(&g_ctx_slow.max_active), left);
    EXPECT(atomic_load(&g_ctx_slow.max_active) >= 2, "detached 콜백은 서로를 기다리지 않음");
    RELEASE_NULL(c);
    EXPECT(c == NULL, "RELEASE_NULL 후 포인터 NULL (누수 판정은 ASan/Valgrind/leaks — TEST-11)");

    /* 4-4. stop() 없이 RELEASE → finalize가 워커를 종료시키는지 */
    CronScheduler* a = new_CronScheduler();
    if (!a) { g_fail++; return; }
    ctx_init(&g_ctx_auto, 0);
    EXPECT(a->addCron(a, "auto", "* * * * * *", record_cb, &g_ctx_auto), "auto job 등록");
    a->start(a);
    sleep_ms(2200);
    RELEASE_NULL(a);                          /* stop() 생략: finalize → stop → join 경로 */
    EXPECT(drain(&g_ctx_auto, 1500, 5000), "stop 없이 RELEASE 후 관측 기반 안정화");
    int before = atomic_load(&g_ctx_auto.entered);
    sleep_ms(2200);
    EXPECT(atomic_load(&g_ctx_auto.entered) == before && before >= 1,
           "finalize 자동 종료: RELEASE 후 추가 발화 없음");
}

/* ---------- Phase 5: 달력 매칭 (본체 static 함수 직접 시험) ---------- */
/* 반환: 1 = 매칭, 0 = 불일치, -1 = 파싱/시각 변환 실패 (V2-8) */
static int match_at(const char* expr, int y, int mo, int d, int h, int mi, int s) {
    CronJob job;
    memset(&job, 0, sizeof(job));
    if (!parse_cron_expr(expr, &job)) return -1;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d;
    t.tm_hour = h; t.tm_min = mi; t.tm_sec = s; t.tm_isdst = -1;
    time_t tt = mktime(&t);                   /* tm_wday 계산 */
    if (tt == (time_t)-1) return -1;
    struct tm n;
    if (!localtime_r(&tt, &n)) return -1;
    return cron_matches(&job, &n) ? 1 : 0;
}

static void phase5_calendar(void) {
    printf("\n>>> [Phase 5] 달력 매칭 (parse_cron_expr + cron_matches)\n");
    EXPECT(match_at("0 0 0 29 2 *", 2028, 2, 29, 0, 0, 0) == 1, "윤년 2028-02-29 매칭");
    EXPECT(match_at("0 0 0 29 2 *", 2027, 3, 1, 0, 0, 0) == 0, "평년 2027-03-01에 '2월 29일' job 불일치");
    EXPECT(match_at("0 0 0 28 2 *", 2027, 2, 28, 0, 0, 0) == 1, "평년 2027-02-28 매칭");
    EXPECT(match_at("0 0 0 31 12 *", 2026, 12, 31, 0, 0, 0) == 1, "12-31 매칭");
    EXPECT(match_at("0 0 0 1 1 *", 2027, 1, 1, 0, 0, 0) == 1, "연도 경계 2027-01-01 매칭");
    EXPECT(match_at("0 0 0 13 * 5", 2026, 11, 13, 0, 0, 0) == 1, "13일의 금요일 2026-11-13 매칭 (day AND weekday)");
    EXPECT(match_at("0 0 0 13 * 5", 2026, 12, 13, 0, 0, 0) == 0, "2026-12-13(일) 불일치 — AND 결합");
    EXPECT(match_at("0 0 0 * * 5", 2026, 12, 13, 0, 0, 0) == 0, "일요일에 weekday=5 불일치");
    EXPECT(match_at("0 0 0 * * 0", 2026, 12, 13, 0, 0, 0) == 1, "weekday=0 → 일요일 매칭");
    EXPECT(match_at("0 0 0 * * 6", 2026, 12, 12, 0, 0, 0) == 1, "weekday=6 → 토요일(2026-12-12) 매칭");
    EXPECT(match_at("59 59 23 * * *", 2026, 12, 12, 23, 59, 59) == 1, "23:59:59 매칭");
    EXPECT(match_at("0 0 0 31 * *", 2026, 4, 30, 0, 0, 0) == 0, "4월 30일에 day=31 불일치");
    EXPECT(match_at("0 */15 9-17 * * 1-5", 2026, 12, 14, 9, 45, 0) == 1, "평일 근무시간 15분 간격 (월 09:45)");
    EXPECT(match_at("0 */15 9-17 * * 1-5", 2026, 12, 14, 18, 0, 0) == 0, "근무시간 외 18:00 불일치");

    CronJob job; memset(&job, 0, sizeof(job));
    EXPECT(parse_cron_expr("* * * * * *", &job), "윤초 시험용 표현식 파싱");
    struct tm leap; memset(&leap, 0, sizeof(leap));
    leap.tm_sec = 60; leap.tm_mday = 31; leap.tm_mon = 11; leap.tm_wday = 4;
    bool m60 = cron_matches(&job, &leap);
    printf("  [INFO] tm_sec=60(윤초) 매칭: %s (cron_matches L212 범위 검사로 제외)\n", m60 ? "예" : "아니오");
    EXPECT(!m60, "윤초 60초는 매칭에서 제외 (범위 밖 입력 거부)");
}

/* ---------- Soak: 장시간 실행 (--soak N초) ---------- */
static FireCtx g_soak[8];
static void soak(int seconds) {
    printf("\n>>> [Soak] %d초 장시간 실행 (job 8개: 매초 4개, */5 2개, */10 2개)\n", seconds);
    CronScheduler* c = new_CronScheduler();
    if (!c) { g_fail++; return; }
    const char* ex[8] = { "* * * * * *", "* * * * * *", "* * * * * *", "* * * * * *",
                          "*/5 * * * * *", "*/5 * * * * *", "*/10 * * * * *", "*/10 * * * * *" };
    char name[16];
    for (int i = 0; i < 8; i++) {
        ctx_init(&g_soak[i], 0);
        snprintf(name, sizeof(name), "soak_%d", i);
        if (!c->addCron(c, name, ex[i], record_cb, &g_soak[i])) g_fail++;
    }
    wait_seconds_boundary();
    c->start(c);
    for (int s = 0; s < seconds; ) {
        int step = (seconds - s < 10) ? (seconds - s) : 10;   /* V2-6: 마지막 구간 절상 방지 */
        sleep_ms((long)step * 1000L);
        s += step;
        if (s % 60 == 0) printf("  [INFO] %d초 경과, 매초 job 누적 %d회\n", s, atomic_load(&g_soak[0].entered));
    }
    c->stop(c);
    bool all = true;
    for (int i = 0; i < 8; i++) all = all && drain(&g_soak[i], 1500, 5000);
    EXPECT(all, "soak: 모든 job 관측 기반 안정화");
    /* V2-7: job 8개 전부 개별 검증 (기대 = seconds / 주기, 허용 ±2) */
    const int period[8] = { 1, 1, 1, 1, 5, 5, 10, 10 };
    char msg[160];
    int total = 0, expect_total = 0;
    for (int i = 0; i < 8; i++) {
        int e = atomic_load(&g_soak[i].entered), want = seconds / period[i];
        total += e; expect_total += want;
        snprintf(msg, sizeof(msg), "soak job %d (주기 %ds): 발화 %d회 / 기대 %d±2", i, period[i], e, want);
        EXPECT(e >= want - 2 && e <= want + 2, msg);
    }
    printf("  [INFO] soak 전체 발화 %d회 / 명목 기대 %d회\n", total, expect_total);
    RELEASE_NULL(c);
}

int main(int argc, char** argv) {
    int soak_sec = 0;
    if (argc == 3 && strcmp(argv[1], "--soak") == 0) soak_sec = atoi(argv[2]);
    if (soak_sec < 0) soak_sec = 0;
    alarm((unsigned)(180 + soak_sec));   /* 교착 시 SIGALRM으로 강제 종료 (exit 142 / 시그널 종료) */

    printf("==================================================\n");
    printf(" CronScheduler V2.1 실측 검증 V3 (libcore public)\n");
    printf("==================================================\n");
    phase1_parser();
    phase2_names();
    phase3_timing();
    phase4_lifecycle();
    phase5_calendar();
    if (soak_sec > 0) soak(soak_sec);

    printf("\n==================================================\n");
    printf(" 결과: PASS %d / FAIL %d / KNOWN %d\n", g_pass, g_fail, g_known);
    if (g_fail == 0 && g_known > 0)
        printf(" 판정: 시험 PASS, KNOWN %d건 → SOURCE LOCK 불가 (메인테이너 결정 필요)\n", g_known);
    printf("==================================================\n");
    if (g_fail > 0) return 1;
    return g_known > 0 ? 2 : 0;
}
