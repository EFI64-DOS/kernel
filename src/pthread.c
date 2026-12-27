#include "pthread.h"
#include "thread.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define PTHREAD_MAX_THREADS 64
#define PTHREAD_MAX_KEYS    32
#define PTHREAD_MAX_MUTEXES 128
#define PTHREAD_MAX_CONDS   128
#define PTHREAD_UNINIT_HANDLE 0xFFFFFFFFu

extern int ThreadCurrentId(void);

typedef struct {
    void *(*fn)(void *);
    void *arg;
} StartWrap;

typedef struct {
    int in_use;
    volatile int locked;
    int owner;
} KernelMutex;

typedef struct {
    int in_use;
    volatile uint32_t seq;
} KernelCond;

static void *gThreadRetvals[PTHREAD_MAX_THREADS];
static volatile int gThreadDone[PTHREAD_MAX_THREADS];
static void *gTls[PTHREAD_MAX_THREADS][PTHREAD_MAX_KEYS];
static void (*gKeyDestructors[PTHREAD_MAX_KEYS])(void *);
static int gKeyUsed[PTHREAD_MAX_KEYS];

static KernelMutex gMutexes[PTHREAD_MAX_MUTEXES];
static KernelCond  gConds[PTHREAD_MAX_CONDS];

static void PthreadTrampoline(void *raw) {
    StartWrap *w = (StartWrap *)raw;
    void *(*fn)(void *) = w->fn;
    void *arg = w->arg;
    free(w);

    int id = ThreadCurrentId();
    gThreadDone[id] = 0;
    void *ret = fn(arg);
    gThreadRetvals[id] = ret;

    for (int k = 0; k < PTHREAD_MAX_KEYS; k++) {
        if (gKeyUsed[k] && gTls[id][k] && gKeyDestructors[k]) {
            void *val = gTls[id][k];
            gTls[id][k] = NULL;
            gKeyDestructors[k](val);
        }
    }
    gThreadDone[id] = 1;
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start_routine)(void *), void *arg) {
    if (!start_routine) return EINVAL;
    StartWrap *w = (StartWrap *)malloc(sizeof(StartWrap));
    if (!w) return EAGAIN;
    w->fn = start_routine;
    w->arg = arg;

    size_t stack = (attr && attr->stacksize >= 65536) ? (size_t)attr->stacksize : 262144;
    int slot = ThreadCreate(PthreadTrampoline, w, stack);
    if (slot < 0) {
        free(w);
        return EAGAIN;
    }
    gThreadDone[slot] = 0;
    if (thread) *thread = (pthread_t)slot;
    return 0;
}

int pthread_join(pthread_t thread, void **retval) {
    if (thread == 0 || thread >= PTHREAD_MAX_THREADS) return EINVAL;
    while (!gThreadDone[thread]) {
        ThreadYield();
    }
    if (retval) *retval = gThreadRetvals[thread];
    return 0;
}

int pthread_detach(pthread_t thread) { (void)thread; return 0; }
pthread_t pthread_self(void) { return (pthread_t)ThreadCurrentId(); }
int pthread_equal(pthread_t t1, pthread_t t2) { return t1 == t2; }

int pthread_attr_init(pthread_attr_t *attr) {
    if (!attr) return EINVAL;
    memset(attr, 0, sizeof(*attr));
    attr->stacksize = 262144;
    return 0;
}
int pthread_attr_destroy(pthread_attr_t *attr) { (void)attr; return 0; }
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize) {
    if (!attr) return EINVAL;
    attr->stacksize = (int)stacksize;
    return 0;
}

static KernelMutex *ResolveMutex(pthread_mutex_t *m) {
    if (!m) return NULL;
    if (*m == PTHREAD_UNINIT_HANDLE) {
        if (pthread_mutex_init(m, NULL) != 0) return NULL;
    }
    if (*m >= PTHREAD_MAX_MUTEXES || !gMutexes[*m].in_use) return NULL;
    return &gMutexes[*m];
}

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
    (void)a;
    if (!m) return EINVAL;
    for (uint32_t i = 0; i < PTHREAD_MAX_MUTEXES; i++) {
        if (!gMutexes[i].in_use) {
            gMutexes[i].in_use = 1;
            gMutexes[i].locked = 0;
            gMutexes[i].owner = -1;
            *m = i;
            return 0;
        }
    }
    return EAGAIN;
}

int pthread_mutex_destroy(pthread_mutex_t *m) {
    if (!m) return EINVAL;
    if (*m < PTHREAD_MAX_MUTEXES) {
        gMutexes[*m].in_use = 0;
        gMutexes[*m].locked = 0;
        gMutexes[*m].owner = -1;
    }
    *m = PTHREAD_UNINIT_HANDLE;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t *m) {
    KernelMutex *km = ResolveMutex(m);
    if (!km) return EINVAL;
    int me = ThreadCurrentId();
    while (km->locked) {
        ThreadYield();
    }
    km->locked = 1;
    km->owner = me;
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *m) {
    KernelMutex *km = ResolveMutex(m);
    if (!km) return EINVAL;
    if (km->locked) return EBUSY;
    km->locked = 1;
    km->owner = ThreadCurrentId();
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    KernelMutex *km = ResolveMutex(m);
    if (!km) return EINVAL;
    km->owner = -1;
    km->locked = 0;
    return 0;
}

static KernelCond *ResolveCond(pthread_cond_t *c) {
    if (!c) return NULL;
    if (*c == PTHREAD_UNINIT_HANDLE) {
        if (pthread_cond_init(c, NULL) != 0) return NULL;
    }
    if (*c >= PTHREAD_MAX_CONDS || !gConds[*c].in_use) return NULL;
    return &gConds[*c];
}

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
    (void)a;
    if (!c) return EINVAL;
    for (uint32_t i = 0; i < PTHREAD_MAX_CONDS; i++) {
        if (!gConds[i].in_use) {
            gConds[i].in_use = 1;
            gConds[i].seq = 0;
            *c = i;
            return 0;
        }
    }
    return EAGAIN;
}

int pthread_cond_destroy(pthread_cond_t *c) {
    if (!c) return EINVAL;
    if (*c < PTHREAD_MAX_CONDS) {
        gConds[*c].in_use = 0;
        gConds[*c].seq = 0;
    }
    *c = PTHREAD_UNINIT_HANDLE;
    return 0;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    KernelCond *kc = ResolveCond(c);
    if (!kc) return EINVAL;
    uint32_t snap = kc->seq;
    pthread_mutex_unlock(m);
    while (kc->seq == snap) {
        ThreadYield();
    }
    pthread_mutex_lock(m);
    return 0;
}

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime) {
    KernelCond *kc = ResolveCond(c);
    if (!kc || !abstime) return EINVAL;
    uint32_t snap = kc->seq;
    pthread_mutex_unlock(m);
    while (kc->seq == snap) {
        struct timeval now;
        gettimeofday(&now, NULL);
        long now_nsec = (long)now.tv_usec * 1000L;
        if (now.tv_sec > abstime->tv_sec ||
           (now.tv_sec == abstime->tv_sec && now_nsec >= abstime->tv_nsec)) {
            pthread_mutex_lock(m);
            return ETIMEDOUT;
           }
        ThreadYield();
    }
    pthread_mutex_lock(m);
    return 0;
}


int pthread_cond_signal(pthread_cond_t *c) {
    KernelCond *kc = ResolveCond(c);
    if (!kc) return EINVAL;
    kc->seq++;
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *c) {
    KernelCond *kc = ResolveCond(c);
    if (!kc) return EINVAL;
    kc->seq++;
    return 0;
}

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    if (!key) return EINVAL;
    for (uint32_t i = 0; i < PTHREAD_MAX_KEYS; i++) {
        if (!gKeyUsed[i]) {
            gKeyUsed[i] = 1;
            gKeyDestructors[i] = destructor;
            *key = i;
            return 0;
        }
    }
    return EAGAIN;
}

int pthread_key_delete(pthread_key_t key) {
    if (key < PTHREAD_MAX_KEYS) {
        gKeyUsed[key] = 0;
        gKeyDestructors[key] = NULL;
    }
    return 0;
}

void *pthread_getspecific(pthread_key_t key) {
    int id = ThreadCurrentId();
    if (id < 0 || id >= PTHREAD_MAX_THREADS || key >= PTHREAD_MAX_KEYS) return NULL;
    return gTls[id][key];
}

int pthread_setspecific(pthread_key_t key, const void *value) {
    int id = ThreadCurrentId();
    if (id < 0 || id >= PTHREAD_MAX_THREADS || key >= PTHREAD_MAX_KEYS) return EINVAL;
    gTls[id][key] = (void *)value;
    return 0;
}

int pthread_once(pthread_once_t *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    if (!once_control->init_executed) {
        once_control->init_executed = 1;
        init_routine();
    }
    return 0;
}
