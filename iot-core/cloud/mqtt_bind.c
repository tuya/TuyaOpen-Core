/**
 * @file mqtt_bind.c
 * @brief Implementation of MQTT binding process for Tuya devices.
 *
 * This file contains the implementation of the MQTT binding process, which
 * includes initializing the MQTT service, connecting to the Tuya MQTT broker,
 * and handling the various states of the MQTT binding lifecycle. It utilizes
 * the Tuya IoT SDK to facilitate secure and reliable communication between the
 * device and the Tuya cloud platform.
 *
 * The binding process is crucial for devices to establish a secure MQTT
 * connection with the Tuya cloud, enabling them to send and receive messages
 * for device control, status updates, and other IoT functionalities.
 *
 * @copyright Copyright (c) 2021-2024 Tuya Inc. All Rights Reserved.
 *
 */

#include "tuya_config_defaults.h"
#include "tuya_error_code.h"

#include "tuya_iot.h"
#include "tuya_endpoint.h"
#include "mqtt_service.h"
#include "mqtt_bind.h"
#include "cJSON.h"
#include "core_system.h"

typedef enum {
    STATE_MQTT_BIND_INIT,
    STATE_MQTT_BIND_START,
    STATE_MQTT_BIND_CONNECT,
    STATE_MQTT_BIND_COMPLETE,
    STATE_MQTT_BIND_TIMEOUT,
    STATE_MQTT_BIND_FAILED,
    STATE_MQTT_BIND_EXIT,
    STATE_MQTT_BIND_CONNECTED_WAIT,
    STATE_MQTT_BIND_TOKEN_WAIT,
} mqbind_state_t;

#define MQTT_BIND_AUTH_BACKOFF_MIN_MS (5000U)
#define MQTT_BIND_AUTH_BACKOFF_MAX_MS (60000U)
#define MQTT_BIND_SLEEP_SLICE_MS      (200U)

typedef struct {
    tuya_iot_config_t *config;
    tuya_endpoint_t endpoint;
    tuya_binding_info_t pending_binding;
    mqbind_state_t state;
    THREAD_HANDLE thread;
    uint32_t gen;
    uint32_t auth_fail_backoff_ms;
    uint32_t init_fail_backoff_ms;
    bool mqctx_inited;
    bool has_pending_binding;
    bool local_cancel;
    bool thread_started;
    bool network_check_warned;
} mqtt_bind_t;

enum {
    MQBIND_STATE_IDLE = 0,
    MQBIND_STATE_RUNNING = 1,
    MQBIND_STATE_EXITING = 2,
};

/* Static MQTT context owned exclusively by the active mqtt_bind worker while
 * s_mqbind_state != MQBIND_STATE_IDLE. Keeping it in static storage and gating
 * external abort calls behind s_mqctx_ready allows event callbacks and
 * mqtt_bind_stop() to call tuya_mqtt_abort_wait() without UAF or TSan race. */
static tuya_mqtt_context_t s_mqctx;
static uint32_t s_session_gen = 0;
static uint32_t s_cancel_gen = 0;
static int s_mqbind_state = MQBIND_STATE_IDLE;
static int s_mqctx_ready = 0;

static void mqtt_bind_abort_mqctx_if_ready(void)
{
    if (__atomic_load_n(&s_mqctx_ready, __ATOMIC_ACQUIRE) != 0) {
        tuya_mqtt_abort_wait(&s_mqctx);
    }
}

static void mqtt_bind_cancel_active(void)
{
    uint32_t cur = __atomic_load_n(&s_session_gen, __ATOMIC_ACQUIRE);
    uint32_t prev = __atomic_load_n(&s_cancel_gen, __ATOMIC_ACQUIRE);
    while (prev < cur) {
        if (__atomic_compare_exchange_n(&s_cancel_gen, &prev, cur, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    mqtt_bind_abort_mqctx_if_ready();
}

static bool mqtt_bind_is_externally_canceled(const mqtt_bind_t *mqbind)
{
    uint32_t cancel_gen = __atomic_load_n(&s_cancel_gen, __ATOMIC_ACQUIRE);
    return (cancel_gen >= mqbind->gen);
}

static bool mqtt_bind_is_canceled(const mqtt_bind_t *mqbind)
{
    if (mqbind->local_cancel) {
        return true;
    }
    return mqtt_bind_is_externally_canceled(mqbind);
}

static uint32_t mqtt_bind_next_backoff(uint32_t current_ms)
{
    if (current_ms == 0U) {
        return MQTT_BIND_AUTH_BACKOFF_MIN_MS;
    }
    if (current_ms >= MQTT_BIND_AUTH_BACKOFF_MAX_MS) {
        return MQTT_BIND_AUTH_BACKOFF_MAX_MS;
    }
    uint32_t next = current_ms * 2U;
    return (next > MQTT_BIND_AUTH_BACKOFF_MAX_MS) ? MQTT_BIND_AUTH_BACKOFF_MAX_MS : next;
}

static void mqtt_bind_sleep_interruptible(mqtt_bind_t *mqbind, uint32_t delay_ms)
{
    uint32_t remaining = delay_ms;
    while (remaining > 0 && !mqtt_bind_is_canceled(mqbind)) {
        uint32_t slice = (remaining > MQTT_BIND_SLEEP_SLICE_MS) ? MQTT_BIND_SLEEP_SLICE_MS : remaining;
        core_system_sleep(slice);
        remaining -= slice;
    }
}

static void mqtt_bind_endpoint_free(tuya_endpoint_t *endpoint)
{
    if (endpoint->cert != NULL) {
        core_free(endpoint->cert);
        endpoint->cert = NULL;
        endpoint->cert_len = 0;
    }
}

static OPERATE_RET __mqbind_reset_event_cb(void *data)
{
    (void)data;
    PR_DEBUG("__mqbind_reset_event_cb");
    mqtt_bind_cancel_active();
    return OPRT_OK;
}

static OPERATE_RET __mqbind_link_activete_cb(void *data)
{
    (void)data;
    PR_DEBUG("__mqbind_link_activete_cb");
    mqtt_bind_cancel_active();
    return OPRT_OK;
}

static void mqtt_bind_activate_token_on(tuya_protocol_event_t *ev)
{
    cJSON *data = (cJSON *)(ev->data);
    mqtt_bind_t *mqbind = (mqtt_bind_t *)(ev->user_data);

    if (mqbind == NULL || mqtt_bind_is_canceled(mqbind) || mqbind->has_pending_binding) {
        return;
    }

    cJSON *token_item = cJSON_GetObjectItem(data, "token");
    cJSON *region_item = cJSON_GetObjectItem(data, "region");
    cJSON *env_item = cJSON_GetObjectItem(data, "env");

    if (!cJSON_IsString(token_item) || !cJSON_IsString(region_item)) {
        PR_ERR("not found token or region");
        return;
    }

    /* get token from cJSON object */
    char *token = token_item->valuestring;
    char *region = region_item->valuestring;
    char *regist_key = "pro"; // online env default

    if (cJSON_IsString(env_item)) {
        regist_key = env_item->valuestring;
    }

    if (strlen(token) > MAX_LENGTH_TOKEN) {
        PR_ERR("token length error");
        return;
    }

    if (strlen(region) > MAX_LENGTH_REGION) {
        PR_ERR("region length error");
        return;
    }

    if (strlen(regist_key) > MAX_LENGTH_REGIST) {
        PR_ERR("regist_key length error");
        return;
    }

    /* Defer EVENT_LINK_ACTIVATE publication until after tuya_mqtt_loop()
     * unwinds (releasing s_mqtt_lock) and the direct MQTT session is torn
     * down, preventing lock-order inversion and concurrent endpoint access. */
    memset(&mqbind->pending_binding, 0, sizeof(mqbind->pending_binding));
    strncpy(mqbind->pending_binding.token, token, sizeof(mqbind->pending_binding.token) - 1);
    mqbind->pending_binding.token[sizeof(mqbind->pending_binding.token) - 1] = '\0';
    strncpy(mqbind->pending_binding.region, region, sizeof(mqbind->pending_binding.region) - 1);
    mqbind->pending_binding.region[sizeof(mqbind->pending_binding.region) - 1] = '\0';
    strncpy(mqbind->pending_binding.regist_key, regist_key, sizeof(mqbind->pending_binding.regist_key) - 1);
    mqbind->pending_binding.regist_key[sizeof(mqbind->pending_binding.regist_key) - 1] = '\0';

    mqbind->has_pending_binding = true;
    mqbind->local_cancel = true;
}

static bool mqtt_bind_network_ready(mqtt_bind_t *mqbind)
{
    if (mqbind->config == NULL || mqbind->config->network_check == NULL) {
        if (!mqbind->network_check_warned) {
            PR_WARN("mqtt_bind: network_check callback is NULL, waiting...");
            mqbind->network_check_warned = true;
        }
        return false;
    }
    return mqbind->config->network_check();
}

/**
 * @brief This function is a thread function that retrieves the MQTT bind token.
 *
 * @param args Pointer to the arguments passed to the thread.
 */
static void mqtt_bind_token_get_thread(void *args)
{
    int rt = OPRT_OK;

    mqtt_bind_t *mqbind = (mqtt_bind_t *)args;

    mqbind->state = STATE_MQTT_BIND_INIT;

    while (mqbind->state != STATE_MQTT_BIND_EXIT) {
        tuya_iot_client_t *iot_client = tuya_iot_client_get();
        if (iot_client != NULL && tuya_iot_activated(iot_client)) {
            mqbind->local_cancel = true;
        }

        if (mqtt_bind_is_canceled(mqbind) && mqbind->state != STATE_MQTT_BIND_COMPLETE) {
            mqbind->state = STATE_MQTT_BIND_COMPLETE;
        }

        switch (mqbind->state) {

        case STATE_MQTT_BIND_INIT:
            if (mqtt_bind_network_ready(mqbind)) {
                mqbind->state = STATE_MQTT_BIND_START;
            } else {
                core_system_sleep(MQTT_BIND_SLEEP_SLICE_MS);
            }
            break;

        case STATE_MQTT_BIND_START: {
            if (!mqtt_bind_network_ready(mqbind)) {
                mqbind->state = STATE_MQTT_BIND_INIT;
                break;
            }
            /* Resolve auto-region domain into our private endpoint copy so
             * main-thread tuya_endpoint_update() can never race with us. */
            if (OPRT_OK != tuya_endpoint_auto_region_get(&mqbind->endpoint)) {
                mqtt_bind_sleep_interruptible(mqbind, 1000);
                break;
            }
            if (mqtt_bind_is_canceled(mqbind)) {
                mqbind->state = STATE_MQTT_BIND_COMPLETE;
                break;
            }
            /* mqtt init */
            rt = tuya_mqtt_init(&s_mqctx, &(const tuya_mqtt_config_t){
                                              .cacert = mqbind->endpoint.cert,
                                              .cacert_len = mqbind->endpoint.cert_len,
                                              .host = mqbind->endpoint.mqtt.host,
                                              .port = mqbind->endpoint.mqtt.port,
                                              .uuid = mqbind->config->uuid,
                                              .authkey = mqbind->config->authkey,
                                              .timeout = MQTT_BIND_TIMEOUT_MS_DEFAULT,
                                          });
            if (OPRT_OK != rt) {
                mqbind->init_fail_backoff_ms = mqtt_bind_next_backoff(mqbind->init_fail_backoff_ms);
                PR_ERR("tuya mqtt init error:%d, retry in %u ms", rt, (unsigned int)mqbind->init_fail_backoff_ms);
                mqtt_bind_endpoint_free(&mqbind->endpoint);
                mqtt_bind_sleep_interruptible(mqbind, mqbind->init_fail_backoff_ms);
                break;
            }
            mqbind->mqctx_inited = true;
            mqbind->init_fail_backoff_ms = 0;

            /* register token callback */
            rt = tuya_mqtt_protocol_register(&s_mqctx, PRO_MQ_ACTIVE_TOKEN_ON, mqtt_bind_activate_token_on, mqbind);
            if (OPRT_OK != rt) {
                PR_ERR("tuya mqtt protocol register error:%d", rt);
                tuya_mqtt_destory(&s_mqctx);
                mqbind->mqctx_inited = false;
                mqtt_bind_endpoint_free(&mqbind->endpoint);
                mqtt_bind_sleep_interruptible(mqbind, 1000);
                break;
            }
            __atomic_store_n(&s_mqctx_ready, 1, __ATOMIC_RELEASE);
            mqbind->state = STATE_MQTT_BIND_CONNECT;
            break;
        }

        case STATE_MQTT_BIND_CONNECT:
            if (!mqtt_bind_network_ready(mqbind)) {
                mqtt_bind_sleep_interruptible(mqbind, MQTT_BIND_SLEEP_SLICE_MS);
                break;
            }
            if (mqtt_bind_is_canceled(mqbind)) {
                mqbind->state = STATE_MQTT_BIND_COMPLETE;
                break;
            }
            rt = tuya_mqtt_start(&s_mqctx);
            if (OPRT_AUTHENTICATION_FAIL == rt) {
                mqbind->auth_fail_backoff_ms = mqtt_bind_next_backoff(mqbind->auth_fail_backoff_ms);
                PR_ERR("Direct MQTT auth failed (%d): check license and ensure Device Direct Cloud is enabled on "
                       "Tuya platform; retry in %u ms",
                       rt, (unsigned int)mqbind->auth_fail_backoff_ms);
                mqtt_bind_sleep_interruptible(mqbind, mqbind->auth_fail_backoff_ms);
                break;
            }
            if (OPRT_OK != rt) {
                PR_ERR("tuya mqtt connect fail:%d, retry..", rt);
                /* tuya_mqtt_start() already applies backoff on non-auth errors. */
                break;
            }
            mqbind->auth_fail_backoff_ms = 0;
            mqbind->state = STATE_MQTT_BIND_CONNECTED_WAIT;
            break;

        case STATE_MQTT_BIND_CONNECTED_WAIT:
            if (tuya_mqtt_connected(&s_mqctx)) {
                tuya_iot_client_t *client = tuya_iot_client_get();
                if (client != NULL && !mqtt_bind_is_canceled(mqbind) && !tuya_iot_activated(client)) {
                    client->event.id = TUYA_EVENT_DIRECT_MQTT_CONNECTED;
                    client->event.type = TUYA_DATE_TYPE_UNDEFINED;
                    tuya_iot_dispatch_event(client);
                }

                PR_INFO("MQTT direct connected!");
                PR_INFO("Waiting for activation token from Tuya cloud (auto-active or QR scan)...");
                mqbind->state = STATE_MQTT_BIND_TOKEN_WAIT;
            } else {
                mqtt_bind_sleep_interruptible(mqbind, MQTT_BIND_SLEEP_SLICE_MS);
                mqbind->state = STATE_MQTT_BIND_CONNECT;
            }
            break;

        case STATE_MQTT_BIND_TOKEN_WAIT:
            /* Do not let tuya_mqtt_loop() perform internal reconnects: on
             * MQTT_STATUS_NOT_AUTHORIZED it returns immediately without
             * backoff, and on network failure it sleeps uninterruptibly. */
            if (!tuya_mqtt_connected(&s_mqctx)) {
                PR_WARN("Direct MQTT disconnected, reconnecting via state machine");
                mqbind->state = STATE_MQTT_BIND_CONNECT;
                break;
            }
            tuya_mqtt_loop(&s_mqctx);
            break;

        case STATE_MQTT_BIND_COMPLETE:
            PR_DEBUG("STATE_MQTT_BIND_COMPLETE");
            if (mqbind->mqctx_inited) {
                __atomic_store_n(&s_mqctx_ready, 0, __ATOMIC_RELEASE);
                tuya_mqtt_stop(&s_mqctx);
                tuya_mqtt_destory(&s_mqctx);
                mqbind->mqctx_inited = false;
            }
            mqtt_bind_endpoint_free(&mqbind->endpoint);
            mqbind->state = STATE_MQTT_BIND_EXIT;
            break;

        default:
            PR_ERR("state error:%d", mqbind->state);
            mqbind->state = STATE_MQTT_BIND_COMPLETE;
            break;
        }
    }

    /* Transition to EXITING before publishing EVENT_LINK_ACTIVATE so a fast
     * re-entry into mqtt_bind_token_get() (e.g. ATOP activation failure ->
     * STATE_RESTART) waits for teardown instead of mistaking us for running. */
    __atomic_store_n(&s_mqbind_state, MQBIND_STATE_EXITING, __ATOMIC_RELEASE);

    core_event_unsubscribe(EVENT_LINK_ACTIVATE, "mqbind", __mqbind_link_activete_cb);
    core_event_unsubscribe(EVENT_RESET, "mqbind", __mqbind_reset_event_cb);

    /* Publish deferred token only if no external cancel (reset / other netcfg)
     * raced ahead of us while we were tearing down. */
    bool should_publish = false;
    tuya_binding_info_t binding;
    uint32_t gen = mqbind->gen;
    if (mqbind->has_pending_binding && !mqtt_bind_is_externally_canceled(mqbind)) {
        tuya_iot_client_t *client = tuya_iot_client_get();
        if (client == NULL || !tuya_iot_activated(client)) {
            binding = mqbind->pending_binding;
            should_publish = true;
        }
    }

    /* Wait until mqtt_bind_token_get() has returned from
     * core_thread_create_and_start() so mqbind->thread and pMgr->thrdID are
     * fully initialized before self-deletion. */
    while (!__atomic_load_n(&mqbind->thread_started, __ATOMIC_ACQUIRE)) {
        core_system_sleep(10);
    }

    THREAD_HANDLE self = mqbind->thread;
    mqbind->thread = NULL;
    core_free(mqbind);

    if (should_publish && __atomic_load_n(&s_cancel_gen, __ATOMIC_ACQUIRE) < gen) {
        core_event_publish(EVENT_LINK_ACTIVATE, &binding);
    }

    __atomic_store_n(&s_mqbind_state, MQBIND_STATE_IDLE, __ATOMIC_RELEASE);

    if (self != NULL) {
        core_thread_delete(self);
    }
}

void mqtt_bind_stop(void)
{
    mqtt_bind_cancel_active();
    while (__atomic_load_n(&s_mqbind_state, __ATOMIC_ACQUIRE) != MQBIND_STATE_IDLE) {
        mqtt_bind_abort_mqctx_if_ready();
        core_system_sleep(50);
    }
}

/**
 * @brief Retrieves the MQTT bind token for the Tuya IoT configuration.
 *
 * This function is used to get the MQTT bind token from the Tuya IoT
 * configuration.
 *
 * @param config Pointer to the Tuya IoT configuration structure.
 * @return OPRT_OK on success, or an error code on failure.
 */
int mqtt_bind_token_get(tuya_iot_config_t *config)
{
    int rt = OPRT_OK;

    if (config == NULL) {
        return OPRT_INVALID_PARM;
    }

    /* Enforce single active session via atomic CAS. If a previous session is
     * exiting or externally canceled, wait for it to reach IDLE; only treat an
     * uncanceled RUNNING session as a duplicate invocation. */
    for (;;) {
        int expected = MQBIND_STATE_IDLE;
        if (__atomic_compare_exchange_n(&s_mqbind_state, &expected, MQBIND_STATE_RUNNING, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            break;
        }
        if (expected == MQBIND_STATE_RUNNING) {
            uint32_t cur_gen = __atomic_load_n(&s_session_gen, __ATOMIC_ACQUIRE);
            uint32_t cancel_gen = __atomic_load_n(&s_cancel_gen, __ATOMIC_ACQUIRE);
            if (cur_gen > 0 && cancel_gen < cur_gen) {
                PR_DEBUG("mqtt_bind already running (gen=%u)", (unsigned int)cur_gen);
                return OPRT_OK;
            }
        }
        core_system_sleep(MQTT_BIND_SLEEP_SLICE_MS);
    }

    mqtt_bind_t *mqbind = core_malloc(sizeof(mqtt_bind_t));
    if (NULL == mqbind) {
        __atomic_store_n(&s_mqbind_state, MQBIND_STATE_IDLE, __ATOMIC_RELEASE);
        return OPRT_MALLOC_FAILED;
    }
    memset(mqbind, 0, sizeof(mqtt_bind_t));

    mqbind->config = config;
    mqbind->gen = __atomic_add_fetch(&s_session_gen, 1, __ATOMIC_ACQ_REL);

    /* Subscribe before spawning the worker so no early EVENT_RESET or
     * EVENT_LINK_ACTIVATE from another channel can be missed. */
    rt = core_event_subscribe(EVENT_RESET, "mqbind", __mqbind_reset_event_cb, SUBSCRIBE_TYPE_NORMAL);
    if (OPRT_OK != rt) {
        core_free(mqbind);
        __atomic_store_n(&s_mqbind_state, MQBIND_STATE_IDLE, __ATOMIC_RELEASE);
        return rt;
    }

    rt = core_event_subscribe(EVENT_LINK_ACTIVATE, "mqbind", __mqbind_link_activete_cb, SUBSCRIBE_TYPE_ONETIME);
    if (OPRT_OK != rt) {
        core_event_unsubscribe(EVENT_RESET, "mqbind", __mqbind_reset_event_cb);
        core_free(mqbind);
        __atomic_store_n(&s_mqbind_state, MQBIND_STATE_IDLE, __ATOMIC_RELEASE);
        return rt;
    }

    THREAD_CFG_T thread_cfg = {.priority = THREAD_PRIO_3, .stackDepth = 4096, .thrdname = "mqtt_bind"};
    rt = core_thread_create_and_start(&mqbind->thread, NULL, NULL, mqtt_bind_token_get_thread, mqbind, &thread_cfg);
    if (OPRT_OK != rt) {
        PR_ERR("mqtt_bind create thread failed %d", rt);
        core_event_unsubscribe(EVENT_LINK_ACTIVATE, "mqbind", __mqbind_link_activete_cb);
        core_event_unsubscribe(EVENT_RESET, "mqbind", __mqbind_reset_event_cb);
        core_free(mqbind);
        __atomic_store_n(&s_mqbind_state, MQBIND_STATE_IDLE, __ATOMIC_RELEASE);
        return rt;
    }

    __atomic_store_n(&mqbind->thread_started, true, __ATOMIC_RELEASE);
    return OPRT_OK;
}
