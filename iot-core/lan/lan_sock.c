/**
 * @file lan_sock.c
 * @brief Select-based socket event loop that drives LAN and AI monitor
 * sockets from one thread.
 *
 * A single LAN_SLOOP_S instance keeps a fixed-size reader table, the highest
 * socket number, a termination flag and a queue for adding, updating and
 * removing readers without taking a lock in the loop thread. The table holds
 * LAN_UDP_READER_CNT resident slots plus tuya_lan_get_client_num() client
 * slots.
 *
 * tuya_sock_loop_init() allocates the table, creates the queue and starts
 * the "lan_sock_loop" thread. Each iteration takes at most one queued reader
 * update, runs every reader's pre_select hook, and, when at least one
 * descriptor is registered, calls core_net_select() on the read and exception
 * sets with a one-second timeout. Exception descriptors invoke their err
 * hook, readable descriptors their read hook, and the loop ends when
 * tuya_sock_loop_disable() clears the terminate flag; each reader's quit hook
 * then runs before the resources are released and tuya_lan_exit() is called.
 *
 * Registration and unregistration only enqueue a sloop_sock_t, so they are
 * safe from other threads; the loop performs the actual table update and
 * closing of removed sockets. A zero-reader table makes the loop sleep for
 * two seconds per iteration.
 *
 * @copyright Copyright (c) 2021-2024 Tuya Inc. All Rights Reserved.
 *
 */

#include "lan_sock.h"
#include "core_api.h"
#include "core_network.h"
#include "tuya_lan.h"

#pragma pack(1)

#define LAN_UDP_READER_CNT 5
typedef struct LAN_SLOOP_S {
    int max_sock;
    THREAD_HANDLE thread;
    int cnt;
    sloop_sock_t *readers;
    TUYA_FD_SET_T *fd_sets;
    QUEUE_HANDLE queue;
    bool running;
    bool shared;
} LAN_SLOOP_S, *P_LAN_SLOOP_S;
#pragma pack()

/* Keep the TCP and UDP registrations together so a failed enqueue cannot
 * leave a callback referencing a partially initialized LAN manager. */
typedef struct {
    sloop_sock_t reader;
    sloop_sock_t second;
} reader_update_t;

static P_LAN_SLOOP_S g_sloop = NULL;
/* The loop thread may exit while other services query its status. */
static MUTEX_HANDLE s_loop_mutex = NULL;
#define LAN_QUEUE_NUM 6

#ifndef STACK_SIZE_LAN
#define STACK_SIZE_LAN (4 * 1024)
#endif

static uint32_t __ty_sock_get_reader_num(void)
{
    return (LAN_UDP_READER_CNT + tuya_lan_get_client_num());
}

static void __sock_table_set_fds(TUYA_FD_SET_T *rfds, TUYA_FD_SET_T *efds)
{
    int idx;
    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        if (g_sloop->readers[idx].sock >= 0) {
            core_net_fd_set(g_sloop->readers[idx].sock, rfds);
            core_net_fd_set(g_sloop->readers[idx].sock, efds);
        }
    }
}

static void __sock_select_err_handle()
{
    int idx;
    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        if (g_sloop->readers[idx].sock >= 0) {
            if (g_sloop->readers[idx].err) {
                g_sloop->readers[idx].err(g_sloop->readers[idx].sock);
            }
        }
    }
    return;
}

static void sock_loop_deinit(void)
{
    if (NULL == g_sloop) {
        return;
    }

    uint8_t idx = 0;
    if (g_sloop->readers) {
        for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
            if (g_sloop->readers[idx].sock != -1) {
                PR_DEBUG("deinit lan sock %d and close it", g_sloop->readers[idx].sock);
                core_net_close(g_sloop->readers[idx].sock);
            }
        }
        core_free(g_sloop->readers);
        g_sloop->readers = NULL;
    }
    if (g_sloop->fd_sets) {
        core_free(g_sloop->fd_sets);
    }
    if (g_sloop->queue) {
        core_queue_free(g_sloop->queue);
    }
    if (g_sloop->thread) {
        core_thread_delete(g_sloop->thread);
    }
    core_free(g_sloop);
    g_sloop = NULL;
    PR_DEBUG("deinit sock loop success");
    return;
}

void __ty_add_sock_reader(sloop_sock_t sock_info)
{
    if (sock_info.sock > g_sloop->max_sock) {
        g_sloop->max_sock = sock_info.sock;
    }

    uint8_t idx = 0;
    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        if ((sock_info.sock == g_sloop->readers[idx].sock) && (g_sloop->readers[idx].read == sock_info.read)) {
            PR_DEBUG("update lan sock %d,read:%p", sock_info.sock, sock_info.read);
            memset(&g_sloop->readers[idx], 0, sizeof(sloop_sock_t));
            memcpy(&g_sloop->readers[idx], &sock_info, sizeof(sloop_sock_t));
            break;
        }
    }

    if (idx == __ty_sock_get_reader_num()) {
        for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
            if (-1 == g_sloop->readers[idx].sock) {
                PR_DEBUG("reg lan sock %d,read:%p", sock_info.sock, sock_info.read);
                memset(&g_sloop->readers[idx], 0, sizeof(sloop_sock_t));
                memcpy(&g_sloop->readers[idx], &sock_info, sizeof(sloop_sock_t));
                g_sloop->cnt++;
                break;
            }
        }
    }

    if (idx == __ty_sock_get_reader_num()) {
        PR_ERR("out of range");
        return;
    }

    return;
}

void __ty_del_sock_reader(int sock)
{
    uint8_t idx = 0;
    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        if (g_sloop->readers[idx].sock == sock) {
            PR_DEBUG("unreg lan sock %d and close it", sock);
            core_net_close(g_sloop->readers[idx].sock);
            g_sloop->readers[idx].sock = -1;
            g_sloop->readers[idx].pre_select = NULL;
            g_sloop->readers[idx].read = NULL;
            g_sloop->readers[idx].err = NULL;
            g_sloop->readers[idx].quit = NULL;
            g_sloop->cnt--;
            break;
        }
    }

    if (idx == __ty_sock_get_reader_num()) {
        PR_ERR("unreg not found");
        return;
    }

    return;
}

static void apply_reader_update(const reader_update_t *update)
{
    if (!update->reader.read) {
        __ty_del_sock_reader(update->reader.sock);
        return;
    }
    __ty_add_sock_reader(update->reader);
    if (update->second.read) {
        __ty_add_sock_reader(update->second);
    }
}

void tuya_sock_loop_run(void *data)
{
    int actv_cnt = 0;
    int idx = 0;
    TUYA_FD_SET_T *rfds = &g_sloop->fd_sets[0];
    TUYA_FD_SET_T *efds = &g_sloop->fd_sets[1];
    reader_update_t queue_data;

    while (tuya_get_sock_loop_terminate()) {
        if (core_queue_fetch(g_sloop->queue, &queue_data, 0) == OPRT_OK) {
            apply_reader_update(&queue_data);
        }
        for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
            if (g_sloop->readers[idx].pre_select) {
                g_sloop->readers[idx].pre_select();
            }
        }
        if (g_sloop->cnt == 0) {
            core_system_sleep(2000);
            continue;
        }

        core_net_fd_zero(rfds);
        core_net_fd_zero(efds);
        __sock_table_set_fds(rfds, efds);
        actv_cnt = core_net_select(g_sloop->max_sock + 1, rfds, NULL, efds, 1 * 1000);
        if (actv_cnt < 0) {
            PR_ERR("errno:%d", core_net_get_errno());
            __sock_select_err_handle();
            core_system_sleep(1000);
            continue;
        } else if (actv_cnt == 0) {
            continue;
        } else {
            for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
                if (g_sloop->readers[idx].sock >= 0) {
                    if (0 == core_net_fd_isset(g_sloop->readers[idx].sock, efds)) {
                        continue;
                    }
                    if (g_sloop->readers[idx].err) {
                        PR_ERR("socket err:%d, sock:%d, idx:%d", core_net_get_errno(), g_sloop->readers[idx].sock, idx);
                        g_sloop->readers[idx].err(g_sloop->readers[idx].sock);
                    }
                    actv_cnt--;
                    if (0 == actv_cnt) {
                        break;
                    }
                }
            }
        }

        if (0 == actv_cnt) {
            continue;
        }

        for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
            if (g_sloop->readers[idx].sock >= 0) {
                if (core_net_fd_isset(g_sloop->readers[idx].sock, rfds)) {
                    if (g_sloop->readers[idx].read) {
                        g_sloop->readers[idx].read(g_sloop->readers[idx].sock);
                        actv_cnt--;
                        if (0 == actv_cnt) {
                            break;
                        }
                    }
                }
            }
        }
    }

    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        if (g_sloop->readers[idx].quit) {
            g_sloop->readers[idx].quit();
        }
    }

    tuya_lan_exit();
    /* Suspension can precede the first select. Account for readers whose
     * registrations are still in the queue before closing the table. */
    while (core_queue_fetch(g_sloop->queue, &queue_data, 0) == OPRT_OK) {
        apply_reader_update(&queue_data);
    }
    if (core_mutex_lock(s_loop_mutex) == OPRT_OK) {
        sock_loop_deinit();
        core_mutex_unlock(s_loop_mutex);
    }
}

BOOL_T tuya_sock_loop_shared(void)
{
    if (!s_loop_mutex || core_mutex_lock(s_loop_mutex) != OPRT_OK) {
        return false;
    }
    bool shared = g_sloop && g_sloop->shared;
    core_mutex_unlock(s_loop_mutex);
    return shared;
}

/**
 * @brief Initializes the socket loop for LAN communication.
 *
 * This function initializes the socket loop for LAN communication in the Tuya
 * Open SDK for devices. It sets up the necessary resources and configurations
 * for the socket loop to handle LAN communication.
 *
 * @return The result of the operation.
 *         - OPRT_OK: The socket loop initialization was successful.
 *         - Other values: An error occurred during the socket loop
 * initialization.
 */
static OPERATE_RET sock_loop_start(void)
{
    OPERATE_RET op_ret = OPRT_OK;
    uint8_t idx = 0;
    g_sloop = core_malloc(sizeof(LAN_SLOOP_S));
    if (NULL == g_sloop) {
        return OPRT_MALLOC_FAILED;
    }
    memset(g_sloop, 0, sizeof(LAN_SLOOP_S));
    g_sloop->running = true;

    op_ret = core_queue_create_init(&g_sloop->queue, sizeof(reader_update_t), LAN_QUEUE_NUM);
    if (OPRT_OK != op_ret) {
        PR_ERR("init queue err");
        goto Err;
    }

    uint32_t readers_len = __ty_sock_get_reader_num() * sizeof(sloop_sock_t);
    g_sloop->readers = core_malloc(readers_len);
    if (NULL == g_sloop->readers) {
        PR_ERR("core_malloc err");
        op_ret = OPRT_MALLOC_FAILED;
        goto Err;
    }
    memset(g_sloop->readers, 0, readers_len);
    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        g_sloop->readers[idx].sock = -1;
    }
    /* Report allocation failures to the caller before starting the worker. */
    g_sloop->fd_sets = core_malloc(2 * sizeof(TUYA_FD_SET_T));
    if (!g_sloop->fd_sets) {
        op_ret = OPRT_MALLOC_FAILED;
        goto Err;
    }
    THREAD_CFG_T thread_cfg = {.priority = THREAD_PRIO_2, .stackDepth = STACK_SIZE_LAN, .thrdname = "lan_sock_loop"};

    op_ret = core_thread_create_and_start(&g_sloop->thread, NULL, NULL, tuya_sock_loop_run, NULL, &thread_cfg);
    if (OPRT_OK != op_ret) {
        goto Err;
    }

    PR_DEBUG("init sock loop success");
    return OPRT_OK;

Err:
    PR_DEBUG("init error");

    sock_loop_deinit();
    return op_ret;
}

static int sock_loop_init(bool external)
{
    int rt = OPRT_OK;
    if (!s_loop_mutex) {
        TUYA_CALL_ERR_RETURN(core_mutex_create_init(&s_loop_mutex));
    }
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_loop_mutex));
    if (!g_sloop) {
        rt = sock_loop_start();
    } else if (!g_sloop->running) {
        rt = OPRT_RESOURCE_NOT_READY;
    }
    if (rt == OPRT_OK && external) {
        g_sloop->shared = true;
    }
    core_mutex_unlock(s_loop_mutex);
    return rt;
}

OPERATE_RET tuya_sock_loop_init(void)
{
    if (!iot_work_begin()) {
        return OPRT_RESOURCE_NOT_READY;
    }
    int rt = sock_loop_init(true);
    iot_work_end();
    return rt;
}

OPERATE_RET tuya_sock_loop_init_lan(void)
{
    return sock_loop_init(false);
}

/**
 * @brief Registers a LAN socket.
 *
 * This function is used to register a LAN socket for communication.
 *
 * @param sock_info The information of the socket to be registered.
 * @return The result of the operation.
 *         Possible return values:
 *         - OPRT_OK: The socket was successfully registered.
 *         - Other error codes: An error occurred while registering the socket.
 */
OPERATE_RET tuya_reg_lan_sock(sloop_sock_t sock_info)
{
    reader_update_t update = {.reader = sock_info};
    return core_queue_post(g_sloop->queue, &update, 0);
}

OPERATE_RET tuya_reg_lan_servers(sloop_sock_t tcp, sloop_sock_t udp)
{
    reader_update_t update = {.reader = tcp, .second = udp};
    return core_queue_post(g_sloop->queue, &update, 0);
}

/**
 * @brief Unregisters a LAN socket.
 *
 * This function unregisters a LAN socket identified by the given socket
 * descriptor.
 *
 * @param sock The socket descriptor of the LAN socket to unregister.
 * @return The result of the operation. Possible values are:
 *         - OPRT_OK: The LAN socket was successfully unregistered.
 *         - Other error codes indicating the failure reason.
 */
OPERATE_RET tuya_unreg_lan_sock(int sock)
{
    reader_update_t update = {.reader.sock = sock};
    return core_queue_post(g_sloop->queue, &update, 0);
}

/**
 * @brief Disables the socket loop for Tuya Cloud service.
 *
 * This function disables the socket loop used for Tuya Cloud service. Once
 * disabled, the socket loop will no longer process incoming socket events.
 */
void tuya_sock_loop_disable(void)
{
    if (!s_loop_mutex || core_mutex_lock(s_loop_mutex) != OPRT_OK) {
        return;
    }
    if (g_sloop) {
        g_sloop->running = false;
    }
    core_mutex_unlock(s_loop_mutex);
}

/**
 * @brief Retrieves the termination status of the socket loop.
 *
 * This function returns the termination status of the socket loop.
 *
 * @return The termination status of the socket loop.
 *         - TRUE: The socket loop should continue.
 *         - FALSE: The socket loop should exit.
 */
BOOL_T tuya_get_sock_loop_terminate(void)
{
    if (!s_loop_mutex || core_mutex_lock(s_loop_mutex) != OPRT_OK) {
        return false;
    }
    bool running = g_sloop && g_sloop->running;
    core_mutex_unlock(s_loop_mutex);
    return running;
}

BOOL_T tuya_sock_loop_is_inited(void)
{
    if (!s_loop_mutex || core_mutex_lock(s_loop_mutex) != OPRT_OK) {
        return false;
    }
    bool initialized = g_sloop != NULL;
    core_mutex_unlock(s_loop_mutex);
    return initialized;
}

/**
 * @brief Function to dump the LAN socket reader.
 *
 * This function is responsible for dumping the LAN socket reader.
 * It does not take any parameters and does not return a value.
 */
void tuya_dump_lan_sock_reader(void)
{
    uint8_t idx = 0;
    if (NULL == g_sloop) {
        return;
    }
    PR_DEBUG("**************lan sock reader info dump begin**************");
    PR_DEBUG("support readers:%d", __ty_sock_get_reader_num());
    PR_DEBUG("sock cnt:%d", g_sloop->cnt);
    PR_DEBUG("terminate:%d", tuya_get_sock_loop_terminate());
    PR_DEBUG("max_sock:%d", g_sloop->max_sock);
    for (idx = 0; idx < __ty_sock_get_reader_num(); idx++) {
        if (g_sloop->readers[idx].read) {
            PR_DEBUG("***** sock:%d *****", g_sloop->readers[idx].sock);
            PR_DEBUG("read:%p", g_sloop->readers[idx].read);
            if (g_sloop->readers[idx].err) {
                PR_DEBUG("err:%p", g_sloop->readers[idx].err);
            }
            if (g_sloop->readers[idx].pre_select) {
                PR_DEBUG("pre_select:%p", g_sloop->readers[idx].pre_select);
            }
            if (g_sloop->readers[idx].quit) {
                PR_DEBUG("quit:%p", g_sloop->readers[idx].quit);
            }
        }
    }
    PR_DEBUG("**************lan sock reader info dump end**************");

    return;
}
