/**
 * @file tuya_ai_client.c
 * @author tuya
 * @brief AI basic client: connection state machine, authentication, heartbeat
 *        and downlink packet dispatch.
 * @version 0.1
 *
 * @copyright Copyright (c) 2023 Tuya Inc. All Rights Reserved.
 *
 * Permission is hereby granted, to any person obtaining a copy of this software and
 * associated documentation files (the "Software"), Under the premise of complying
 * with the license of the third-party open source software contained in the software,
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software.
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * tuya_ai_client_init() allocates the singleton AI_BASIC_CLIENT_T, stores the
 * security configuration, initializes MQTT/business sub-modules, timers, the
 * delayed ping work and a dedicated "ai_client" thread, and registers the CA
 * save/restore callbacks with the certificate manager. The thread drives the
 * AI_STATE_* state machine: IDLE waits for MQTT connectivity and time sync,
 * SETUP fetches the server configuration, then CONNECT -> CLIENT_HELLO ->
 * AUTH_REQ -> AUTH_RESP -> RUNNING. Reconnect delays grow over
 * AI_RECONN_TIME_NUM steps; any error is handled per state by
 * __ai_client_handle_err().
 *
 * In RUNNING, received packets are classified: pong, refresh response,
 * connection close, delay-disconnect and all other (business) packets, which
 * are forwarded to the registered AI_BASIC_DATA_HANDLE callback. A ping is
 * scheduled every heartbeat interval; the pong must arrive within
 * AT_PING_TIMEOUT seconds, and three consecutive timeouts close the
 * connection. Under AI_VERSION 2 the runtime also performs an idle check that
 * closes the connection when no business packet arrives inside the check
 * window.
 *
 * TLS server certificates obtained during connection setup are persisted via
 * core_kv under AI_DOMAIN_CA_KV_KEY and restored on reconnect.
 */
#include "gw_intf.h"
#include "uni_log.h"
#include "uni_random.h"
#include "core_system.h"
#include "core_hash.h"
#include "core_thread.h"
#include "core_security.h"
#include "core_sw_timer.h"
#include "core_time_service.h"
#include "tuya_svc_netmgr.h"
#include "core_workq_service.h"
#include "core_memory.h"
#include "core_mutex.h"
#include "core_network.h"
#include "tuya_ai_client.h"
#include "base_event.h"
#include "tuya_ai_biz.h"
#include "core_semaphore.h"
#include "tuya_ai_mqtt.h"
#include "tuya_ai_private.h"
#include "tuya_cert_manager.h"
#include "core_event_info.h"
#include "core_kv.h"

#define AI_RECONN_TIME_NUM 7
#ifndef AT_PING_TIMEOUT
#define AT_PING_TIMEOUT 6
#endif
#ifndef AI_HEARTBEAT_INTERVAL
#define AI_HEARTBEAT_INTERVAL 120
#endif

#ifndef AI_CLIENT_STACK_SIZE
#define AI_CLIENT_STACK_SIZE 4096
#endif

#define AI_IDLE_CHECK_TIME  (30 * 60 * 1000) // 30 minutes
#define AI_DOMAIN_CA_KV_KEY "ai_domain_ca_kv"

typedef struct {
    UINT_T min;
    UINT_T max;
} AI_RECONN_TIME_T;

typedef enum {
    AI_STATE_IDLE,
    AI_STATE_SETUP,
    AI_STATE_CONNECT,
    AI_STATE_CLIENT_HELLO,
    AI_STATE_AUTH_REQ,
    AI_STATE_AUTH_RESP,
    AI_STATE_RUNNING,
} AI_CLIENT_STATE_E;

typedef struct {
    UINT_T               reconn_cnt;
    AI_RECONN_TIME_T     reconn[AI_RECONN_TIME_NUM];
    TIMER_ID             tid;
    AI_CLIENT_STATE_E    state;
    UINT_T               heartbeat_interval;
    DELAYED_WORK_HANDLE  alive_work;
    TIMER_ID             alive_timeout_timer;
    BYTE_T               heartbeat_lost_cnt;
    AI_BASIC_DATA_HANDLE cb;
    MUTEX_HANDLE         read_mutex;
    tuya_transporter_t   active_read;
    BOOL_T               stopping;
    UINT_T               read_retries;
    TIME_T               start_time;
    BOOL_T               idle_check_enable;
    TIMER_ID             idle_check_timer;
    BOOL_T               recv_biz_pkt;
    AI_SECURITY_CFG_T    security_cfg;
} AI_BASIC_CLIENT_T;

STATIC AI_BASIC_CLIENT_T *ai_basic_client = NULL;

/* Only the client worker reads and replaces the transport. Publish it for
 * the duration of a read so shutdown cannot race a reconnect or fd reuse. */
INT_T ai_client_read(tuya_transporter_t transport, UCHAR_T *buf, INT_T len, INT_T timeout_ms)
{
    AI_BASIC_CLIENT_T *client = ai_basic_client;
    if (!client) {
        return tuya_transporter_read(transport, buf, len, timeout_ms);
    }
    core_mutex_lock(client->read_mutex);
    if (client->stopping) {
        core_mutex_unlock(client->read_mutex);
        return OPRT_RESOURCE_NOT_READY;
    }
    client->active_read = transport;
    core_mutex_unlock(client->read_mutex);

    INT_T ret = tuya_transporter_read(transport, buf, len, timeout_ms);

    core_mutex_lock(client->read_mutex);
    client->active_read = NULL;
    if (client->stopping) {
        ret = OPRT_RESOURCE_NOT_READY;
    }
    core_mutex_unlock(client->read_mutex);
    return ret;
}

BOOL_T ai_client_is_stopping(VOID)
{
    AI_BASIC_CLIENT_T *client = ai_basic_client;
    if (!client) {
        return FALSE;
    }
    core_mutex_lock(client->read_mutex);
    BOOL_T stopping = client->stopping;
    core_mutex_unlock(client->read_mutex);
    return stopping;
}

STATIC VOID __ai_client_stop_read(AI_BASIC_CLIENT_T *client)
{
    core_mutex_lock(client->read_mutex);
    client->stopping = TRUE;
    if (client->active_read) {
        INT_T fd = -1;
        if (tuya_transporter_ctrl(client->active_read, TUYA_TRANSPORTER_GET_TCP_SOCKET, &fd) == OPRT_OK && fd >= 0) {
            /* Shut down receive only. The normal teardown still owns close. */
            if (core_net_shutdown(fd, 0) != OPRT_OK) {
                PR_WARN("failed to wake AI client read");
            }
        }
    }
    core_mutex_unlock(client->read_mutex);
}

STATIC UINT_T __ai_get_random_value(UINT_T min, UINT_T max)
{
    return min + uni_random() % (max - min + 1);
}

STATIC VOID tuya_ai_client_stop_ping(VOID);

STATIC VOID __ai_client_set_state(AI_CLIENT_STATE_E state)
{
    PR_NOTICE("***** ai client state %d -> %d *****", ai_basic_client->state, state);
    ai_basic_client->state = state;
}

STATIC OPERATE_RET __ai_connect()
{
    OPERATE_RET rt = OPRT_OK;
    rt             = tuya_ai_basic_connect(tuya_ai_mq_ser_cfg_get());
    if (OPRT_OK != rt) {
        PR_ERR("connect failed, rt:%d", rt);
        return rt;
    }
    ai_basic_client->reconn_cnt = 0;
    __ai_client_set_state(AI_STATE_CLIENT_HELLO);
    return rt;
}

STATIC OPERATE_RET __ai_client_hello()
{
    OPERATE_RET rt = OPRT_OK;
    rt             = tuya_ai_basic_client_hello(tuya_ai_mq_ser_cfg_get(), &ai_basic_client->security_cfg);
    if (OPRT_OK != rt) {
        PR_ERR("send client hello failed, rt:%d", rt);
        return rt;
    }
    __ai_client_set_state(AI_STATE_AUTH_REQ);
#if defined(AI_VERSION) && (0x02 == AI_VERSION)
    __ai_client_set_state(AI_STATE_AUTH_RESP);
#endif
    return rt;
}

STATIC OPERATE_RET __ai_auth_req(VOID)
{
    OPERATE_RET rt = OPRT_OK;
    rt             = tuya_ai_basic_auth_req(tuya_ai_mq_ser_cfg_get());
    if (OPRT_OK != rt) {
        PR_ERR("send auth req failed, rt:%d", rt);
        return rt;
    }
    __ai_client_set_state(AI_STATE_AUTH_RESP);
    return rt;
}

STATIC OPERATE_RET __ai_auth_resp(VOID)
{
    OPERATE_RET rt = OPRT_OK;
    rt             = tuya_ai_auth_resp();
    if (OPRT_OK != rt) {
        return rt;
    }
    ai_basic_client->heartbeat_lost_cnt = 0;
    tuya_ai_client_start_ping();
    ai_basic_client->start_time = core_time_get_posix();
    ai_basic_client->recv_biz_pkt = FALSE;
    ai_basic_client->idle_check_enable = FALSE;
    core_sw_timer_start(ai_basic_client->idle_check_timer, AI_IDLE_CHECK_TIME, CORE_TIMER_ONCE);
    __ai_client_set_state(AI_STATE_RUNNING);
    ty_publish_event(EVENT_AI_CLIENT_RUN, NULL);
    return rt;
}

STATIC VOID __ai_conn_refresh(TIMER_ID timerID, PVOID_T pTimerArg)
{
    tuya_ai_basic_refresh_req();
    return;
}

STATIC OPERATE_RET __ai_conn_close(VOID)
{
    OPERATE_RET rt = OPRT_OK;
    ty_publish_event(EVENT_AI_CLIENT_CLOSE, NULL);
    tuya_ai_client_stop_ping();
    tuya_ai_basic_conn_close(AI_CODE_CLOSE_BY_CLIENT);
    __ai_client_set_state(AI_STATE_IDLE);
    return rt;
}

STATIC UINT_T __ai_client_handle_err(OPERATE_RET rt)
{
    if (ai_basic_client->state == AI_STATE_SETUP) {
        UINT_T sleep_random = 0;
        UINT_T size = AI_RECONN_TIME_NUM - 1;
        sleep_random = __ai_get_random_value(ai_basic_client->reconn[ai_basic_client->reconn_cnt].min, ai_basic_client->reconn[ai_basic_client->reconn_cnt].max);
        PR_NOTICE("connect to cloud failed, sleep %d s", sleep_random);
        if (ai_basic_client->reconn_cnt >= size) {
            ai_basic_client->reconn_cnt = size;
        } else {
            ai_basic_client->reconn_cnt++;
        }
        return sleep_random * 1000;
    } else if ((ai_basic_client->state == AI_STATE_CONNECT) || (ai_basic_client->state == AI_STATE_CLIENT_HELLO) ||
               (ai_basic_client->state == AI_STATE_AUTH_REQ) || (ai_basic_client->state == AI_STATE_AUTH_RESP)) {
        __ai_client_set_state(AI_STATE_SETUP);
    } else if (ai_basic_client->state == AI_STATE_RUNNING) {
        PR_NOTICE("ai client running error %d, reconnect %d", rt, core_net_get_errno());
        __ai_conn_close();
        return 0;
    }
    return 1000;
}

STATIC VOID __ai_stop_alive_time()
{
    ai_basic_client->heartbeat_lost_cnt = 0;
    core_sw_timer_stop(ai_basic_client->alive_timeout_timer);
    return;
}

STATIC VOID __ai_start_expire_tid()
{
    UINT64_T expire  = tuya_ai_mq_ser_cfg_get()->expire;
    UINT64_T current = core_time_get_posix();
    if (expire <= current) {
        PR_ERR("expire time is invalid, expire:%llu, current:%llu", expire, current);
        return;
    }
    core_sw_timer_stop(ai_basic_client->tid);
    core_sw_timer_start(ai_basic_client->tid, (expire - current - 10) * 1000, CORE_TIMER_ONCE); // 10s before expire
    PR_NOTICE("connect refresh success,expire:%llu current:%llu next %d s", expire, current, expire - current - 10);
}

STATIC VOID __ai_handle_refresh_resp(CHAR_T *data, UINT_T len)
{
    OPERATE_RET        rt     = OPRT_OK;
    AI_PAYLOAD_HEAD_T *packet = (AI_PAYLOAD_HEAD_T *)data;
    if (packet->attribute_flag != AI_HAS_ATTR) {
        PR_ERR("refresh resp packet has no attribute");
        return;
    }

    UINT_T attr_len = 0;
    memcpy(&attr_len, data + SIZEOF(AI_PAYLOAD_HEAD_T), SIZEOF(attr_len));
    attr_len      = UNI_NTOHL(attr_len);
    UINT_T offset = SIZEOF(AI_PAYLOAD_HEAD_T) + SIZEOF(attr_len);
    rt            = tuya_ai_refresh_resp(data + offset, attr_len, &(tuya_ai_mq_ser_cfg_get()->expire));
    if (OPRT_OK != rt) {
        PR_ERR("refresh resp failed, rt:%d", rt);
        return;
    }

    __ai_start_expire_tid();
    return;
}

STATIC VOID __ai_handle_conn_close(CHAR_T *data, UINT_T len)
{
    PR_NOTICE("recv conn close by server");
    AI_PAYLOAD_HEAD_T *packet = (AI_PAYLOAD_HEAD_T *)data;
    if (packet->attribute_flag == AI_HAS_ATTR) {
        UINT_T attr_len = 0;
        UINT_T offset   = SIZEOF(AI_PAYLOAD_HEAD_T) + SIZEOF(attr_len);
        if (offset <= len) {
            memcpy(&attr_len, data + SIZEOF(AI_PAYLOAD_HEAD_T), SIZEOF(attr_len));
            attr_len = UNI_NTOHL(attr_len);
            if (attr_len <= len - offset) {
                tuya_ai_parse_conn_close(data + offset, attr_len);
            }
        }
    }
    tuya_ai_client_stop_ping();
    ty_publish_event(EVENT_AI_CLIENT_CLOSE, NULL);
    __ai_client_set_state(AI_STATE_IDLE);
    return;
}

STATIC VOID __ai_handle_pong(CHAR_T *data, UINT_T len)
{
    tuya_ai_pong(data, len);
    tuya_ai_client_start_ping();
    PR_NOTICE("ai pong");
}

STATIC VOID __ai_delay_dis_req(VOID)
{
    PR_NOTICE("recv delay disconnect pkt");
    if (ai_basic_client) {
        if (!ai_basic_client->idle_check_enable) {
            ai_basic_client->idle_check_enable = TRUE;
            ai_basic_client->recv_biz_pkt = FALSE;
            core_sw_timer_start(ai_basic_client->idle_check_timer, AI_IDLE_CHECK_TIME, CORE_TIMER_ONCE);
        } else {
            PR_NOTICE("ai already in idle check mode");
        }
    }
}

STATIC VOID __ai_idle_check(TIMER_ID timer_id, VOID_T *data)
{
#if defined(AI_VERSION) && (0x02 == AI_VERSION)
    if (ai_basic_client == NULL) {
        PR_ERR("ai client is null");
        return;
    }
    TIME_T now_time = core_time_get_posix();
    PR_NOTICE("ai idle check, enable:%d, recv pkt:%d", ai_basic_client->idle_check_enable, ai_basic_client->recv_biz_pkt);
    PR_NOTICE("ai client start time %d, now %d", ai_basic_client->start_time, now_time);
    if (ai_basic_client->idle_check_enable) {
        if (!ai_basic_client->recv_biz_pkt) {
            __ai_conn_close();
            return;
        } else {
            ai_basic_client->recv_biz_pkt = FALSE;
        }
    } else {
        UINT_T random_value = uni_random_range(6);
        UINT_T continue_run_time = (12 + random_value) * 60 * 60;
        if ((now_time - ai_basic_client->start_time) > continue_run_time) {
            PR_NOTICE("ai continue run large than %d hours, start idle check", continue_run_time);
            ai_basic_client->idle_check_enable = TRUE;
            ai_basic_client->recv_biz_pkt = FALSE;
        }
    }
    core_sw_timer_start(ai_basic_client->idle_check_timer, AI_IDLE_CHECK_TIME, CORE_TIMER_ONCE);
#endif
    return;
}

STATIC OPERATE_RET __ai_running(UINT_T *delay_ms)
{
    OPERATE_RET   rt     = OPRT_OK;
    CHAR_T       *de_buf = NULL;
    UINT_T        de_len = 0;
    AI_FRAG_FLAG  frag   = AI_PACKET_NO_FRAG;

    rt = tuya_ai_basic_pkt_read(&de_buf, &de_len, &frag);
    if (OPRT_RESOURCE_NOT_READY == rt) {
        return OPRT_OK;
    } else if ((OPRT_OK != rt) || (de_buf == NULL)) {
        if ((rt == -1) && (ai_basic_client->read_retries <= 3)) {
            if (tuya_svc_netmgr_get_status() == NETWORK_STATUS_MQTT) {
                ai_basic_client->read_retries++;
                *delay_ms = 1000;
                return OPRT_OK;
            }
        }
        ai_basic_client->read_retries = 0;
        AI_PROTO_D("recv and parse data failed, rt:%d", rt);
        return rt;
    }
    ai_basic_client->read_retries = 0;
    __ai_stop_alive_time();
    if ((frag == AI_PACKET_NO_FRAG) || (frag == AI_PACKET_FRAG_START)) {
        AI_PACKET_PT pkt_type = tuya_ai_basic_get_pkt_type(de_buf);
        AI_PROTO_D("ai recv data type:%d, %d", pkt_type, de_len);
        if (pkt_type == AI_PT_PONG) {
            __ai_handle_pong(de_buf, de_len);
        } else if (pkt_type == AI_PT_CONN_REFRESH_RESP) {
            __ai_handle_refresh_resp(de_buf, de_len);
        } else if (pkt_type == AI_PT_CONN_CLOSE) {
            __ai_handle_conn_close(de_buf, de_len);
        } else if (pkt_type == AI_PT_DELAY_DISCONNECT) {
            __ai_delay_dis_req();
        } else {
            ai_basic_client->recv_biz_pkt = TRUE;
            if (ai_basic_client->cb) {
                ai_basic_client->cb(de_buf, de_len, frag);
            }
        }
    } else {
        ai_basic_client->recv_biz_pkt = TRUE;
        if (ai_basic_client->cb) {
            ai_basic_client->cb(de_buf, de_len, frag);
        }
    }

    tuya_ai_basic_pkt_free(de_buf);
    return rt;
}

STATIC OPERATE_RET __ai_idle()
{
    if ((tuya_svc_netmgr_get_status() != NETWORK_STATUS_MQTT) ||
        (core_time_check_time_sync() != OPRT_OK)) {
        return OPRT_COM_ERROR;
    }
    __ai_client_set_state(AI_STATE_SETUP);
    return OPRT_OK;
}

STATIC OPERATE_RET __ai_setup()
{
    OPERATE_RET rt = OPRT_OK;
    rt             = tuya_ai_basic_setup();
    if (OPRT_OK != rt) {
        return rt;
    }
    rt = tuya_ai_mq_ser_cfg_req();
    if (OPRT_OK != rt) {
        if (rt == OPRT_SVC_MQTT_GW_MQ_OFFLILNE) {
            __ai_client_set_state(AI_STATE_IDLE);
        }
        return rt;
    }
    __ai_start_expire_tid();
    core_workq_stop_delayed(ai_basic_client->alive_work);
    __ai_client_set_state(AI_STATE_CONNECT);
    return OPRT_OK;
}

STATIC OPERATE_RET __ai_client_reset_evt(VOID *data)
{
    core_kv_del(AI_DOMAIN_CA_KV_KEY);
    return OPRT_OK;
}

STATIC VOID __ai_client_free(VOID)
{
    tuya_ai_biz_deinit();
    tuya_ai_mq_deinit();
    if (ai_basic_client) {
        if (ai_basic_client->tid) {
            core_sw_timer_delete(ai_basic_client->tid);
            ai_basic_client->tid = NULL;
        }
        if (ai_basic_client->alive_timeout_timer) {
            core_sw_timer_delete(ai_basic_client->alive_timeout_timer);
            ai_basic_client->alive_timeout_timer = NULL;
        }
        if (ai_basic_client->idle_check_timer) {
            core_sw_timer_delete(ai_basic_client->idle_check_timer);
            ai_basic_client->idle_check_timer = NULL;
        }
        if (ai_basic_client->alive_work) {
            core_workq_cancel_delayed(ai_basic_client->alive_work);
            ai_basic_client->alive_work = NULL;
        }
        if (ai_basic_client->read_mutex) {
            core_mutex_release(ai_basic_client->read_mutex);
        }
        OS_FREE(ai_basic_client);
        ai_basic_client = NULL;
        PR_NOTICE("ai client deinit");
    }
    ty_unsubscribe_event(EVENT_RESET, "ai_client", __ai_client_reset_evt);
    tuya_ai_basic_disconnect();
    return;
}

VOID tuya_ai_client_deinit(VOID)
{
    if (ai_basic_client) {
        __ai_client_stop_read(ai_basic_client);
        ai_worker_stop(AI_WORKER_CLIENT);
        ai_worker_stop(AI_WORKER_BIZ);
        __ai_client_set_state(AI_STATE_IDLE);
        ty_publish_event(EVENT_AI_CLIENT_CLOSE, NULL);
        __ai_client_free();
    }
}

STATIC VOID __ai_client_thread_cb(PVOID_T args)
{
    OPERATE_RET rt = OPRT_OK;
    UINT_T delay_ms = 0;
    while (!ai_worker_wait_stop(AI_WORKER_CLIENT, delay_ms)) {
        delay_ms = 0;
        switch (ai_basic_client->state) {
        case AI_STATE_IDLE:
            rt = __ai_idle();
            break;
        case AI_STATE_SETUP:
            rt = __ai_setup();
            break;
        case AI_STATE_CONNECT:
            rt = __ai_connect();
            break;
        case AI_STATE_CLIENT_HELLO:
            rt = __ai_client_hello();
            break;
        case AI_STATE_AUTH_REQ:
            rt = __ai_auth_req();
            break;
        case AI_STATE_AUTH_RESP:
            rt = __ai_auth_resp();
            break;
        case AI_STATE_RUNNING:
            rt = __ai_running(&delay_ms);
            break;
        default:
            break;
        }
        if (ai_client_is_stopping()) {
            break;
        }
        if (OPRT_OK != rt) {
            delay_ms = __ai_client_handle_err(rt);
        }
    }

    PR_NOTICE("ai client thread exit");
}

STATIC OPERATE_RET __ai_client_create_task(VOID)
{
    OPERATE_RET  rt         = OPRT_OK;
    THREAD_CFG_T thrd_param = {0};
    thrd_param.priority     = THREAD_PRIO_1;
    thrd_param.thrdname     = "ai_client";
    thrd_param.stackDepth   = AI_CLIENT_STACK_SIZE;

    rt = ai_worker_start(AI_WORKER_CLIENT, __ai_client_thread_cb, &thrd_param);
    if (OPRT_OK != rt) {
        PR_ERR("ai client thread create err, rt:%d", rt);
    }
    return rt;
}

STATIC VOID __ai_ping(VOID *data)
{
    OPERATE_RET rt = OPRT_OK;
    core_sw_timer_start(ai_basic_client->alive_timeout_timer, AT_PING_TIMEOUT * 1000, CORE_TIMER_ONCE);
    rt = tuya_ai_basic_ping();
    if (OPRT_OK != rt) {
        PR_ERR("send ping to cloud failed, rt:%d", rt);
    }
}

STATIC VOID __ai_alive_timeout(TIMER_ID timer_id, VOID_T *data)
{
    PR_ERR("alive timeout");
    ai_basic_client->heartbeat_lost_cnt++;
    if (ai_basic_client->heartbeat_lost_cnt >= 3) {
        PR_ERR("ping lost >= 3, close tcp connection");
        __ai_conn_close();
    } else {
        AI_PROTO_D("start ping, %p", ai_basic_client->alive_work);
        core_workq_start_delayed(ai_basic_client->alive_work, 10, LOOP_ONCE);
        AI_PROTO_D("start ping success");
    }
}

VOID tuya_ai_client_reg_cb(AI_BASIC_DATA_HANDLE cb)
{
    if (ai_basic_client) {
        ai_basic_client->cb = cb;
        AI_PROTO_D("register ai client cb success");
    }
}

BOOL_T tuya_ai_client_is_ready(VOID)
{
    return ai_basic_client && ai_basic_client->state == AI_STATE_RUNNING;
}

STATIC VOID tuya_ai_client_stop_ping(VOID)
{
    if (ai_basic_client) {
        core_workq_stop_delayed(ai_basic_client->alive_work);
        __ai_stop_alive_time();
    }
    AI_PROTO_D("ai stop ping");
}

VOID tuya_ai_client_start_ping(VOID)
{
    core_workq_start_delayed(ai_basic_client->alive_work, (ai_basic_client->heartbeat_interval * 1000), LOOP_ONCE);
}

STATIC OPERATE_RET __ai_client_save_ca(CHAR_T *url, UCHAR_T *ca, UINT_T len)
{
    OPERATE_RET           rt      = OPRT_OK;
    AI_SERVER_CFG_INFO_T *ser_cfg = tuya_ai_mq_ser_cfg_get();
    if (NULL == ser_cfg) {
        return rt;
    }
    UINT_T idx = 0;
    for (idx = 0; idx < ser_cfg->domain_num; idx++) {
        if (strncmp(url, ser_cfg->domains[idx], strlen(url)) == 0) {
            PR_DEBUG("save url[%d] %s ca to kv", idx, url);
            rt = core_kv_set(AI_DOMAIN_CA_KV_KEY, ca, len);
            return rt;
        }
    }
    return rt;
}

STATIC BOOL_T __ai_client_restore_ca(VOID *p_ctx, CHAR_T *url)
{
    OPERATE_RET           rt      = OPRT_OK;
    AI_SERVER_CFG_INFO_T *ser_cfg = tuya_ai_mq_ser_cfg_get();
    if (NULL == ser_cfg) {
        return FALSE;
    }

    UINT_T  len = 0, idx = 0;
    size_t  ca_len = 0;
    BYTE_T *buffer = 0;
    for (idx = 0; idx < ser_cfg->domain_num; idx++) {
        if (strncmp(url, ser_cfg->domains[idx], strlen(url)) == 0) {
            /* core_kv_get() writes a size_t, which is wider than UINT_T on
             * LP64. Hand it a real size_t and narrow afterwards, otherwise it
             * overwrites the neighbouring stack slots. */
            rt = core_kv_get(AI_DOMAIN_CA_KV_KEY, &buffer, &ca_len);
            if (rt == OPRT_OK) {
                /* tuya_tls_register_x509_crt_der() takes a uint32_t length */
                if (ca_len > (size_t)0xFFFFFFFFu) {
                    PR_ERR("ca too large: %u", (unsigned)ca_len);
                    core_free(buffer);
                    return FALSE;
                }
                len = (UINT_T)ca_len;
                rt  = tuya_tls_register_x509_crt_der(p_ctx, buffer, len);
                PR_DEBUG("load url %s ca to tls %d", url, rt);
                core_free(buffer);
                return TRUE;
            }
        }
    }
    return FALSE;
}

OPERATE_RET tuya_ai_client_init(AI_MQTT_RECV_CB cb, AI_SECURITY_CFG_T *security_cfg)
{
    OPERATE_RET rt = OPRT_OK;
    if (ai_basic_client) {
        return OPRT_OK;
    }
    ai_basic_client = OS_MALLOC(SIZEOF(AI_BASIC_CLIENT_T));
    TUYA_CHECK_NULL_RETURN(ai_basic_client, OPRT_MALLOC_FAILED);

    memset(ai_basic_client, 0, SIZEOF(AI_BASIC_CLIENT_T));
    ai_basic_client->heartbeat_interval = AI_HEARTBEAT_INTERVAL;
    AI_RECONN_TIME_T reconn[AI_RECONN_TIME_NUM] = {
        {5, 10}, {10, 20}, {20, 40}, {40, 80}, {80, 160}, {160, 320}, {320, 640}
    };
    memcpy(ai_basic_client->reconn, reconn, SIZEOF(reconn));
    memcpy(&ai_basic_client->security_cfg, security_cfg, SIZEOF(AI_SECURITY_CFG_T));
    TUYA_CALL_ERR_GOTO(core_mutex_create_init(&ai_basic_client->read_mutex), EXIT);
    TUYA_CALL_ERR_GOTO(tuya_ai_mq_init(cb), EXIT);
    TUYA_CALL_ERR_GOTO(tuya_ai_biz_init(), EXIT);
    TUYA_CALL_ERR_GOTO(core_sw_timer_create(__ai_conn_refresh, NULL, &ai_basic_client->tid), EXIT);
    TUYA_CALL_ERR_GOTO(core_sw_timer_create(__ai_alive_timeout, NULL, &ai_basic_client->alive_timeout_timer), EXIT);
    TUYA_CALL_ERR_GOTO(core_sw_timer_create(__ai_idle_check, NULL, &ai_basic_client->idle_check_timer), EXIT);
    TUYA_CALL_ERR_GOTO(core_workq_init_delayed(WORKQ_HIGHTPRI, __ai_ping, NULL, &ai_basic_client->alive_work), EXIT);
    tuya_cert_manager_reg(__ai_client_save_ca, __ai_client_restore_ca);
    ty_subscribe_event(EVENT_RESET, "ai_client", __ai_client_reset_evt, SUBSCRIBE_TYPE_ONETIME);
    TUYA_CALL_ERR_GOTO(__ai_client_create_task(), EXIT);
    PR_NOTICE("ai client init success, version:%d", AI_VERSION);
    return rt;

EXIT:
    PR_ERR("ai client init failed");
    __ai_client_free();
    return OPRT_COM_ERROR;
}
