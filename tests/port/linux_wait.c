// Host regression tests for the Linux port. Inject time and EINTR deterministically.
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>

static int interrupted;
static int interrupt_once(sem_t *sem)
{
    if (!interrupted++) {
        errno = EINTR;
        return -1;
    }
    return sem_wait(sem);
}

static int fixed_time(clockid_t id, struct timespec *ts)
{
    (void)id;
    *ts = (struct timespec){.tv_sec = 7, .tv_nsec = 999500000};
    return 0;
}

static int failed_notifications;
static int fail_notify(pthread_cond_t *cond)
{
    (void)cond;
    failed_notifications++;
    return EINVAL;
}

#define pthread_cond_signal fail_notify
#define sem_wait interrupt_once
#define clock_gettime fixed_time
#include "../../port/linux/src/port_api.c"
#undef clock_gettime
#undef sem_wait
#undef pthread_cond_signal

static void test_transfer(void)
{
    QUEUE_HANDLE q;
    int value = 42, out;
    assert(__queue_create_init(&q, sizeof(value), 1) == OPRT_OK);
    rpa_queue_t *ring = ((PORT_QUEUE_T *)q)->queue;
    // Simulate a waiter. A notification error must not reverse an ownership transfer.
    for (unsigned wait = 0; wait <= 1; ++wait) {
        ring->empty_waiters = 1;
        assert(__queue_post(q, &value, wait) == OPRT_OK);
        ring->empty_waiters = 0;
        assert(__queue_post(q, &value, wait) == OPRT_OS_ADAPTER_QUEUE_SEND_FAIL);
        ring->full_waiters = 1;
        assert(__queue_fetch(q, &out, wait) == OPRT_OK && out == value);
        ring->full_waiters = 0;
    }
    assert(failed_notifications == 4);
    __queue_free(q);
}

static void test_queue(void)
{
    for (int i = 0; i < 10000; ++i) {
        QUEUE_HANDLE q;
        int a = 1, b = 2, c = 3, out;
        assert(__queue_create_init(&q, sizeof(a), 2) == OPRT_OK);
        assert(__queue_post(q, &a, 0) == OPRT_OK);
        assert(__queue_post(q, &b, 0) == OPRT_OK);
        assert(__queue_post(q, &c, 0) == OPRT_OS_ADAPTER_QUEUE_SEND_FAIL);
        assert(__queue_fetch(q, &out, 0) == OPRT_OK && out == a);
        assert(__queue_post(q, &c, 0) == OPRT_OK);
        // Destroy full, partially consumed and empty queues after wraparound.
        if (i % 3 != 0) {
            assert(__queue_fetch(q, &out, 0) == OPRT_OK && out == b);
        }
        if (i % 3 == 2) {
            assert(__queue_fetch(q, &out, 0) == OPRT_OK && out == c);
            assert(__queue_fetch(q, &out, 0) == OPRT_OS_ADAPTER_QUEUE_RECV_FAIL);
        }
        __queue_free(q);
    }
}

static void test_deadline(void)
{
    const unsigned waits[] = {1, 0, 999, 1000, 1001, UINT32_MAX - 1};
    for (size_t i = 0; i < sizeof(waits) / sizeof(waits[0]); ++i) {
        struct timespec ts;
        set_timeout(&ts, waits[i]);
        assert(ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L);
        assert(ts.tv_sec * 1000000000LL + ts.tv_nsec == 7999500000LL + waits[i] * 1000000LL);
    }
}

static void test_interrupt(void)
{
    SEM_HANDLE sem;
    assert(__semaphore_create_init(&sem, 1, 1) == OPRT_OK);
    assert(__semaphore_wait(sem, PORT_SEM_WAIT_FOREVER) == OPRT_OK);
    assert(interrupted == 2);
    assert(__semaphore_release(sem) == OPRT_OK);
}

int main(void)
{
    test_queue();
    test_transfer();
    test_deadline();
    test_interrupt();
    return 0;
}
