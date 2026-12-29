/* Agent workers use the Core thread exit callback as the completion point.
 * The owner keeps each module alive until its worker has stopped using it. */
#include "tuya_ai_private.h"
#include "core_mutex.h"
#include "core_semaphore.h"
#include "uni_log.h"

typedef struct {
    THREAD_HANDLE thread;
    THREAD_HANDLE caller_id;
    THREAD_FUNC_CB run;
    SEM_HANDLE stop;
    SEM_HANDLE done;
} AI_WORKER_T;

STATIC AI_WORKER_T workers[AI_WORKER_COUNT] = {0};
STATIC MUTEX_HANDLE worker_mutex = NULL;

STATIC VOID worker_run(VOID *arg)
{
    AI_WORKER_T *worker = arg;
    core_mutex_lock(worker_mutex);
    core_thread_get_id(&worker->caller_id);
    core_mutex_unlock(worker_mutex);
    worker->run(NULL);
    core_thread_delete(worker->thread);
}

/* Core exit callbacks take no argument. Signal the specific worker even
 * when the platform cannot supply the calling thread's identity. */
STATIC VOID client_exit(VOID) { core_semaphore_post(workers[AI_WORKER_CLIENT].done); }
STATIC VOID input_exit(VOID)  { core_semaphore_post(workers[AI_WORKER_INPUT].done); }
STATIC VOID output_exit(VOID) { core_semaphore_post(workers[AI_WORKER_OUTPUT].done); }
STATIC VOID biz_exit(VOID)    { core_semaphore_post(workers[AI_WORKER_BIZ].done); }

STATIC const THREAD_EXIT_CB exit_callbacks[AI_WORKER_COUNT] = {
    [AI_WORKER_CLIENT] = client_exit,
    [AI_WORKER_INPUT]  = input_exit,
    [AI_WORKER_OUTPUT] = output_exit,
    [AI_WORKER_BIZ]    = biz_exit,
};

BOOL_T ai_worker_is_current(VOID)
{
    /* A Core thread handle is not the same as the current thread ID. */
    THREAD_HANDLE self = NULL;
    if (!worker_mutex || core_thread_get_id(&self) != OPRT_OK || !self) {
        return FALSE;
    }
    BOOL_T found = FALSE;
    core_mutex_lock(worker_mutex);
    for (UINT_T i = 0; i < AI_WORKER_COUNT; ++i) {
        if (workers[i].caller_id == self) {
            found = TRUE;
            break;
        }
    }
    core_mutex_unlock(worker_mutex);
    return found;
}

STATIC VOID worker_release(AI_WORKER_T *worker)
{
    core_mutex_lock(worker_mutex);
    if (worker->done) {
        core_semaphore_release(worker->done);
    }
    core_semaphore_release(worker->stop);
    *worker = (AI_WORKER_T){0};
    core_mutex_unlock(worker_mutex);
}

OPERATE_RET ai_worker_start(AI_WORKER_E id, THREAD_FUNC_CB run, const THREAD_CFG_T *cfg)
{
    AI_WORKER_T *worker = &workers[id];
    if (worker->thread) {
        return OPRT_OK;
    }
    int rt = OPRT_OK;
    if (!worker_mutex) {
        TUYA_CALL_ERR_RETURN(core_mutex_create_init(&worker_mutex));
    }
    TUYA_CALL_ERR_RETURN(core_semaphore_create_init(&worker->stop, 0, 1));
    TUYA_CALL_ERR_GOTO(core_semaphore_create_init(&worker->done, 0, 1), fail);
    worker->run = run;
    TUYA_CALL_ERR_GOTO(core_thread_create_and_start(&worker->thread, NULL, exit_callbacks[id], worker_run,
                                                   worker, cfg), fail);
    return OPRT_OK;

fail:
    worker_release(worker);
    return rt;
}

BOOL_T ai_worker_wait_stop(AI_WORKER_E id, UINT_T timeout_ms)
{
    return core_semaphore_wait(workers[id].stop, timeout_ms) == OPRT_OK;
}

VOID ai_worker_stop(AI_WORKER_E id)
{
    AI_WORKER_T *worker = &workers[id];
    if (!worker->thread) {
        return;
    }
    core_semaphore_post(worker->stop);
    while (core_semaphore_wait_forever(worker->done) != OPRT_OK) {
        PR_ERR("waiting for AI worker %d to exit", id);
    }
    worker_release(worker);
}
