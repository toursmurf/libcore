#define _GNU_SOURCE
#include "shared_memory.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>

static ShmHeader* get_header(SharedMemory* self) {
    return (ShmHeader*)self->addr;
}

static void* get_data_area(SharedMemory* self) {
    return (uint8_t*)self->addr + sizeof(ShmHeader);
}

/* 길이는 다른 프로세스도 바꿀 수 있는 값이다. 한 번만 읽고 매핑 안으로 제한한다.
 * 읽고 쓰는 쪽 모두 원자적으로 다룬다. 내용까지 맞추려면 lock이 필요하다 */
static size_t stored_len(SharedMemory* self) {
    size_t len = __atomic_load_n(&get_header(self)->data_len, __ATOMIC_RELAXED);
    return len > self->size ? self->size : len;
}

static void SharedMemory_lock(SharedMemory* self) {
    if (!self || !self->sem) {
        return;
    }
    /* 신호로 깨어나면 락을 얻은 것이 아니므로 다시 기다린다 */
    while (sem_wait(self->sem) == -1 && errno == EINTR) {
    }
}

static void SharedMemory_unlock(SharedMemory* self) {
    if (!self || !self->sem) {
        return;
    }
    sem_post(self->sem);
}

static bool SharedMemory_write(SharedMemory* self, const void* data, size_t len) {
    if (!self || !data || len == 0) {
        return false;
    }
    if (len > self->size) {
        return false;
    }

    ShmHeader* hdr  = get_header(self);
    void* area = get_data_area(self);

    memcpy(area, data, len);
    __atomic_store_n(&hdr->data_len, len, __ATOMIC_RELAXED);
    hdr->write_cnt++;

    return true;
}

static size_t SharedMemory_read(SharedMemory* self, void* buf, size_t buf_len) {
    if (!self || !buf || buf_len == 0) {
        return 0;
    }

    void* area = get_data_area(self);

    size_t copy_len = stored_len(self);

    if (copy_len == 0) {
        return 0;
    }
    if (copy_len > buf_len) {
        copy_len = buf_len;
    }

    memcpy(buf, area, copy_len);
    return copy_len;
}

static void SharedMemory_clear(SharedMemory* self) {
    if (!self || !self->addr) {
        return;
    }

    ShmHeader* hdr = get_header(self);
    __atomic_store_n(&hdr->data_len, 0, __ATOMIC_RELAXED);
    hdr->write_cnt = 0;

    memset(get_data_area(self), 0, self->size);
}

static size_t SharedMemory_dataLen(SharedMemory* self) {
    if (!self || !self->addr) {
        return 0;
    }
    return stored_len(self);
}

static uint32_t SharedMemory_getWriteCnt(SharedMemory* self) {
    if (!self || !self->addr) {
        return 0;
    }
    return get_header(self)->write_cnt;
}

static void SharedMemory_finalize(Object* obj) {
    SharedMemory* self = (SharedMemory*)obj;

    if (self->addr && self->addr != MAP_FAILED) {
        munmap(self->addr, sizeof(ShmHeader) + self->size);
        self->addr = NULL;
    }

    if (self->shm_fd >= 0) {
        close(self->shm_fd);
        self->shm_fd = -1;
    }

    if (self->sem && self->sem != SEM_FAILED) {
        sem_close(self->sem);
        self->sem = NULL;
    }

    if (self->is_owner) {
        shm_unlink(self->name);
        sem_unlink(self->sem_name);
    }
}

static const Class _shmClass = {
    .name     = "SharedMemory",
    .size     = sizeof(SharedMemory),
    .finalize = SharedMemory_finalize
};

/* 적어도 size바이트로 만든다. 더 크면 그대로 둔다. 줄이면 쓰고 있던 프로세스가
 * 매핑 밖을 건드리게 되므로, 다른 생성자와 겹쳐도 줄어들지 않는 방법만 쓴다 */
static int ensure_size(int fd, off_t size) {
#if defined(__linux__)
    /* 늘리기만 하고, 공간이 모자라면 여기서 ENOSPC로 끝난다 */
    int err;
    do {
        err = posix_fallocate(fd, 0, size);
    } while (err == EINTR);
    if (err != 0) {
        errno = err;
        return -1;
    }
    return 0;
#else
    /* macOS는 공유 메모리의 크기를 한 번만 정할 수 있다. 다른 생성자가 먼저 정했으면 그 크기를 본다 */
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size >= size) return 0;
    if (ftruncate(fd, size) == 0) return 0;
    int err = errno;
    if (fstat(fd, &st) == 0 && st.st_size >= size) return 0;
    errno = err;
    return -1;
#endif
}

/* 생성을 그만둔다. 이번 호출이 새로 만든 공유 메모리만 지우고, 이미 있던 것은 남긴다 */
static SharedMemory* give_up(SharedMemory* self, bool created) {
    int err = errno;
    if (created) {
        shm_unlink(self->name);
    }
    RELEASE((Object*)self);
    errno = err;
    return NULL;
}

SharedMemory* new_SharedMemory(const char* name, size_t size, bool create) {
    if (!name || size == 0) {
        return NULL;
    }
    if (size > (size_t)PTRDIFF_MAX - sizeof(ShmHeader)) {
        errno = EINVAL;
        return NULL;
    }
    /* 이름이 잘리면 해제할 때 다른 이름을 지우게 된다 */
    if (strlen(name) >= sizeof(((SharedMemory*)0)->name)) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    SharedMemory* self = (SharedMemory*)calloc(1, sizeof(SharedMemory));
    if (!self) {
        return NULL;
    }

    Object_Init((Object*)self, &_shmClass);

    strncpy(self->name, name, sizeof(self->name) - 1);
    snprintf(self->sem_name, sizeof(self->sem_name), "%s_sem", name);

    self->size     = size;
    self->shm_fd   = -1;
    self->addr     = NULL;
    self->sem      = NULL;
    self->is_owner = false; /* 끝까지 성공한 뒤에 정한다 */

    size_t total_size = sizeof(ShmHeader) + size;

    bool created = false;
    if (create) {
        self->shm_fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0666);
        created = self->shm_fd >= 0;
        if (!created && errno == EEXIST) {
            self->shm_fd = shm_open(name, O_CREAT | O_RDWR, 0666);
        }
    } else {
        self->shm_fd = shm_open(name, O_RDWR, 0666);
    }
    if (self->shm_fd < 0) {
        return give_up(self, created);
    }

    if (create) {
        if (ensure_size(self->shm_fd, (off_t)total_size) < 0) {
            return give_up(self, created);
        }
    } else {
        struct stat st;
        if (fstat(self->shm_fd, &st) < 0) {
            return give_up(self, created);
        }
        if (st.st_size <= (off_t)sizeof(ShmHeader)) {
            errno = EINVAL;
            return give_up(self, created);
        }
        total_size = (size_t)st.st_size;
        self->size = total_size - sizeof(ShmHeader);
    }

    self->addr = mmap(NULL, total_size, PROT_READ | PROT_WRITE, MAP_SHARED, self->shm_fd, 0);
    if (self->addr == MAP_FAILED) {
        self->addr = NULL;
        return give_up(self, created);
    }

    if (create) {
        memset(self->addr, 0, total_size);
    }

    if (create) {
        sem_unlink(self->sem_name);
        self->sem = sem_open(self->sem_name, O_CREAT | O_EXCL, 0666, 1);
    } else {
        self->sem = sem_open(self->sem_name, 0);
    }

    if (self->sem == SEM_FAILED) {
        self->sem = NULL;
        return give_up(self, created);
    }

    self->is_owner = create;

    self->write       = SharedMemory_write;
    self->read        = SharedMemory_read;
    self->lock        = SharedMemory_lock;
    self->unlock      = SharedMemory_unlock;
    self->clear       = SharedMemory_clear;
    self->dataLen     = SharedMemory_dataLen;
    self->getWriteCnt = SharedMemory_getWriteCnt;

    return self;
}