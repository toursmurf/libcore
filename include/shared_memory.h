#ifndef SHARED_MEMORY_H
#define SHARED_MEMORY_H

#include "object.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <semaphore.h>

typedef struct SharedMemory SharedMemory;

typedef struct {
    size_t   data_len;
    uint32_t write_cnt;
} ShmHeader;

struct SharedMemory {
    Object   base;
    char     name[64];
    char     sem_name[72];
    size_t   size;
    void* addr;
    int      shm_fd;
    sem_t* sem;
    bool     is_owner;

    /* write, read, clear, getWriteCnt는 lock과 unlock 사이에서 부른다. 스스로 락을 잡지 않는다 */
    bool     (*write)      (SharedMemory* self, const void* data, size_t len);
    size_t   (*read)       (SharedMemory* self, void* buf, size_t buf_len);
    void     (*lock)       (SharedMemory* self); /* 신호로는 풀리지 않는다. 그 밖의 실패는 알리지 못한다 */
    void     (*unlock)     (SharedMemory* self);
    void     (*clear)      (SharedMemory* self);
    size_t   (*dataLen)    (SharedMemory* self);
    uint32_t (*getWriteCnt)(SharedMemory* self);
};

/* create=true : 같은 이름이 있으면 이어 쓰고 내용을 비운다. 크기는 줄이지 않는다.
 *               세마포어는 새로 만들므로, 먼저 열어 둔 쪽과는 lock이 이어지지 않는다.
 *               한 이름은 한 프로세스가 한 번만 생성하고, 나머지는 생성이 끝난 뒤에
 *               create=false로 연다. 여러 프로세스가 함께 생성하는 것은 지원하지 않는다.
 * 크기:
 *  - 실제 크기   : 지금까지의 생성이 정한 가장 큰 크기. 실패한 생성도 늘릴 수 있고, 줄지는 않는다
 *                  (macOS는 페이지 단위로 커짐)
 *  - create=true : 이 객체의 size는 요청한 크기다. 실제가 더 커도 그만큼만 쓰고 읽는다
 *  - create=false: 이 객체의 size는 열었을 때의 실제 크기다. 나중에 커져도 바뀌지 않는다.
 *                  인자 size는 쓰지 않지만 검사는 같다 (0이거나
 *                  PTRDIFF_MAX - sizeof(ShmHeader)를 넘으면 NULL)
 *  - size가 다른 객체가 섞이면, 작은 쪽은 큰 쪽이 쓴 내용을 자기 size까지만 읽는다
 *  - 다시 생성할 때 비우는 범위는 길이, 쓰기 횟수, 요청한 크기까지다. 그 뒤의 바이트는
 *    남지만 길이가 0이 되므로 read로는 읽히지 않는다
 *  - 이미 있는 것을 다시 생성하다 실패해도 지우지는 않는다. 다만 어디서 실패했는지에 따라
 *    실제 크기가 늘었거나, 내용이 비워졌거나, 세마포어의 이름이 없어져 새로 열지 못할 수 있다
 * 이름은 '\0'을 포함해 64바이트까지다 (macOS는 커널 제한이 31자이고, 뒤에 붙는 "_sem"도
 * 들어가야 하므로 27자까지). 실패하면 NULL */
SharedMemory* new_SharedMemory(const char* name, size_t size, bool create);

#endif // SHARED_MEMORY_H