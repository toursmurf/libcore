/* semaphore_obj.c */
#include "semaphore_obj.h"
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>

#ifdef __APPLE__
#include <limits.h>
#include <pthread.h>

typedef struct {
    Semaphore       pub;    /* 반드시 첫 멤버 (공개 구조체 ABI 유지) */
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    int             count;
} SemaphoreImpl;

static void impl_wait(Semaphore* self) {
    if (!self) abort();
    SemaphoreImpl* impl = (SemaphoreImpl*)self;
    if (pthread_mutex_lock(&impl->lock) != 0) abort();
    if (impl->count < 0) abort();
    while (impl->count == 0) {
        if (pthread_cond_wait(&impl->cond, &impl->lock) != 0) abort();
    }
    if (impl->count <= 0) abort();
    impl->count--;
    if (pthread_mutex_unlock(&impl->lock) != 0) abort();
}

static void impl_post(Semaphore* self) {
    if (!self) abort();
    SemaphoreImpl* impl = (SemaphoreImpl*)self;
    if (pthread_mutex_lock(&impl->lock) != 0) abort();
    if (impl->count < 0 || impl->count >= INT_MAX) abort();
    impl->count++;
    if (pthread_cond_signal(&impl->cond) != 0) abort();
    if (pthread_mutex_unlock(&impl->lock) != 0) abort();
}

static bool impl_tryWait(Semaphore* self) {
    if (!self) abort();
    SemaphoreImpl* impl = (SemaphoreImpl*)self;
    if (pthread_mutex_lock(&impl->lock) != 0) abort();
    if (impl->count < 0) abort();
    bool acquired = false;
    if (impl->count > 0) {
        impl->count--;
        acquired = true;
    }
    if (pthread_mutex_unlock(&impl->lock) != 0) abort();
    return acquired;
}

static int impl_getValue(Semaphore* self) {
    if (!self) abort();
    SemaphoreImpl* impl = (SemaphoreImpl*)self;
    if (pthread_mutex_lock(&impl->lock) != 0) abort();
    if (impl->count < 0) abort();
    int val = impl->count;
    if (pthread_mutex_unlock(&impl->lock) != 0) abort();
    return val;
}

static void Semaphore_Finalize(Object* self) {
    if (!self) abort();
    SemaphoreImpl* impl = (SemaphoreImpl*)self;
    if (pthread_cond_destroy(&impl->cond) != 0) {
        abort();
    }
    if (pthread_mutex_destroy(&impl->lock) != 0) {
        abort();
    }
}

const Class semaphoreClass = {
    .name = "Semaphore",
    .size = sizeof(SemaphoreImpl),
    .finalize = Semaphore_Finalize
};

Semaphore* new_Semaphore(int initial_value) {
    if (initial_value < 0) return NULL;

    SemaphoreImpl* impl = (SemaphoreImpl*)calloc(1, sizeof(SemaphoreImpl));
    if (!impl) return NULL;

    if (pthread_mutex_init(&impl->lock, NULL) != 0) {
        free(impl);
        return NULL;
    }
    if (pthread_cond_init(&impl->cond, NULL) != 0) {
        if (pthread_mutex_destroy(&impl->lock) != 0) {
            abort();
        }
        free(impl);
        return NULL;
    }

    Object_Init((Object*)&impl->pub, &semaphoreClass);
    impl->count = initial_value;
    impl->pub.wait = impl_wait;
    impl->pub.post = impl_post;
    impl->pub.tryWait = impl_tryWait;
    impl->pub.getValue = impl_getValue;
    return &impl->pub;
}

#else /* Linux: 검증된 sem_t 경로 유지 */

static void impl_wait(Semaphore* self) {
    if (!self) abort();
    while (sem_wait(&self->sem) != 0) {
        if (errno == EINTR) continue;
        abort();
    }
}

static void impl_post(Semaphore* self) {
    if (!self) abort();
    if (sem_post(&self->sem) != 0) {
        abort();
    }
}

static bool impl_tryWait(Semaphore* self) {
    if (!self) abort();
    while (sem_trywait(&self->sem) != 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN) return false;
        abort();
    }
    return true;
}

static int impl_getValue(Semaphore* self) {
    if (!self) abort();
    int val = 0;
    if (sem_getvalue(&self->sem, &val) != 0) {
        abort();
    }
    return (val < 0) ? 0 : val;
}

static void Semaphore_Finalize(Object* self) {
    if (!self) abort();
    Semaphore* s = (Semaphore*)self;
    if (sem_destroy(&s->sem) != 0) {
        abort();
    }
}

const Class semaphoreClass = {
    .name = "Semaphore",
    .size = sizeof(Semaphore),
    .finalize = Semaphore_Finalize
};

Semaphore* new_Semaphore(int initial_value) {
    if (initial_value < 0) return NULL;

    Semaphore* s = (Semaphore*)calloc(1, sizeof(Semaphore));
    if (!s) return NULL;

    if (sem_init(&s->sem, 0, (unsigned int)initial_value) != 0) {
        free(s);
        return NULL;
    }

    Object_Init((Object*)s, &semaphoreClass);
    s->wait = impl_wait;
    s->post = impl_post;
    s->tryWait = impl_tryWait;
    s->getValue = impl_getValue;
    return s;
}

#endif
