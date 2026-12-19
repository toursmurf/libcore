/**
 * @file arc_cron_f2_race.c
 * @brief CRON-F2 동시성 회귀: N개 스레드가 같은 이름을 동시에 addCron → 정확히 1개만 성공해야 함
 * 빌드: examples/에 두면 make가 자동 빌드. 종료 코드 0 = PASS, 1 = FAIL
 * 출발 게이트: macOS에 pthread_barrier_t가 없으므로 mutex + cond로 구현
 */
#include <stdio.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <pthread.h>
#include "libcore.h"
#include "cron_scheduler.h"

#define THREADS 8
#define ROUNDS  500

static void noop_cb(void* ud) { (void)ud; }

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t  cv;
    int             ready;
    bool            go;
} Gate;

typedef struct {
    CronScheduler* c;
    Gate*          gate;
    atomic_int*    ok;
} Arg;

static void* racer(void* p) {
    Arg* a = (Arg*)p;
    pthread_mutex_lock(&a->gate->m);                   /* 전원 대기 후 동시에 출발 */
    a->gate->ready++;
    pthread_cond_broadcast(&a->gate->cv);
    while (!a->gate->go) pthread_cond_wait(&a->gate->cv, &a->gate->m);
    pthread_mutex_unlock(&a->gate->m);
    if (a->c->addCron(a->c, "same", "* * * * * *", noop_cb, NULL)) atomic_fetch_add(a->ok, 1);
    return NULL;
}

int main(void) {
    int bad_rounds = 0, bad_count = 0;
    CronScheduler* c = new_CronScheduler();
    if (!c) return 1;

    for (int r = 0; r < ROUNDS; r++) {
        Gate gate;
        gate.ready = 0;
        gate.go = false;
        if (pthread_mutex_init(&gate.m, NULL) != 0 || pthread_cond_init(&gate.cv, NULL) != 0) {
            printf("[FATAL] 출발 게이트 초기화 실패\n");
            return 1;
        }
        atomic_int ok;
        atomic_init(&ok, 0);
        pthread_t t[THREADS];
        Arg a = { c, &gate, &ok };
        for (int i = 0; i < THREADS; i++) {
            if (pthread_create(&t[i], NULL, racer, &a) != 0) { printf("[FATAL] 스레드 생성 실패\n"); return 1; }
        }
        pthread_mutex_lock(&gate.m);
        while (gate.ready < THREADS) pthread_cond_wait(&gate.cv, &gate.m);
        gate.go = true;                                /* 8개 전원 대기 확인 후 출발 신호 */
        pthread_cond_broadcast(&gate.cv);
        pthread_mutex_unlock(&gate.m);
        for (int i = 0; i < THREADS; i++) {
            if (pthread_join(t[i], NULL) != 0) { printf("[FATAL] join 실패\n"); return 1; }
        }
        pthread_cond_destroy(&gate.cv);
        pthread_mutex_destroy(&gate.m);

        if (atomic_load(&ok) != 1) bad_rounds++;
        if (c->job_count != 1) bad_count++;
        if (!c->removeCron(c, "same")) bad_count++;    /* 다음 라운드를 위해 제거 */
    }

    printf("[%s] %d라운드 × %d스레드 동시 addCron(\"same\"): 성공 1개가 아닌 라운드 %d\n",
           bad_rounds == 0 ? "PASS" : "FAIL", ROUNDS, THREADS, bad_rounds);
    printf("[%s] 라운드마다 job_count==1 및 remove 성공: 불일치 %d\n",
           bad_count == 0 ? "PASS" : "FAIL", bad_count);

    /* 앞 63바이트가 같은 70바이트 긴 이름 → 둘 다 거부 (F1: 64바이트 이상 이름 거부) */
    char n1[80], n2[80];
    for (int i = 0; i < 70; i++) { n1[i] = 'X'; n2[i] = 'X'; }
    n1[70] = '\0'; n2[69] = 'Y'; n2[70] = '\0';
    bool a1 = c->addCron(c, n1, "* * * * * *", noop_cb, NULL);
    bool a2 = c->addCron(c, n2, "* * * * * *", noop_cb, NULL);
    int long_ok = (!a1 && !a2 && c->job_count == 0);
    printf("[%s] 앞 63바이트 동일 긴 이름: 1차 %s / 2차 %s\n", long_ok ? "PASS" : "FAIL",
           a1 ? "등록" : "거부", a2 ? "등록" : "거부");

    /* 대소문자 구분, 삭제 후 재등록 */
    bool b1 = c->addCron(c, "HB", "* * * * * *", noop_cb, NULL);
    bool b2 = c->addCron(c, "hb", "* * * * * *", noop_cb, NULL);
    bool b3 = c->removeCron(c, "HB") && c->addCron(c, "HB", "* * * * * *", noop_cb, NULL);
    int misc_ok = b1 && b2 && b3;
    printf("[%s] \"HB\"/\"hb\" 별개 + 삭제 후 재등록 허용\n", misc_ok ? "PASS" : "FAIL");

    RELEASE_NULL(c);
    return (bad_rounds == 0 && bad_count == 0 && long_ok && misc_ok) ? 0 : 1;
}
