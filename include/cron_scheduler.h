#ifndef CRON_SCHEDULER_H
#define CRON_SCHEDULER_H

#include "scheduler.h"
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>

/*
 * [CronScheduler 표현식 및 수명주기 계약]
 * 1. 표현식 형식 (정확히 6개 필드) 및 작업 이름·입력 문자열 규칙:
 *    "<sec:0-59> <min:0-59> <hour:0-23> <day:1-31> <month:1-12> <weekday:0-6>"
 *    - 필드 구분 공백으로 스페이스(' '), 탭('\t'), 개행('\r', '\n')을 허용합니다.
 *      (줄 끝 LF/CRLF뿐만 아니라 문자열 중간의 개행도 필드 구분자로 처리됩니다.)
 *    - 각 필드는 쉼표(,)로 구분된 1개 이상의 비어 있지 않은 항목으로 구성됩니다.
 *    - 허용 문법: 전체(*), 전체 스텝(별표 뒤 /step), 단일(N), 범위(N-M), 범위 스텝(N-M/step)
 *      (step >= 1, min <= N <= M <= max, 순수 ASCII 숫자만 허용)
 *    - 음수, 범위 초과, step <= 0, 비숫자, 빈 토큰(1,,2), 6개 외 필드 수,
 *      빈 비트맵(0), 단일 값 스텝(N/step)은 모두 거부되며 addCron()은 false를 반환합니다.
 *    - 기존 계약 유지: day(일)와 weekday(요일)는 AND 조건으로 결합됩니다.
 *    - 작업 이름(name) 길이 및 중복 규칙:
 *      name은 NULL이 아닌 NUL 종료 문자열 기준 최대 63바이트(0~63바이트)만 허용합니다.
 *      64바이트 이상이거나 64바이트 내에 NUL 종료가 없는 이름은 잘라 저장하지 않고 거부하며
 *      addCron() 및 removeCron()은 false를 반환합니다.
 *      이미 등록된 작업과 동일한 이름의 중복 등록 역시 거부되며 addCron()은 false를 반환합니다.
 *    - 입력 문자열 수명 및 불변성 계약:
 *      호출자는 addCron() 및 removeCron()이 반환될 때까지 name과 expr의 유효한 메모리 수명을
 *      유지하고, 해당 문자열을 다른 스레드에서 동시에 변경하지 않아야 합니다.
 *
 * 2. 콜백 실행 및 수명 한계 계약 (1.8.x):
 *    - 매칭된 콜백(cb)은 발화 시마다 독립된 detached 스레드(PTHREAD_CREATE_DETACHED)에서
 *      비동기로 실행되며, 1.8.x에서는 실행 중인 콜백의 완료를 대기·조회하는 API를 제공하지 않습니다.
 *    - removeCron()은 이후 틱의 신규 발화만 중단하며, 이미 발화된 콜백의 종료를 대기하지 않습니다.
 *    - stop() 및 RELEASE()(finalize)는 내부 스케줄러 워커 스레드만 종료 대기(pthread_join)하며,
 *      이미 실행 중인 detached 콜백 스레드의 완료는 대기하지 않습니다.
 *    - 따라서 removeCron(), stop(), RELEASE()가 반환된 뒤에도 직전에 발화된 콜백 스레드가
 *      계속 실행 중일 수 있으므로, 호출자는 발화 가능한 모든 콜백이 완전히 종료될 때까지
 *      외부 동기화(참조 카운트, 뮤텍스/조건변수 등)를 통해 ud 및 콜백이 참조하는 모든 자원과
 *      콜백 코드 영역(동적 로드 모듈 등)의 수명을 직접 보장해야 합니다.
 *    - 특히 콜백이 ud 등을 통해 CronScheduler 인스턴스 자체를 참조하는 경우, 실행 중인 모든
 *      콜백이 종료되기 전에 해당 인스턴스를 RELEASE()하면 해제 후 접근(use-after-free)이 발생합니다.
 *      또한 3항의 직렬화 계약 위반 및 해제 후 접근을 방지하기 위해 콜백 내부에서 동일 인스턴스의
 *      start(), stop(), RELEASE()를 호출하지 마십시오.
 *    - 콜백은 스케줄러 내부 lock 밖에서 실행되므로 서로 다른 작업 간에는 물론, 단일 작업이라도
 *      실행 시간이 다음 매칭 시점(최소 1초)을 넘기면 동일 콜백이 중첩 실행될 수 있습니다.
 *      콜백 함수와 ud의 스레드 안전성 및 재진입 안전성은 호출자가 보장해야 합니다.
 *
 * 3. 인스턴스 수명주기 직렬화 계약 및 종료 예외 시 부분 격리 정책 (ABI 보존):
 *    - 동일 CronScheduler 인스턴스에 대한 start(), stop(), RELEASE(finalize) 호출은
 *      호출자 측에서 외부 직렬화해야 합니다.
 *    - stop()이 완료되기 전에 다른 스레드에서 start(), stop(), RELEASE()를
 *      동시 호출하지 마십시오.
 *    - addCron()/removeCron()은 작업 목록 접근에 대해 내부 동기화되지만,
 *      객체의 수명까지 보장하지 않습니다.
 *    - finalize()와 모든 인스턴스 메서드의 동시 호출은 금지합니다.
 *    - 뮤텍스 잠금 실패 및 워커 종료 미확인 시 부분 격리 정책 (1.8.x):
 *      1) 인스턴스는 new_CronScheduler()를 통해서만 생성해야 하며, stop()은 void 반환 ABI를 유지하되
 *         인스턴스별 비공개 내부 상태에서 종료 요청(running = false 전환)과 종료 확인(pthread_join() == 0
 *         완료)을 구분하여 추적합니다.
 *      2) start(), stop(), addCron(), removeCron() 진입 시 첫 pthread_mutex_lock()이 실패하면
 *         동기화가 성립하지 않으므로 내부 상태(running 및 비공개 종료 상태)를 변경하지 않고 즉시
 *         복귀합니다(addCron/removeCron은 false 반환). finalize() 과정(종료 대기 진입 또는 자원 정리
 *         재잠금 단계)에서 pthread_mutex_lock()이 실패한 경우에도 비동기화 상태 수정을 하지 않고
 *         내부 jobs 해제와 pthread_mutex_destroy()를 보류(누수 감수)한 채 복귀합니다.
 *      3) 잠금 획득 후 워커에 종료를 요청(running = false 전환)했으나 자기 스레드 join 시도,
 *         pthread_join() 실패, 또는 pthread_join() 이후 상태 갱신용 재잠금 실패로 종료 확인을 마치지
 *         못한 경우에는 해당 인스턴스의 비공개 상태가 종료 미확인으로 보존됩니다. 종료 미확인 상태에서는
 *         동일 인스턴스에 대한 후속 start() 재기동이 거부되고 후속 stop()/finalize()에서도 미확인
 *         상태가 유지되며, finalize() 진입 시 활성 워커와의 jobs 버퍼 경쟁 및 사용 중인 뮤텍스
 *         파괴(UB)를 피하기 위해 내부 jobs 해제와 pthread_mutex_destroy()를 보류(누수 감수)합니다.
 *      4) 단, 위 보류 조치는 완전한 안전 폐기가 아닌 부분 격리 정책이며, 상위 Object ARC 계층의
 *         RELEASE()(destroy)는 finalize() 반환 후 인스턴스 본체 메모리를 free()하므로 워커가 살아
 *         있거나 동기화가 손상된 상태에서 RELEASE()를 호출하면 인스턴스 본체에 대한 해제 후 접근(UAF)은
 *         방지할 수 없습니다.
 */

typedef struct CronJob CronJob;
typedef struct CronScheduler CronScheduler;

struct CronJob {
    char     name[64];
    uint64_t seconds;
    uint64_t minutes;
    uint32_t hours;
    uint32_t days;
    uint16_t months;
    uint8_t  weekdays;
    TimerCallback cb;
    void* ud;
};

struct CronScheduler {
    Scheduler       base;
    CronJob*        jobs;
    int             job_count;
    int             job_capacity;
    pthread_t       cron_worker;
    volatile bool   running;
    pthread_mutex_t lock;

    bool (*addCron)   (CronScheduler* self, const char* name, const char* expr, TimerCallback cb, void* ud);
    bool (*removeCron)(CronScheduler* self, const char* name);
    void (*start)     (CronScheduler* self);
    void (*stop)      (CronScheduler* self);
};

CronScheduler* new_CronScheduler(void);

#endif // CRON_SCHEDULER_H
