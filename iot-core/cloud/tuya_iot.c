/**
 * @file tuya_iot.c
 * @brief Tuya IoT client: initialization, the run-state machine, cloud
 * activation, MQTT service callbacks and DP reporting.
 *
 * tuya_iot_init() stores the configuration, creates the token semaphore and
 * the auto-upgrade timer, initializes the TLS layer, the register center,
 * the certificate manager, the endpoint store, the OTA module, the MQTT
 * dispatcher, the device metadata (and the device timer when
 * ENABLE_DEVICE_TIMER is set), and reloads local activation data so an
 * already-activated device can start without rebinding.
 *
 * tuya_iot_yield() advances one state per call: idle, start, local data
 * load, token pending (binding through EVENT_LINK_ACTIVATE), network check,
 * endpoint get/update, activation over ATOP, startup update (version sync
 * and MQTT init), MQTT connect start/connecting/yield, MQTT reconnect,
 * network reconnect, suspend, resume, restart, reset and stop. Events are
 * dispatched through the configured handler.
 *
 * MQTT service callbacks handle DP commands, reset commands, upgrade
 * notifications, DP cache notifications and RTC requests. Activation
 * responses persist the schema and activation record in KV, sync the
 * timestamp, and publish the corresponding events; the activated-data
 * removal path clears the schema, activation record and endpoint data and
 * stops the LAN service and the BLE network-configuration service.
 *
 * The public API also exposes start/stop/reconnect/reset/destroy, token
 * registration, activated-state queries, JSON DP reporting with optional
 * timestamp, notify callback and async mode, synchronized version update and
 * accessors for device ID, local key, secret key and timezone.
 *
 * @copyright Copyright (c) 2021-2025 Tuya Inc. All Rights Reserved.
 *
 */

#include "tuya_config_defaults.h"
#include "tuya_error_code.h"
#include "tuya_iot.h"
#include "lan_sock.h"

#include <stdio.h>

#include "tuya_endpoint.h"
#include "core_kv.h"
#include "core_memory.h"
#include "atop_base.h"
#include "atop_service.h"
#include "mqtt_bind.h"
#include "cJSON.h"
#include "core_sw_timer.h"
#include "core_api.h"
#include "dev_evt.h"
#include "tuya_iot_dp.h"
#include "tuya_device_meta.h"
#if defined(ENABLE_DEVICE_TIMER) && (ENABLE_DEVICE_TIMER == 1)
#include "tuya_device_timer.h"
#endif /* ENABLE_DEVICE_TIMER */
#include "tuya_mqtt_dispatch.h"
#include "tuya_register_center.h"
#include "tuya_tls.h"
#include "tuya_cert_manager.h"
#include "tuya_lan.h"
#if defined(ENABLE_BLUETOOTH) && (ENABLE_BLUETOOTH == 1)
#include "ble_mgr.h"
#include "ble_netcfg.h"
#endif

#define UNBIND_WAIT_NET_SEC (10)

typedef enum {
    STATE_IDLE,
    STATE_START,
    STATE_DATA_LOAD,
    STATE_ENDPOINT_GET,
    STATE_ENDPOINT_UPDATE,
    STATE_TOKEN_PENDING,
    STATE_ACTIVATING,
    STATE_NETWORK_CHECK,
    STATE_NETWORK_RECONNECT,
    STATE_STARTUP_UPDATE,
    STATE_MQTT_CONNECT_START,
    STATE_MQTT_CONNECTING,
    STATE_MQTT_RECONNECT,
    STATE_MQTT_YIELD,
    STATE_RESTART,
    STATE_UNBINDING,
    STATE_RESET,
    STATE_STOP,
    STATE_EXIT,
    STATE_SUSPENDING,
    STATE_SUSPENDED,
    STATE_RESUMING,
} tuya_run_state_t;

typedef enum {
    SERVICES_RUNNING,
    SERVICES_PAUSING, /* A failed dispatch may have paused only some subscribers. */
    SERVICES_PAUSED,
} tuya_iot_service_state_t;

typedef struct {
    tuya_iot_client_t *client;
    MUTEX_HANDLE mutex;
    unsigned int jobs;
    SEM_HANDLE wake;
    bool waiting;
    tuya_iot_service_state_t services;
} tuya_iot_runtime_t;

/* Workers can finish after the client stops, so the mutex and job count
 * live across destroy/init. */
static tuya_iot_runtime_t s_runtime = {
    .client = NULL,
    .mutex = NULL,
    .jobs = 0,
    .wake = NULL,
    .waiting = false,
    .services = SERVICES_RUNNING,
};

/* Like client initialization, first use of the shared runtime is serialized. */
static int runtime_init(void)
{
    if (s_runtime.mutex) {
        return OPRT_OK;
    }
    MUTEX_HANDLE mutex = NULL;
    int rt = core_mutex_create_init(&mutex);
    if (rt == OPRT_OK) {
        s_runtime.mutex = mutex;
    }
    return rt;
}

/* Return a negative error separately from the client's run states. */
static int run_state(const tuya_iot_client_t *client)
{
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    int state = client->state;
    core_mutex_unlock(s_runtime.mutex);
    return state;
}

/* A request from a callback or another thread supersedes the yield step. */
static bool advance_state(tuya_iot_client_t *client, tuya_run_state_t from, tuya_run_state_t to)
{
    if (core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return false;
    }
    bool changed = client->state == from;
    if (changed) {
        client->state = to;
    }
    core_mutex_unlock(s_runtime.mutex);
    return changed;
}

/* Caller holds the state mutex. Standalone services can run without a client. */
static bool suspending_locked(void)
{
    if (!s_runtime.client) {
        return false;
    }
    tuya_run_state_t state = s_runtime.client->state;
    return state == STATE_SUSPENDING || state == STATE_SUSPENDED || state == STATE_RESUMING;
}

bool iot_suspending(void)
{
    if (!s_runtime.mutex || core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return false;
    }
    bool active = suspending_locked();
    core_mutex_unlock(s_runtime.mutex);
    return active;
}

void iot_work_end(void)
{
    if (core_mutex_lock(s_runtime.mutex) == OPRT_OK) {
        s_runtime.jobs--;
        core_mutex_unlock(s_runtime.mutex);
    }
}

bool iot_work_begin(void)
{
    /* Standalone services may submit work before the first client. */
    if (runtime_init() != OPRT_OK || core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return false;
    }
    bool admitted = !suspending_locked();
    if (admitted) {
        s_runtime.jobs++;
    }
    core_mutex_unlock(s_runtime.mutex);
    return admitted;
}

void iot_work_mark_pending(bool *pending)
{
    if (runtime_init() == OPRT_OK && core_mutex_lock(s_runtime.mutex) == OPRT_OK) {
        *pending = true;
        core_mutex_unlock(s_runtime.mutex);
    }
}

bool iot_work_pending(const bool *pending)
{
    if (!s_runtime.mutex || core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return false;
    }
    bool requested = *pending;
    core_mutex_unlock(s_runtime.mutex);
    return requested;
}

bool iot_work_take_pending(bool *pending)
{
    if (!s_runtime.mutex || core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return false;
    }
    bool requested = *pending;
    *pending = false;
    core_mutex_unlock(s_runtime.mutex);
    return requested;
}

static void wake_yield(void)
{
    if (core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return;
    }
    if (s_runtime.waiting) {
        core_semaphore_post(s_runtime.wake);
    }
    core_mutex_unlock(s_runtime.mutex);
}

static int pause_services(tuya_iot_client_t *client, bool pause)
{
    if (pause) {
        s_runtime.services = SERVICES_PAUSING;
        /* MQTT connected will rearm the upgrade check on the new link. */
        if (client->check_upgrade_timer) {
            int ret = core_sw_timer_stop(client->check_upgrade_timer);
            if (ret != OPRT_OK) {
                return ret;
            }
        }
    } else {
#if defined(ENABLE_BLUETOOTH) && (ENABLE_BLUETOOTH == 1)
        /* BLE pauses before MQTT disconnect. A stop/reset callback there
         * can cancel suspension before any service receives the event. */
        int ret = iot_ble_pause(false);
        if (ret != OPRT_OK) {
            return ret;
        }
#endif
        if (s_runtime.services == SERVICES_RUNNING) {
            return OPRT_OK;
        }
    }
    int ret = core_event_publish(pause ? EVENT_IOT_SUSPEND : EVENT_IOT_RESUME, client);
    if (ret == OPRT_OK) {
        s_runtime.services = pause ? SERVICES_PAUSED : SERVICES_RUNNING;
    }
    return ret;
}

/* -------------------------------------------------------------------------- */
/*                          Internal utils functions                          */
/* -------------------------------------------------------------------------- */
static int tuya_iot_token_activate_evt(void *data);

static int iot_dispatch_event(tuya_iot_client_t *client)
{
    if (client->config.event_handler) {
        client->config.event_handler(client, &client->event);
    }
    return OPRT_OK;
}

/* -------------------------------------------------------------------------- */
/*                            Activate data process                           */
/* -------------------------------------------------------------------------- */

static int activate_json_string_parse(const char *str, tuya_activated_data_t *out)
{
    int result = OPRT_OK;
    cJSON *root = NULL;

    root = cJSON_Parse(str);
    if (NULL == root) {
        result = OPRT_CJSON_PARSE_ERR;
        goto __exit;
    }

    cJSON *dev_id = cJSON_GetObjectItem(root, "devId");
    cJSON *sec_key = cJSON_GetObjectItem(root, "secKey");
    cJSON *local_key = cJSON_GetObjectItem(root, "localKey");
    cJSON *schema_id = cJSON_GetObjectItem(root, "schemaId");

    if (!cJSON_IsString(dev_id) || !cJSON_IsString(sec_key) || !cJSON_IsString(local_key) ||
        !cJSON_IsString(schema_id)) {
        result = OPRT_CJSON_GET_ERR;
        goto __exit;
    }

    strncpy(out->devid, dev_id->valuestring, sizeof(out->devid) - 1);
    out->devid[sizeof(out->devid) - 1] = '\0';
    strncpy(out->seckey, sec_key->valuestring, sizeof(out->seckey) - 1);
    out->seckey[sizeof(out->seckey) - 1] = '\0';
    strncpy(out->localkey, local_key->valuestring, sizeof(out->localkey) - 1);
    out->localkey[sizeof(out->localkey) - 1] = '\0';
    strncpy(out->schemaId, schema_id->valuestring, sizeof(out->schemaId) - 1);
    out->schemaId[sizeof(out->schemaId) - 1] = '\0';

    cJSON *stdTimeZone = cJSON_GetObjectItem(root, "stdTimeZone");
    if (cJSON_IsString(stdTimeZone)) {
        strncpy(out->timezone, stdTimeZone->valuestring, sizeof(out->timezone) - 1);
        out->timezone[sizeof(out->timezone) - 1] = '\0';
    } else {
        out->timezone[0] = '\0';
    }

    cJSON *product_key = cJSON_GetObjectItem(root, "productKey");
    if (cJSON_IsString(product_key)) {
        strncpy(out->productkey, product_key->valuestring, sizeof(out->productkey) - 1);
        out->productkey[sizeof(out->productkey) - 1] = '\0';
    } else {
        out->productkey[0] = '\0';
    }

__exit:
    if (root) {
        cJSON_Delete(root);
    }

    return result;
}

static dp_schema_t *schema_instance_create(char *devid, char *schema_id)
{
    dp_schema_t *schema = NULL;
    size_t readlen = 0;
    uint8_t *schema_data = NULL;

    if (OPRT_OK != core_kv_get((const char *)schema_id, &schema_data, &readlen)) {
        PR_WARN("schema data read failed");
        goto __exit;
    }

    dp_schema_create(devid, (char *)schema_data, &schema);

__exit:
    if (schema_data) {
        core_free(schema_data);
    }

    return schema;
}

static int activated_data_read(const char *storage_key, tuya_activated_data_t *out)
{
    int rt = OPRT_OK;
    size_t readlen = 0;
    char *readbuf = NULL;

    /* Try read activate config data */
    rt = core_kv_get((const char *)storage_key, (uint8_t **)&readbuf, &readlen);
    if (OPRT_OK != rt) {
        PR_WARN("activate config not found:%d", rt);
        return rt;
    }

    /* Parse activate json string */
    rt = activate_json_string_parse((const char *)readbuf, out);
    core_free((uint8_t *)readbuf);
    if (OPRT_OK != rt) {
        PR_ERR("activate_json_string_parse fail:%d", rt);
        return rt;
    }

    // Set time zone if present (optional in auto-active responses)
    if (out->timezone[0] != '\0') {
        int tz_rt = core_time_set_time_zone(out->timezone);
        if (OPRT_OK != tz_rt) {
            PR_WARN("core_time_set_time_zone fail:%d, timezone:%s", tz_rt, out->timezone);
        }
    }

    return OPRT_OK;
}

static inline bool is_pid_changed(const tuya_iot_client_t *client)
{
    return client->config.productkey != NULL && client->activate.productkey[0] != '\0' &&
           strcmp(client->activate.productkey, client->config.productkey) != 0;
}

static int schedule_reset(tuya_iot_client_t *client, tuya_reset_type_t type)
{
    /* Finish the reset notification before waking a parked yield owner. */
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    tuya_run_state_t previous = client->state;
    client->reset_type = type;
    client->state = STATE_RESET;
    core_mutex_unlock(s_runtime.mutex);
    /* A reset requested from an application callback must leave its event intact. */
    if (client->config.event_handler) {
        tuya_event_msg_t event = {
            .id = TUYA_EVENT_RESET,
            .type = TUYA_DATE_TYPE_INTEGER,
            .value.asInteger = type,
        };
        client->config.event_handler(client, &event);
    }
    if (previous == STATE_SUSPENDED) {
        wake_yield();
    }
    return previous;
}

static void devid_cache_clear(const tuya_iot_client_t *client)
{
    char key[MAX_LENGTH_UUID + 7];
    snprintf(key, sizeof(key), "%s.devid", client->config.storage_namespace);
    core_kv_del(key);
}

static void devid_cache_save(const tuya_iot_client_t *client)
{
    if (!client->is_activated || client->activate.devid[0] == '\0' || client->config.productkey == NULL ||
        client->config.productkey[0] == '\0') {
        return;
    }

    char key[MAX_LENGTH_UUID + 7];
    char val[MAX_LENGTH_DEVICE_ID + MAX_LENGTH_PRODUCT_ID + 32];
    int len = snprintf(val, sizeof(val), "{\"devId\":\"%s\",\"productKey\":\"%s\"}", client->activate.devid,
                       client->config.productkey);
    if (len <= 0 || (size_t)len >= sizeof(val)) {
        return;
    }

    snprintf(key, sizeof(key), "%s.devid", client->config.storage_namespace);
    core_kv_set(key, (const uint8_t *)val, (size_t)len);
}

static bool devid_cache_load(const tuya_iot_client_t *client, char *out_devid, size_t out_size)
{
    char key[MAX_LENGTH_UUID + 7];
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    cJSON *root = NULL;
    bool matched = false;

    snprintf(key, sizeof(key), "%s.devid", client->config.storage_namespace);
    if (OPRT_OK != core_kv_get(key, &raw, &raw_len) || NULL == raw || 0 == raw_len) {
        goto cleanup;
    }

    root = cJSON_ParseWithLength((const char *)raw, raw_len);
    cJSON *j_devid = cJSON_GetObjectItemCaseSensitive(root, "devId");
    cJSON *j_pid = cJSON_GetObjectItemCaseSensitive(root, "productKey");
    if (!cJSON_IsString(j_devid) || !cJSON_IsString(j_pid) || j_devid->valuestring[0] == '\0') {
        PR_WARN("Legacy or invalid %s cache ignored and cleared", key);
        goto cleanup;
    }

    if (client->config.productkey == NULL || strcmp(j_pid->valuestring, client->config.productkey) != 0) {
        PR_WARN("Cached devId productKey changed (%s -> %s), discard", j_pid->valuestring,
                client->config.productkey ? client->config.productkey : "");
        goto cleanup;
    }

    size_t devid_len = strlen(j_devid->valuestring);
    if (devid_len >= out_size) {
        PR_WARN("Cached devId length invalid (%u), discard", (unsigned int)devid_len);
        goto cleanup;
    }

    memcpy(out_devid, j_devid->valuestring, devid_len + 1);
    matched = true;

cleanup:
    if (!matched && NULL != raw) {
        core_kv_del(key);
    }
    if (NULL != root) {
        cJSON_Delete(root);
    }
    if (NULL != raw) {
        core_free(raw);
    }
    return matched;
}

static int activate_response_parse(atop_base_response_t *response)
{
    if (response->success != true || response->result == NULL) {
        return OPRT_INVALID_PARM;
    }

    int ret = OPRT_OK;
    tuya_iot_client_t *client = (tuya_iot_client_t *)response->user_data;
    cJSON *result_root = response->result;

    cJSON *schema_id_item = cJSON_GetObjectItem(result_root, "schemaId");
    if (!cJSON_IsString(schema_id_item)) {
        PR_ERR("not found schema");
        cJSON_Delete(result_root);
        response->result = NULL;
        return OPRT_CJSON_GET_ERR;
    }

    // cJSON object to string save
    char *schemaId = schema_id_item->valuestring;
    cJSON *schema_obj = cJSON_DetachItemFromObject(result_root, "schema");
    if (!cJSON_IsString(schema_obj)) {
        PR_ERR("not found schema");
        cJSON_Delete(schema_obj);
        cJSON_Delete(result_root);
        response->result = NULL;
        return OPRT_CJSON_GET_ERR;
    }
    ret = core_kv_set(schemaId, (const uint8_t *)schema_obj->valuestring, strlen(schema_obj->valuestring));
    cJSON_Delete(schema_obj);
    if (ret != OPRT_OK) {
        PR_ERR("activate data save error:%d", ret);
        return OPRT_KVS_WR_FAIL;
    }

    // activate info save (embed current productKey so PID changes across reflash are detectable)
    if (client->config.productkey != NULL && client->config.productkey[0] != '\0') {
        cJSON_DeleteItemFromObject(result_root, "productKey");
        if (NULL == cJSON_AddStringToObject(result_root, "productKey", client->config.productkey)) {
            PR_ERR("add productKey to activate data failed");
            return OPRT_MALLOC_FAILED;
        }
    }
    char *result_string = cJSON_PrintUnformatted(result_root);
    if (result_string == NULL) {
        PR_ERR("print activate data failed");
        return OPRT_CJSON_GET_ERR;
    }
    const char *activate_data_key = client->config.storage_namespace;
    // PR_DEBUG("result len %d :%s", (int)strlen(result_string), result_string);
    ret = core_kv_set(activate_data_key, (const uint8_t *)result_string, strlen(result_string));
    cJSON_free(result_string);
    if (ret != OPRT_OK) {
        PR_ERR("activate data save error:%d", ret);
        return OPRT_KVS_WR_FAIL;
    }

    /* Activation succeeded; drop the one-shot devId cache so stale data does not linger. */
    devid_cache_clear(client);

    return OPRT_OK;
}

static int client_activate_process(tuya_iot_client_t *client, const char *token)
{
    /* Try to read the already exist devId (reused only when cached productKey matches). */
    char devid_cache[MAX_LENGTH_DEVICE_ID + 1] = {0};
    bool exist_devid = devid_cache_load(client, devid_cache, sizeof(devid_cache));

    /* acvitive request instantiate construct */
    tuya_activite_request_t activite_request = {.token = (const char *)token,
                                                .product_key = client->config.productkey,
                                                .uuid = client->config.uuid,
                                                .devid = exist_devid ? devid_cache : NULL,
                                                .authkey = client->config.authkey,
                                                .sw_ver = client->config.software_ver,
                                                .modules = client->config.modules,
                                                .skill_param = client->config.skill_param,
                                                .firmware_key = client->config.firmware_key,
                                                .bv = BS_VERSION,
                                                .pv = PV_VERSION,
                                                .user_data = client};

    /* atop response instantiate construct */
    atop_base_response_t response = {0};

    /* start activate request send */
    int rt = atop_service_activate_request(&activite_request, &response);
    if (OPRT_OK != rt) {
        PR_ERR("http active error:%d", rt);
        client->nextstate = STATE_RESTART;
        return rt;
    }

    /* timestamp sync */
    core_time_set_posix(response.t, 1);

    /* Send timestamp sync event*/
    client->event.id = TUYA_EVENT_TIMESTAMP_SYNC;
    client->event.type = TUYA_DATE_TYPE_INTEGER;
    client->event.value.asInteger = response.t;
    iot_dispatch_event(client);

    /* Parse activate response json data */
    rt = activate_response_parse(&response);

    /* relese response object */
    atop_base_response_free(&response);

    /* Send timestamp sync event*/
    core_event_publish(EVENT_TIME_SYNC, (void *)client);

    if (OPRT_OK != rt) {
        PR_ERR("activate_response_parse error:%d", rt);
        return rt;
    }

    return OPRT_OK;
}

/* -------------------------------------------------------------------------- */
/*                         Tuya MQTT service callback                         */
/* -------------------------------------------------------------------------- */

static void mqtt_service_dp_receive_on(tuya_protocol_event_t *ev)
{
    tuya_iot_client_t *client = ev->user_data;
    cJSON *data = (cJSON *)(ev->data);
    if (NULL == cJSON_GetObjectItem(data, "dps")) {
        PR_ERR("not found dps");
        return;
    }

    data = cJSON_DetachItemFromObject(ev->root_json, "data");
    if (tuya_iot_dp_parse(client, DP_CMD_MQ, data) != OPRT_OK) {
        cJSON_Delete(data);
    }
}

static void mqtt_service_reset_cmd_on(tuya_protocol_event_t *ev)
{
    tuya_iot_client_t *client = ev->user_data;
    cJSON *data = (cJSON *)(ev->data);

    cJSON *gw_id = cJSON_GetObjectItem(data, "gwId");
    if (!cJSON_IsString(gw_id)) {
        PR_ERR("not found gwId");
        return;
    }

    PR_WARN("Reset id:%s", gw_id->valuestring);

    cJSON *type = cJSON_GetObjectItem(ev->root_json, "type");
    bool is_factory = cJSON_IsString(type) && (strcmp(type->valuestring, "reset_factory") == 0);
    PR_DEBUG("%s", is_factory ? "cmd is reset factory, ungister" : "unactive");
    schedule_reset(client, is_factory ? TUYA_RESET_TYPE_REMOTE_FACTORY : TUYA_RESET_TYPE_REMOTE_UNACTIVE);
    PR_INFO("STATE_RESET...");
}

static void matop_upgrade_info_on(atop_base_response_t *response, void *user_data)
{
    int rt = OPRT_OK;
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;

    /* response error, abort upgrade */
    if (response->success == false) {
        return;
    }

    /* timestamp sync */
    core_time_set_posix(response->t, 1);

    /* Send timestamp sync event*/
    client->event.id = TUYA_EVENT_TIMESTAMP_SYNC;
    client->event.type = TUYA_DATE_TYPE_INTEGER;
    client->event.value.asInteger = response->t;
    iot_dispatch_event(client);

    /* Send timestamp sync event*/
    core_event_publish(EVENT_TIME_SYNC, (void *)client);

    /* Param verify */
    if (response->result == NULL) {
        return;
    }

    /* Send DP cJSON format event*/
    client->event.id = TUYA_EVENT_UPGRADE_NOTIFY;
    client->event.type = TUYA_DATE_TYPE_JSON;
    client->event.value.asJSON = response->result;
    iot_dispatch_event(client);



    TUYA_CALL_ERR_LOG(tuya_ota_start(response->result));
}

static void mqtt_atop_dp_cache_notify_cb(tuya_protocol_event_t *ev)
{
    tuya_iot_client_t *client = ev->user_data;
    PR_ERR("mqtt_atop_dp_cache_notify_cb");
    client->event.id = TUYA_EVENT_DPCACHE_NOTIFY;
    iot_dispatch_event(client);
}

static void matop_app_notify_upgrade_info_on(atop_base_response_t *response, void *user_data)
{
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;

    /* response error, abort upgrade */
    if (response->success == false) {
        matop_service_upgrade_status_update(&client->matop, 0, 4);
        return;
    }
    matop_upgrade_info_on(response, user_data);
}

static void mqtt_service_upgrade_notify_on(tuya_mqtt_event_t *ev)
{
    tuya_iot_client_t *client = ev->user_data;
    cJSON *data = (cJSON *)(ev->data);
    int ota_channel = 0;

    if (cJSON_GetObjectItem(data, "firmwareType")) {
        ota_channel = cJSON_GetObjectItem(data, "firmwareType")->valueint;
    }

    int rt = matop_service_upgrade_info_get(&client->matop, ota_channel, matop_app_notify_upgrade_info_on, client);
    if (rt != OPRT_OK) {
        PR_ERR("upgrade info get error:%d", rt);
        return;
    }
}

/* Local control is optional. Its availability does not determine whether
 * IoT Core can run, resume or connect to the cloud. */
static void try_start_lan(void)
{
#if !defined(DISABLE_LAN_AUTO_START) || !DISABLE_LAN_AUTO_START
    int ret = tuya_lan_enable();
    if (ret != OPRT_OK) {
        PR_WARN("LAN startup failed: %d", ret);
    }
#endif
}

static void start_upgrade_check_timer(tuya_iot_client_t *client)
{
    if (!core_sw_timer_is_running(client->check_upgrade_timer)) {
        int ret = core_sw_timer_start(client->check_upgrade_timer, 1000, CORE_TIMER_ONCE);
        if (ret != OPRT_OK) {
            PR_ERR("Failed to schedule upgrade check: %d", ret);
        }
    }
}

static void mqtt_client_connected_on(void *context, void *user_data)
{
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;

    /* MATOP Init */
    matop_serice_init(&client->matop,
                      &(const matop_config_t){.mqctx = &client->mqctx, .devid = client->activate.devid});

    start_upgrade_check_timer(client);

    /* Retry a failed start when the cloud connection comes up. */
    try_start_lan();

    /* Send connected event*/
    client->event.id = TUYA_EVENT_MQTT_CONNECTED;
    client->event.type = TUYA_DATE_TYPE_UNDEFINED;
    iot_dispatch_event(client);

    /* Send MQTT connected event*/
    core_event_publish(EVENT_MQTT_CONNECTED, (void *)client);
}

static void mqtt_client_disconnect_on(void *context, void *user_data)
{
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;

    /* MATOP Destory */
    matop_serice_destory(&client->matop);

    /* Send disconnect event*/
    client->event.id = TUYA_EVENT_MQTT_DISCONNECT;
    client->event.type = TUYA_DATE_TYPE_UNDEFINED;
    iot_dispatch_event(client);

    /* Send MQTT disconnected event*/
    core_event_publish(EVENT_MQTT_DISCONNECTED, (void *)client);
}

static void mqtt_client_unbind_on(void *context, void *user_data)
{
    PR_INFO("MQTT unbind callback.");
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;
    DEV_SYNC_STATUS_E p_status = DEV_STATUS_UNKNOWN;
    int ret = 0;

    /* Unbind event sync */
    tuya_reset_type_t reset_type = TUYA_RESET_TYPE_REMOTE_UNACTIVE;
    ret = atop_service_sync_check(client->activate.devid, client->activate.seckey, &p_status);
    if (ret == OPRT_OK && p_status == DEV_STATUS_RESET_FACTORY) {
        reset_type = TUYA_RESET_TYPE_REMOTE_FACTORY;
    }
    schedule_reset(client, reset_type);
}

static void check_auto_upgrade_timeout_on(TIMER_ID timer, void *user_data)
{
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;

    if (!iot_work_begin()) {
        return;
    }
    if (tuya_mqtt_connected(&client->mqctx)) {
        matop_service_auto_upgrade_info_get(&client->matop, matop_upgrade_info_on, client);
        core_sw_timer_start(timer, AUTO_UPGRADE_CHECK_INTERVAL, CORE_TIMER_ONCE);
    }
    iot_work_end();
}

static void mqtt_rtc_req_notify_cb(tuya_protocol_event_t *ev)
{
    tuya_iot_client_t *client = ev->user_data;
    cJSON *data = (cJSON *)(ev->data);
    client->event.id = TUYA_EVENT_RTC_REQ;
    client->event.type = TUYA_DATE_TYPE_JSON;
    client->event.value.asJSON = data;
    iot_dispatch_event(client);
    return;
}

/* -------------------------------------------------------------------------- */
/*                       Internal machine state process                       */
/* -------------------------------------------------------------------------- */

static int run_state_startup_update(tuya_iot_client_t *client)
{
    int rt = OPRT_OK;

    /* Update client version */
    tuya_iot_version_update_sync(client);

    /* MQTT Client Init */
    const tuya_endpoint_t *endpoint = tuya_endpoint_get();
    rt = tuya_mqtt_init(&client->mqctx, &(const tuya_mqtt_config_t){
                                            .cacert = endpoint->cert,
                                            .cacert_len = endpoint->cert_len,
                                            .host = endpoint->mqtt.host,
                                            .port = endpoint->mqtt.port,
                                            .devid = client->activate.devid,
                                            .seckey = client->activate.seckey,
                                            .localkey = client->activate.localkey,
                                            .timeout = MQTT_RECV_BLOCK_TIME_MS,
                                            .user_data = client,
                                            .on_connected = mqtt_client_connected_on,
                                            .on_disconnect = mqtt_client_disconnect_on,
                                            .on_unbind = mqtt_client_unbind_on,
                                        });

    return rt;
}

static int run_state_mqtt_connect_start(tuya_iot_client_t *client)
{
    int rt = tuya_mqtt_start(&client->mqctx);
    if (OPRT_OK != rt) {
        PR_ERR("tuya mqtt start error:%d", rt);
        return rt;
    }

    /* callback register */
    tuya_mqtt_protocol_register(&client->mqctx, PRO_CMD, mqtt_service_dp_receive_on, client);
    tuya_mqtt_protocol_register(&client->mqctx, PRO_GW_RESET, mqtt_service_reset_cmd_on, client);
    tuya_mqtt_protocol_register(&client->mqctx, PRO_UPGD_REQ, mqtt_service_upgrade_notify_on, client);
    tuya_mqtt_protocol_register(&client->mqctx, PRO_MQ_DPCACHE_NOTIFY, mqtt_atop_dp_cache_notify_cb, client);
    tuya_mqtt_protocol_register(&client->mqctx, PRO_RTC_REQ, mqtt_rtc_req_notify_cb, client);

    return rt;
}

static int run_state_restart(tuya_iot_client_t *client)
{
    PR_WARN("CLIENT RESTART!");

    return OPRT_OK;
}

static void try_cloud_unbind(tuya_iot_client_t *client)
{
    tuya_endpoint_t *ep = (tuya_endpoint_t *)tuya_endpoint_get();
    if (OPRT_OK != tuya_endpoint_cert_get(ep) || OPRT_OK != tuya_endpoint_domain_get(ep)) {
        PR_WARN("Endpoint unavailable for cloud unbind (pid=%s), skip.", client->activate.productkey);
        return;
    }

    int rt = atop_service_client_reset(client->activate.devid, client->activate.seckey);
    PR_WARN("Cloud unbind (pid=%s) -> %d.", client->activate.productkey, rt);
}

static void run_state_unbinding(tuya_iot_client_t *client)
{
    static uint8_t wait_sec = 0;

    if (client->config.network_check != NULL) {
        if (client->config.network_check()) {
            wait_sec = 0;
            try_cloud_unbind(client);
            schedule_reset(client, TUYA_RESET_TYPE_FACTORY);
            return;
        }
        if (wait_sec < UNBIND_WAIT_NET_SEC) {
            wait_sec++;
            core_system_sleep(1000);
            return;
        }
    }

    wait_sec = 0;
    PR_WARN("Network unavailable for cloud unbind (pid=%s), skip.", client->activate.productkey);
    schedule_reset(client, TUYA_RESET_TYPE_FACTORY);
}

static int run_state_reset(tuya_iot_client_t *client)
{
    PR_WARN("CLIENT RESET...");
    tuya_dev_evt_notify(DEV_EVT_RESET, ACTION_BEFORE, NULL);

    /* Stop MQTT service */
    if (client->is_activated && tuya_mqtt_connected(&client->mqctx)) {
        tuya_mqtt_stop(&client->mqctx);
    }

    tuya_mqtt_destory(&client->mqctx);

    /* Only preserve devId (bound to current productKey) on non-factory unbind;
     * factory/data resets clear any cached devId so re-activation starts clean. */
    if (client->reset_type == TUYA_RESET_TYPE_REMOTE_UNACTIVE ||
        client->reset_type == TUYA_RESET_TYPE_LOCAL_UNACTIVE) {
        devid_cache_save(client);
    } else {
        devid_cache_clear(client);
    }

    core_event_publish(EVENT_RESET, client);
    tuya_dev_evt_notify(DEV_EVT_RESET, ACTION_AFTER, NULL);
    /* Clean client local data */
    return tuya_iot_activated_data_remove(client);
}

/* -------------------------------------------------------------------------- */
/*                                Tuya IoT API                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Initializes the Tuya IoT client.
 *
 * This function initializes the Tuya IoT client with the provided
 * configuration.
 *
 * @param client A pointer to the Tuya IoT client structure.
 * @param config A pointer to the Tuya IoT configuration structure.
 * @return Returns OPRT_OK if the initialization is successful, otherwise
 * returns an error code.
 */
int tuya_iot_init(tuya_iot_client_t *client, const tuya_iot_config_t *config)
{
    int rt;
    if (!client || !config || !config->productkey || !config->uuid || !config->authkey) {
        return OPRT_INVALID_PARM;
    }
    TUYA_CALL_ERR_RETURN(runtime_init());
    if (tuya_iot_client_get()) {
        return OPRT_RESOURCE_NOT_READY;
    }

    /* Claim OTA before clearing a client that might own a standalone context. */
    tuya_ota_config_t ota_config = {
        .client = client,
        .range_size = 4096,
        .timeout_ms = 5000,
        .event_cb = config->ota_handler,
    };
    TUYA_CALL_ERR_RETURN(tuya_ota_init(&ota_config));

    memset(client, 0, sizeof(*client));
    client->config = *config;
    if (!client->config.storage_namespace) {
        client->config.storage_namespace = config->uuid;
    }

#if defined(ENABLE_AUTO_ACTIVE) && (ENABLE_AUTO_ACTIVE == 1)
    TUYA_CALL_ERR_GOTO(tuya_iot_token_get_port_register(client, mqtt_bind_token_get), deinit_ota);
#endif

    /* These services are shared across client lifetimes. */
    TUYA_CALL_ERR_GOTO(tuya_tls_init(), deinit_ota);
    TUYA_CALL_ERR_GOTO(tuya_register_center_init(), deinit_ota);
    TUYA_CALL_ERR_GOTO(tuya_endpoint_init(), deinit_ota);

    TUYA_CALL_ERR_GOTO(core_semaphore_create_init(&client->token_get.sem, 0, 1), deinit_ota);
    TUYA_CALL_ERR_GOTO(core_sw_timer_create(check_auto_upgrade_timeout_on, client, &client->check_upgrade_timer),
                       release_sem);

    /* The certificate manager publishes its callback only after successful
     * setup and may already be serving other users of TLS. */
    const bool cert_initialized = tuya_cert_get_tls_event_cb() != NULL;
    if (!cert_initialized) {
        TUYA_CALL_ERR_GOTO(tuya_cert_manager_init(), delete_timer);
    }

    TUYA_CALL_ERR_GOTO(tuya_iot_dp_init(), deinit_cert);
    TUYA_CALL_ERR_GOTO(tuya_mqtt_dispatch_init(), deinit_dp);
    TUYA_CALL_ERR_GOTO(tuya_device_meta_init(), deinit_dispatch);
#if defined(ENABLE_DEVICE_TIMER) && (ENABLE_DEVICE_TIMER == 1)
    /* Keep this last. Device timer deinit also erases persisted tasks. */
    TUYA_CALL_ERR_GOTO(tuya_device_timer_init(), deinit_meta);
#endif

    /* Try to read the local activation data.
     * If the reading is successful, the device has been activated. */
    if (activated_data_read(client->config.storage_namespace, &client->activate) == OPRT_OK) {
        if (is_pid_changed(client)) {
            PR_WARN("ProductKey changed (%s -> %s), will unbind old device and reset.", client->activate.productkey,
                    client->config.productkey);
            /* Keep is_activated true (without loading old schema) so netmgr
             * connects Wi-Fi for cloud unbind and EVENT_RESET clears netinfo;
             * STATE_START routes straight to STATE_UNBINDING -> STATE_RESET. */
            client->is_activated = true;
        } else if (NULL != (client->schema = schema_instance_create(client->activate.devid, client->activate.schemaId))) {
            client->is_activated = true;
        }
    }
    client->state = STATE_IDLE;
    client->nextstate = STATE_IDLE;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    s_runtime.client = client;
    core_mutex_unlock(s_runtime.mutex);
    return OPRT_OK;

#if defined(ENABLE_DEVICE_TIMER) && (ENABLE_DEVICE_TIMER == 1)
deinit_meta:
    tuya_device_meta_deinit();
#endif
deinit_dispatch:
    tuya_mqtt_dispatch_deinit();
deinit_dp:
    tuya_iot_dp_deinit();
deinit_cert:
    if (!cert_initialized) {
        tuya_cert_manager_deinit();
    }
delete_timer:
    core_sw_timer_delete(client->check_upgrade_timer);
    client->check_upgrade_timer = NULL;
release_sem:
    core_semaphore_release(client->token_get.sem);
    client->token_get.sem = NULL;
deinit_ota:
    if (tuya_ota_deinit(client) != OPRT_OK) {
        PR_ERR("OTA rollback failed");
    }
    return rt;
}

/**
 * @brief Starts the Tuya IoT client.
 *
 * This function starts the Tuya IoT client by setting the next state to
 * STATE_START. If the client is not in the idle state, it returns
 * OPRT_COM_ERROR.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return Returns OPRT_OK if the client is successfully started, otherwise
 * returns OPRT_COM_ERROR.
 */
int tuya_iot_start(tuya_iot_client_t *client)
{
    if (!client || client != tuya_iot_client_get() || run_state(client) != STATE_IDLE) {
        return OPRT_COM_ERROR;
    }

    /* Start local control without waiting for the cloud connection. */
    if (client->is_activated && !is_pid_changed(client)) {
        int ret = pause_services(client, false);
        if (ret != OPRT_OK) {
            return ret;
        }
        try_start_lan();
    }
    client->nextstate = STATE_START;
    return advance_state(client, STATE_IDLE, STATE_START) ? OPRT_OK : OPRT_COM_ERROR;
}

/**
 * @brief Stops the Tuya IoT client.
 *
 * This function sets the next state of the Tuya IoT client to STATE_STOP.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return OPRT_OK if the operation is successful, otherwise an error code.
 */
int tuya_iot_stop(tuya_iot_client_t *client)
{
    if (!client) {
        return OPRT_INVALID_PARM;
    }
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    bool suspended = client->state == STATE_SUSPENDED;
    client->state = STATE_STOP;
    core_mutex_unlock(s_runtime.mutex);
    if (suspended) {
        wake_yield();
    }
    return OPRT_OK;
}

int tuya_iot_suspend(tuya_iot_client_t *client)
{
    if (!client || client != tuya_iot_client_get()) {
        return OPRT_INVALID_PARM;
    }
#if defined(ENABLE_BLUETOOTH) && (ENABLE_BLUETOOTH == 1)
    if (iot_ble_busy()) {
        return OPRT_RESOURCE_NOT_READY;
    }
#endif
    if (iot_ota_busy() || tuya_sock_loop_shared()) {
        return OPRT_RESOURCE_NOT_READY;
    }
    /* Check and change state together so yield cannot advance in between. */
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    switch (client->state) {
    case STATE_SUSPENDING:
    case STATE_SUSPENDED:
        break;
    case STATE_START:
    case STATE_NETWORK_CHECK:
    case STATE_ENDPOINT_GET:
    case STATE_ENDPOINT_UPDATE:
    case STATE_ACTIVATING:
    case STATE_STARTUP_UPDATE:
    case STATE_MQTT_CONNECT_START:
    case STATE_MQTT_CONNECTING:
    case STATE_MQTT_YIELD:
    case STATE_MQTT_RECONNECT:
    case STATE_NETWORK_RECONNECT:
        if (!client->is_activated || (client->state == STATE_START && is_pid_changed(client))) {
            rt = OPRT_RESOURCE_NOT_READY;
        } else {
            client->state = STATE_SUSPENDING;
        }
        break;
    default:
        rt = OPRT_RESOURCE_NOT_READY;
        break;
    }
    core_mutex_unlock(s_runtime.mutex);
    return rt;
}

int tuya_iot_resume(tuya_iot_client_t *client)
{
    if (!client || client != tuya_iot_client_get()) {
        return OPRT_INVALID_PARM;
    }
    if (advance_state(client, STATE_SUSPENDED, STATE_RESUMING)) {
        wake_yield();
        return OPRT_OK;
    }
    return run_state(client) == STATE_RESUMING ? OPRT_OK : OPRT_RESOURCE_NOT_READY;
}

static int rollback_suspend(tuya_iot_client_t *client, int reason)
{
    /* A one-shot check may have expired while new work was blocked.
     * With MQTT still online there is no reconnect to rearm it. */
    if (advance_state(client, STATE_SUSPENDING, client->nextstate) && tuya_mqtt_connected(&client->mqctx)) {
        start_upgrade_check_timer(client);
    }
    return reason;
}

static int run_state_suspending(tuya_iot_client_t *client)
{
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    bool busy = s_runtime.jobs != 0;
    core_mutex_unlock(s_runtime.mutex);
    if (busy) {
        core_system_sleep(10);
        return OPRT_OK;
    }
    /* An external user may have claimed the LAN loop between the
     * initial check and closing admission to new jobs. */
    if (tuya_sock_loop_shared()) {
        return rollback_suspend(client, OPRT_RESOURCE_NOT_READY);
    }
    if (!s_runtime.wake) {
        int ret = core_semaphore_create_init(&s_runtime.wake, 0, 1);
        if (ret != OPRT_OK) {
            return rollback_suspend(client, ret);
        }
    }
    if (s_runtime.services == SERVICES_RUNNING) {
#if defined(ENABLE_BLUETOOTH) && (ENABLE_BLUETOOTH == 1)
        int ret = iot_ble_pause(true);
        if (ret != OPRT_OK) {
            return rollback_suspend(client, ret);
        }
#endif
        if (tuya_mqtt_is_initialized(&client->mqctx) &&
            (tuya_mqtt_stop(&client->mqctx) != OPRT_OK || tuya_mqtt_connected(&client->mqctx))) {
            return OPRT_COM_ERROR; /* retry on the next yield */
        }
        if (run_state(client) != STATE_SUSPENDING) {
            return OPRT_OK; /* stop/reset from a disconnect callback */
        }
    }
    if (s_runtime.services != SERVICES_PAUSED) {
        int status = pause_services(client, true);
        if (status != OPRT_OK) {
            return status;
        }
    }
    if (run_state(client) != STATE_SUSPENDING) {
        return OPRT_OK;
    }
    if (tuya_lan_suspend() == OPRT_RESOURCE_NOT_READY) {
        core_system_sleep(50);
        return OPRT_OK;
    }
    if (!advance_state(client, STATE_SUSPENDING, STATE_SUSPENDED)) {
        return OPRT_OK;
    }
    client->status = TUYA_STATUS_UNCONNECT_ROUTER;
    client->event.id = TUYA_EVENT_IOT_SUSPENDED;
    client->event.type = TUYA_DATE_TYPE_UNDEFINED;
    return iot_dispatch_event(client);
}

static int run_state_suspended(tuya_iot_client_t *client)
{
    /* A manual driver can stop calling yield after the suspended event. */
    int wait_ret = OPRT_OK;
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    while (client->state == STATE_SUSPENDED && wait_ret == OPRT_OK) {
        s_runtime.waiting = true;
        core_mutex_unlock(s_runtime.mutex);
        wait_ret = core_semaphore_wait_forever(s_runtime.wake);
        TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
        s_runtime.waiting = false;
    }
    core_mutex_unlock(s_runtime.mutex);
    return wait_ret;
}

static int run_state_resuming(tuya_iot_client_t *client)
{
    int ret = pause_services(client, false);
    if (ret != OPRT_OK) {
        return ret;
    }
    if (run_state(client) != STATE_RESUMING) {
        return OPRT_OK;
    }
    /* A stop or reset during LAN startup can still cancel this resume. */
    try_start_lan();
    /* Before MQTT init, continue exactly where startup left off. */
    if (tuya_mqtt_is_initialized(&client->mqctx)) {
        client->nextstate = STATE_NETWORK_RECONNECT;
    }
    if (!advance_state(client, STATE_RESUMING, client->nextstate)) {
        return OPRT_OK;
    }
    client->event.id = TUYA_EVENT_IOT_RESUMED;
    client->event.type = TUYA_DATE_TYPE_UNDEFINED;
    return iot_dispatch_event(client);
}

/**
 * @brief Reconnects the Tuya IoT client.
 *
 * Request a reconnect from the active MQTT loop.
 *
 * @param client The Tuya IoT client.
 * @return OPRT_OK if the client is successfully set to the STATE_MQTT_RECONNECT
 * state, otherwise OPRT_COM_ERROR.
 */
int tuya_iot_reconnect(tuya_iot_client_t *client)
{
    if (!client) {
        return OPRT_INVALID_PARM;
    }
    return advance_state(client, STATE_MQTT_YIELD, STATE_MQTT_RECONNECT) ? OPRT_OK : OPRT_COM_ERROR;
}

/**
 * @brief Resets the Tuya IoT client.
 *
 * Notify the application, schedule reset and unblock a pending token wait.
 *
 * @param client A pointer to the Tuya IoT client structure.
 * @return The result of the operation. Returns OPRT_OK on success, or an error
 * code on failure.
 */
int tuya_iot_reset(tuya_iot_client_t *client)
{
    int ret = OPRT_OK;

    if (run_state(client) == STATE_MQTT_YIELD && tuya_iot_activated(client) && tuya_mqtt_connected(&client->mqctx)) {
        ret = matop_service_client_reset(&client->matop);
    }

    int previous = schedule_reset(client, TUYA_RESET_TYPE_FACTORY);
    if (previous < 0) {
        return previous;
    }
    if (previous == STATE_TOKEN_PENDING) {
        client->token_get.result = OPRT_COM_ERROR;
        core_semaphore_post(client->token_get.sem);
    }

    return ret;
}

/**
 * @brief Destroys the Tuya IoT client.
 *
 * This function destroys the Tuya IoT client and frees any allocated resources.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return OPRT_OK if the client is successfully destroyed, otherwise an error
 * code.
 */
int tuya_iot_destroy(tuya_iot_client_t *client)
{
    if (!client || client != tuya_iot_client_get()) {
        return OPRT_INVALID_PARM;
    }

    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    bool waiting = s_runtime.waiting;
    core_mutex_unlock(s_runtime.mutex);
    if (waiting) {
        return OPRT_RESOURCE_NOT_READY; /* stop and join the yield owner first */
    }

    /* A pending upgrade either owns OTA already or will see it detached.
     * Do not tear down any client resources if the worker is still active. */
    rt = iot_ota_detach(client);
    if (rt != OPRT_OK) {
        return rt;
    }
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    client->state = STATE_EXIT;
    core_mutex_unlock(s_runtime.mutex);
    if (s_runtime.wake) {
        core_semaphore_release(s_runtime.wake);
        s_runtime.wake = NULL;
    }

    /* Stop any running direct-MQTT bind worker before tearing down client
     * resources (config, binding, token semaphore). */
    mqtt_bind_stop();

    tuya_lan_disable();

#if defined(ENABLE_BLUETOOTH) && (ENABLE_BLUETOOTH == 1)
    ble_netcfg_stop();
    tuya_ble_deinit();
#endif

    if (tuya_mqtt_connected(&client->mqctx)) {
        tuya_mqtt_stop(&client->mqctx);
    }
    tuya_mqtt_destory(&client->mqctx);

    if (client->matop.config.mqctx && client->matop.config.devid) {
        matop_serice_destory(&client->matop);
        memset(&client->matop, 0, sizeof(client->matop));
    }

    if (client->check_upgrade_timer) {
        core_sw_timer_delete(client->check_upgrade_timer);
        client->check_upgrade_timer = NULL;
    }

    if (client->token_get.sem) {
        core_semaphore_release(client->token_get.sem);
        client->token_get.sem = NULL;
    }

    if (client->binding) {
        core_free(client->binding);
        client->binding = NULL;
    }

    if (client->schema) {
        dp_schema_delete(client->activate.devid);
        client->schema = NULL;
    }

    tuya_iot_dp_deinit();
    core_event_unsubscribe(EVENT_LINK_ACTIVATE, "iot", tuya_iot_token_activate_evt);

    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    s_runtime.client = NULL;
    client->state = STATE_IDLE;
    client->nextstate = STATE_IDLE;
    client->is_activated = false;
    core_mutex_unlock(s_runtime.mutex);

    return OPRT_OK;
}

static int tuya_iot_token_activate_evt(void *data)
{
    tuya_iot_client_t *client = tuya_iot_client_get();

    memcpy(client->binding, (tuya_binding_info_t *)data, sizeof(tuya_binding_info_t));

    client->token_get.result = OPRT_OK;
    core_semaphore_post(client->token_get.sem);

    return OPRT_OK;
}

/**
 * @brief Retrieves the pending token for the Tuya IoT client.
 *
 * This function is used to get the pending token for the Tuya IoT client.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return The pending token for the Tuya IoT client.
 */
int tuya_iot_token_get_pending(tuya_iot_client_t *client)
{
    int i;

    for (i = 0; i < client->token_get.count; i++) {
        client->token_get.cb[i](&client->config);
    }

    core_semaphore_wait_forever(client->token_get.sem);

    return client->token_get.result;
}

/**
 * @brief Yields control to the Tuya IoT client for processing incoming messages
 * and events.
 *
 * Run one lifecycle step. While suspended, wait for resume, stop or reset.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_iot_yield(tuya_iot_client_t *client)
{
    if (client == NULL) {
        return OPRT_INVALID_PARM;
    }

    int rt = OPRT_OK;
    int state = run_state(client);
    if (state < 0) {
        return state;
    }
    switch (state) {
    case STATE_SUSPENDING:
        return run_state_suspending(client);

    case STATE_SUSPENDED:
        return run_state_suspended(client);

    case STATE_RESUMING:
        return run_state_resuming(client);

    case STATE_MQTT_YIELD:
        tuya_mqtt_loop(&client->mqctx);
        matop_serice_yield(&client->matop);
        break;

    case STATE_IDLE:
        core_system_sleep(500);
        return OPRT_OK;

    case STATE_START:
        PR_DEBUG("STATE_START");
        if (is_pid_changed(client)) {
            client->nextstate = STATE_UNBINDING;
            client->status = TUYA_STATUS_UNCONNECT_ROUTER;
        } else if (client->is_activated) {
            client->nextstate = STATE_NETWORK_CHECK;
            client->status = TUYA_STATUS_UNCONNECT_ROUTER;
        } else {
            client->nextstate = STATE_DATA_LOAD;
            client->status = TUYA_STATUS_UNACTIVE;
        }
        break;

    case STATE_DATA_LOAD:
        /* Try to read the local activation data.
         * If the reading is successful, the device has been activated. */
        if (client->is_activated) {
            client->nextstate = STATE_NETWORK_CHECK;
            break;
        }
        /* If the reading fails, enter the pending activation mode. */
        PR_INFO("Activation data read fail, go activation mode...");
        client->binding = core_calloc(1, sizeof(tuya_binding_info_t));
        if (client->binding == NULL) {
            PR_ERR("binding calloc error");
            break;
        }
        core_event_subscribe(EVENT_LINK_ACTIVATE, "iot", tuya_iot_token_activate_evt, SUBSCRIBE_TYPE_ONETIME);
        client->nextstate = STATE_TOKEN_PENDING;
        break;

    case STATE_TOKEN_PENDING:
        /* Send Bind event to user program */
        client->event.id = TUYA_EVENT_BIND_START;
        client->event.type = TUYA_DATE_TYPE_UNDEFINED;
        iot_dispatch_event(client);

        if (tuya_iot_token_get_pending(client) != OPRT_OK) {
            core_free(client->binding);
            client->binding = NULL;
            PR_ERR("Get token fail, retry..");
            break;
        }

        PR_INFO("token: %s", client->binding->token);
        PR_INFO("region: %s", client->binding->region);
        PR_INFO("regist_key: %s", client->binding->regist_key);

        /* set binding.region, binding.regist_key to tuya dns server */
        tuya_endpoint_region_regist_set(client->binding->region, client->binding->regist_key);

        /* DP event send */
        client->event.id = TUYA_EVENT_BIND_TOKEN_ON;
        client->event.type = TUYA_DATE_TYPE_STRING;
        client->event.value.asString = client->binding->token;
        iot_dispatch_event(client);

        /* Take token go to activate */
        client->nextstate = STATE_NETWORK_CHECK;
        break;

    case STATE_NETWORK_CHECK:
        if (client->config.network_check && client->config.network_check()) {
            client->status = TUYA_STATUS_WIFI_CONNECTED;
            client->nextstate = client->is_activated ? STATE_ENDPOINT_GET : STATE_ENDPOINT_UPDATE;
        } else {
            core_system_sleep(1000);
        }
        break;

    case STATE_ENDPOINT_GET:
        rt = tuya_endpoint_cert_get((tuya_endpoint_t *)tuya_endpoint_get());
        rt |= tuya_endpoint_domain_get((tuya_endpoint_t *)tuya_endpoint_get());
        if (OPRT_OK != rt) {
            PR_WARN("tuya endpoint get error %d; need update", rt);
            client->nextstate = STATE_ENDPOINT_UPDATE;
        } else {
            client->nextstate = STATE_STARTUP_UPDATE;
        }
        break;

    case STATE_ENDPOINT_UPDATE:
        rt = tuya_endpoint_update();
        if (rt != OPRT_OK) {
            core_system_sleep(1000);
            break;
        }
        if (client->is_activated) {
            rt = tuya_endpoint_cert_set((tuya_endpoint_t *)tuya_endpoint_get());
            rt |= tuya_endpoint_domain_set((tuya_endpoint_t *)tuya_endpoint_get());
            if (OPRT_OK != rt) {
                PR_WARN("tuya endpoint set error %d; need restart update", rt);
            }
            client->nextstate = STATE_STARTUP_UPDATE;
        } else {
            client->nextstate = STATE_ACTIVATING;
        }
        break;

    case STATE_ACTIVATING:
        rt = client_activate_process(client, client->binding->token);
        if (rt != OPRT_OK) {
            core_system_sleep(1000);
            break;
        }

        core_free(client->binding);
        client->binding = NULL;

        /* Read and parse activate data */
        if (activated_data_read(client->config.storage_namespace, &client->activate) != OPRT_OK) {
            client->reset_type = TUYA_RESET_TYPE_FACTORY;
            client->nextstate = STATE_RESET;
            break;
        }
        if (NULL == (client->schema = schema_instance_create(client->activate.devid, client->activate.schemaId))) {
            client->reset_type = TUYA_RESET_TYPE_FACTORY;
            client->nextstate = STATE_RESET;
            break;
        }
        rt = tuya_endpoint_cert_set((tuya_endpoint_t *)tuya_endpoint_get());
        rt |= tuya_endpoint_domain_set((tuya_endpoint_t *)tuya_endpoint_get());
        if (OPRT_OK != rt) {
            PR_WARN("tuya endpoint set error %d; need restart update", rt);
        }
        int lock_ret = core_mutex_lock(s_runtime.mutex);
        if (lock_ret != OPRT_OK) {
            return lock_ret;
        }
        client->is_activated = true;
        core_mutex_unlock(s_runtime.mutex);

        /* The device is now activated: serve the LAN immediately, without
         * waiting for MQTT (the cloud may be unreachable). */
        try_start_lan();

        /* Retry to load activate */
        client->nextstate = STATE_STARTUP_UPDATE;
        /* DP event send */
        client->event.id = TUYA_EVENT_ACTIVATE_SUCCESSED;
        client->event.type = TUYA_DATE_TYPE_UNDEFINED;
        iot_dispatch_event(client);
        break;

    case STATE_STARTUP_UPDATE:
        /* DP event send */
        client->event.id = TUYA_EVENT_BINDED_NOTIFY;
        client->event.type = TUYA_DATE_TYPE_UNDEFINED;
        iot_dispatch_event(client);

        /* MQTT state init */
        run_state_startup_update(client);
        client->nextstate = STATE_MQTT_CONNECT_START;
        break;

    case STATE_MQTT_CONNECT_START:
        if (client->config.network_check && !client->config.network_check()) {
            client->status = TUYA_STATUS_UNCONNECT_ROUTER;
            client->nextstate = STATE_NETWORK_RECONNECT;
            break;
        }
        if (run_state_mqtt_connect_start(client) == OPRT_OK) {
            client->nextstate = STATE_MQTT_CONNECTING;
        } else if (client->config.network_check && !client->config.network_check()) {
            client->status = TUYA_STATUS_UNCONNECT_ROUTER;
            client->nextstate = STATE_NETWORK_RECONNECT;
        }
        break;

    case STATE_MQTT_CONNECTING:
        if (tuya_mqtt_connected(&client->mqctx)) {
            PR_INFO("Tuya MQTT connected.");
            client->status = TUYA_STATUS_MQTT_CONNECTED;
            client->nextstate = STATE_MQTT_YIELD;
        }
        break;

    case STATE_MQTT_RECONNECT:
        tuya_mqtt_stop(&client->mqctx);
        if (client->config.network_check && client->config.network_check()) {
            client->status = TUYA_STATUS_WIFI_CONNECTED;
            client->nextstate = STATE_MQTT_CONNECT_START;
        } else {
            client->status = TUYA_STATUS_UNCONNECT_ROUTER;
            client->nextstate = STATE_NETWORK_RECONNECT;
        }
        break;

    case STATE_NETWORK_RECONNECT:
        if (client->config.network_check && client->config.network_check()) {
            client->status = TUYA_STATUS_WIFI_CONNECTED;
            client->nextstate = STATE_MQTT_CONNECT_START;
        } else {
            core_system_sleep(1000);
        }
        break;

    case STATE_RESTART:
        rt = pause_services(client, false);
        if (rt != OPRT_OK) {
            return rt;
        }
        run_state_restart(client);
        client->nextstate = STATE_START;
        break;

    case STATE_UNBINDING:
        run_state_unbinding(client);
        return OPRT_OK;

    case STATE_RESET:
        rt = core_sw_timer_stop(client->check_upgrade_timer);
        if (rt != OPRT_OK) {
            return rt;
        }
        run_state_reset(client);
        client->nextstate = STATE_RESTART;
        break;

    case STATE_STOP:
        rt = core_sw_timer_stop(client->check_upgrade_timer);
        if (rt != OPRT_OK) {
            return rt;
        }
        tuya_mqtt_stop(&client->mqctx);
        tuya_mqtt_destory(&client->mqctx);
        client->nextstate = STATE_IDLE;
        break;

    default:
        return OPRT_OK;
    }

    advance_state(client, state, client->nextstate);
    return rt;
}

/**
 * @brief Checks if the Tuya IoT client is activated.
 *
 * This function checks whether the Tuya IoT client is activated or not.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return `true` if the client is activated, `false` otherwise.
 */
bool tuya_iot_activated(tuya_iot_client_t *client)
{
    return client && client->is_activated;
}

/**
 * @brief Removes the activated data for the Tuya IoT client.
 *
 * This function removes the activated data associated with the Tuya IoT client.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_iot_activated_data_remove(tuya_iot_client_t *client)
{
    PR_WARN("Activated data remove...");

    if (!client) {
        return OPRT_INVALID_PARM;
    }
    int rt = OPRT_OK;
    TUYA_CALL_ERR_RETURN(core_mutex_lock(s_runtime.mutex));
    bool activated = client->is_activated;
    client->is_activated = false;
    core_mutex_unlock(s_runtime.mutex);
    if (!activated) {
        return OPRT_COM_ERROR;
    }

    tuya_lan_disable();
#if defined(ENABLE_BLUETOOTH) && (ENABLE_BLUETOOTH == 1)
    ble_netcfg_stop();
#endif
    /* Clean client local data */
    dp_schema_delete(client->activate.devid);
    core_kv_del((const char *)(client->activate.schemaId));
    core_kv_del((const char *)(client->config.storage_namespace));
    char version_key[32];
    snprintf(version_key, sizeof(version_key), "%s.ver", client->config.storage_namespace);
    core_kv_del(version_key);
    memset(&client->activate, 0, sizeof(client->activate));
    tuya_endpoint_remove();
    PR_INFO("Activated data remove successed");

    client->event.id = TUYA_EVENT_RESET_COMPLETE;
    client->event.type = TUYA_DATE_TYPE_UNDEFINED;
    iot_dispatch_event(client);

    return OPRT_OK;
}

static int tuya_iot_dp_report_json_common(tuya_iot_client_t *client, const char *dps, const char *time,
                                          tuya_dp_notify_cb_t cb, void *user_data, int timeout_ms, bool async)
{
    if (client == NULL || dps == NULL) {
        PR_ERR("param error");
        return OPRT_INVALID_PARM;
    }

    int ret;
    int printlen = 0;
    char *buffer = NULL;

    /* Package JSON format */
    if (time) {
        size_t buf_len = strlen(dps) + strlen(time) + 64;
        buffer = core_malloc(buf_len);
        TUYA_CHECK_NULL_RETURN(buffer, OPRT_MALLOC_FAILED);
        printlen = snprintf(buffer, buf_len, "{\"devId\":\"%s\",\"dps\":%s,\"t\":%s}",
                             client->activate.devid, dps, time);
        if (printlen < 0 || (size_t)printlen >= buf_len) {
            core_free(buffer);
            return OPRT_BUFFER_NOT_ENOUGH;
        }
    } else {
        size_t buf_len = strlen(dps) + 64;
        buffer = core_malloc(buf_len);
        TUYA_CHECK_NULL_RETURN(buffer, OPRT_MALLOC_FAILED);
        printlen = snprintf(buffer, buf_len, "{\"devId\":\"%s\",\"dps\":%s}", client->activate.devid, dps);
        if (printlen < 0 || (size_t)printlen >= buf_len) {
            core_free(buffer);
            return OPRT_BUFFER_NOT_ENOUGH;
        }
    }

    /* Report buffer */
    if (!iot_work_begin()) {
        core_free(buffer);
        return OPRT_RESOURCE_NOT_READY;
    }
    tuya_dev_evt_notify(DEV_EVT_DP_PROCESS, ACTION_BEFORE, NULL);
    ret = tuya_mqtt_protocol_data_publish_common(&client->mqctx, PRO_DATA_PUSH, (const uint8_t *)buffer,
                                                 (uint16_t)printlen, (mqtt_publish_notify_cb_t)cb, user_data,
                                                 timeout_ms, async);
    tuya_dev_evt_notify(DEV_EVT_DP_PROCESS, ACTION_AFTER, NULL);
    core_free(buffer);
    iot_work_end();
    return ret;
}
/**
 * @brief Reports device status asynchronously in JSON format.
 *
 * This function is used to report device status asynchronously to the Tuya IoT
 * cloud service. The device status is provided in JSON format through the `dps`
 * parameter. The `time` parameter specifies the timestamp of the reported
 * status. The `cb` parameter is a callback function that will be called when
 * the report is completed. The `user_data` parameter is a pointer to
 * user-defined data that will be passed to the callback function. The
 * `timeout_ms` parameter specifies the timeout for the report operation in
 * milliseconds.
 *
 * @param client The Tuya IoT client instance.
 * @param dps The device status in JSON format.
 * @param time The timestamp of the reported status.
 * @param cb The callback function to be called when the report is completed.
 * @param user_data User-defined data to be passed to the callback function.
 * @param timeout_ms The timeout for the report operation in milliseconds.
 *
 * @return 0 if the report operation is successful, otherwise a negative error
 * code.
 */
int tuya_iot_dp_report_json_async(tuya_iot_client_t *client, const char *dps, const char *time, tuya_dp_notify_cb_t cb,
                                  void *user_data, int timeout_ms)
{
    return tuya_iot_dp_report_json_common(client, dps, time, cb, user_data, timeout_ms, true);
}

/**
 * @brief Reports device status in JSON format with notification callback.
 *
 * This function is used to report the device status in JSON format to the Tuya
 * IoT cloud server. It also allows registering a callback function to receive
 * notifications when the report is completed.
 *
 * @param client The Tuya IoT client instance.
 * @param dps The device status in JSON format.
 * @param time The timestamp of the report.
 * @param cb The callback function to be called when the report is completed.
 * @param user_data User data to be passed to the callback function.
 * @param timeout_ms The timeout value in milliseconds for the report operation.
 *
 * @return 0 if the report is successful, otherwise an error code.
 */
int tuya_iot_dp_report_json_with_notify(tuya_iot_client_t *client, const char *dps, const char *time,
                                        tuya_dp_notify_cb_t cb, void *user_data, int timeout_ms)
{
    return tuya_iot_dp_report_json_common(client, dps, time, cb, user_data, timeout_ms, false);
}

/**
 * @brief Reports device status with specified data points and timestamp.
 *
 * This function sends a JSON-formatted data point report to the Tuya IoT cloud
 * service with the specified data points and timestamp.
 *
 * @param client A pointer to the Tuya IoT client structure.
 * @param dps The JSON-formatted data points to be reported.
 * @param time The timestamp associated with the data points.
 *
 * @return The result of the operation. Returns 0 on success, or a negative
 * error code on failure.
 */
int tuya_iot_dp_report_json_with_time(tuya_iot_client_t *client, const char *dps, const char *time)
{
    return tuya_iot_dp_report_json_common(client, dps, time, NULL, NULL, 0, false);
}

/**
 * @brief Reports device status to the Tuya IoT cloud platform in JSON format.
 *
 * This function sends the device status data to the Tuya IoT cloud platform
 * using the provided Tuya IoT client. The device status data should be in JSON
 * format and passed as the `dps` parameter.
 *
 * @param client The Tuya IoT client used to communicate with the Tuya IoT cloud
 * platform.
 * @param dps The device status data in JSON format.
 *
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_iot_dp_report_json(tuya_iot_client_t *client, const char *dps)
{
    return tuya_iot_dp_report_json_with_time(client, dps, NULL);
}

/**
 * @brief Registers a callback function for getting the Tuya IoT token on the
 * specified port.
 *
 * This function registers a callback function `token_get_func` that will be
 * called to retrieve the Tuya IoT token for the specified `client` on the
 * specified port.
 *
 * @param client The Tuya IoT client structure.
 * @param token_get_func The callback function for getting the Tuya IoT token.
 *
 * @return None.
 */
int tuya_iot_token_get_port_register(tuya_iot_client_t *client, tuya_token_get_cb_t token_get_func)
{
    if (client == NULL || token_get_func == NULL) {
        return OPRT_INVALID_PARM;
    }
    int i;

    for (i = 0; i < client->token_get.count; i++) {
        if (client->token_get.cb[i] == token_get_func) {
            return OPRT_OK;
        }
    }

    if (client->token_get.count < MAX_TOKEN_GET_NUM) {
        client->token_get.cb[client->token_get.count++] = token_get_func;
        return OPRT_OK;
    }

    return OPRT_MSG_OUT_OF_LIMIT;
}

/**
 * @brief Synchronizes the version update for the Tuya IoT client.
 *
 * This function is used to synchronize the version update for the Tuya IoT
 * client.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_iot_version_update_sync(tuya_iot_client_t *client)
{
    if (client == NULL || client->config.software_ver == NULL || client->config.software_ver[0] == '\0' ||
        client->config.storage_namespace == NULL || client->config.storage_namespace[0] == '\0') {
        return OPRT_INVALID_PARM;
    }

    int rt = OPRT_OK;

#define VERSION_BUFFER_MAX (128)
    size_t prealloc_size = VERSION_BUFFER_MAX;
    if (client->config.modules) {
        prealloc_size += strlen(client->config.modules) + 10;
    }

    char *version_buffer = core_malloc(prealloc_size);
    if (version_buffer == NULL) {
        return OPRT_INVALID_PARM;
    }

    /* Format version JSON buffer */
    size_t version_len = 0;
    size_t remain = prealloc_size;
    if (client->config.modules) {
        /* extension modules version */
        int written = snprintf(version_buffer + version_len, remain, "%s", client->config.modules);
        if (written < 0 || (size_t)written >= remain) {
            core_free(version_buffer);
            return OPRT_BUFFER_NOT_ENOUGH;
        }
        version_len += (size_t)written;
        if (version_len == 0) {
            core_free(version_buffer);
            return OPRT_BUFFER_NOT_ENOUGH;
        }
        version_len -= 1; // remove ']'
        version_buffer[version_len] = '\0';
        remain = prealloc_size - version_len;
        written = snprintf(version_buffer + version_len, remain, ",");
        if (written < 0 || (size_t)written >= remain) {
            core_free(version_buffer);
            return OPRT_BUFFER_NOT_ENOUGH;
        }
        version_len += (size_t)written;
        remain = prealloc_size - version_len;
    } else {
        int written = snprintf(version_buffer + version_len, remain, "[");
        if (written < 0 || (size_t)written >= remain) {
            core_free(version_buffer);
            return OPRT_BUFFER_NOT_ENOUGH;
        }
        version_len += (size_t)written;
        remain = prealloc_size - version_len;
    }

    /* Main firmware information */
    int written = snprintf(version_buffer + version_len, remain,
                           "{\\\"otaChannel\\\":%d,\\\"protocolVer\\\":\\\"%s\\\","
                           "\\\"baselineVer\\\":\\\"%s\\\",\\\"softVer\\\":\\\"%s\\\"}",
                           0, PV_VERSION, BS_VERSION, client->config.software_ver);
    if (written < 0 || (size_t)written >= remain) {
        core_free(version_buffer);
        return OPRT_BUFFER_NOT_ENOUGH;
    }
    version_len += (size_t)written;
    remain = prealloc_size - version_len;

    written = snprintf(version_buffer + version_len, remain, "]");
    if (written < 0 || (size_t)written >= remain) {
        core_free(version_buffer);
        return OPRT_BUFFER_NOT_ENOUGH;
    }
    version_len += (size_t)written;
    PR_DEBUG("%s", version_buffer);

    /* local storage read buffer*/
    size_t readlen = 0;
    char *readbuf = NULL;

    /* Try read cached version info */
    char version_key[32];
    snprintf(version_key, sizeof version_key, "%s.ver", client->config.storage_namespace);
    rt = core_kv_get((const char *)version_key, (uint8_t **)&readbuf, &readlen);
    if (OPRT_NOT_FOUND == rt) {
        PR_DEBUG("No cached version info, syncing version to cloud.");
    } else if (OPRT_OK != rt) {
        PR_WARN("Read cached version info failed:%d, syncing version to cloud.", rt);
    }

    /* Compare the version info changed? */
    if (readbuf && readlen == version_len && memcmp(version_buffer, readbuf, version_len) == 0) {
        PR_DEBUG("The version unchanged, don't need sync.");
        core_free((uint8_t *)readbuf);
        core_free(version_buffer);
        return OPRT_OK;
    }

    /* Post version info to ATOP service */
    rt = atop_service_version_update_v41(client->activate.devid, client->activate.seckey, (const char *)version_buffer);
    core_free((uint8_t *)readbuf);
    if (rt != OPRT_OK) {
        core_free(version_buffer);
        return rt;
    }

    /* Save version info */
    rt = core_kv_set((const char *)version_key, (const uint8_t *)version_buffer, version_len);
    core_free(version_buffer);

    return rt;
}

/**
 * @brief Updates the version of the Tuya IoT extension modules.
 *
 * This function is used to update the version of the Tuya IoT extension
 * modules.
 *
 * @param client Pointer to the Tuya IoT client structure.
 * @param version The new version to be updated.
 *
 * @return int Returns 0 on success, or a negative error code on failure.
 */
int tuya_iot_extension_modules_version_update(tuya_iot_client_t *client, const char *version)
{
    if (client == NULL || version == NULL || version[0] == '\0') {
        return OPRT_INVALID_PARM;
    }

    client->config.modules = version;
    return tuya_iot_version_update_sync(client);
}

/**
 * Retrieves the device ID associated with the Tuya IoT client.
 *
 * @param client The Tuya IoT client.
 * @return The device ID as a null-terminated string.
 */
const char *tuya_iot_devid_get(tuya_iot_client_t *client)
{
    return (const char *)(client->activate.devid);
}

/**
 * Retrieves the local key associated with the Tuya IoT client.
 *
 * @param client The Tuya IoT client.
 * @return The local key as a null-terminated string.
 */
const char *tuya_iot_localkey_get(tuya_iot_client_t *client)
{
    return (const char *)(client->activate.localkey);
}

/**
 * Retrieves the secret key associated with the Tuya IoT client.
 *
 * @param client The Tuya IoT client.
 * @return The secret key as a null-terminated string.
 */
const char *tuya_iot_seckey_get(tuya_iot_client_t *client)
{
    return (const char *)(client->activate.seckey);
}

/**
 * Retrieves the timezone associated with the Tuya IoT client.
 *
 * @param client The Tuya IoT client.
 * @return A pointer to a constant character string representing the timezone.
 */
const char *tuya_iot_timezone_get(tuya_iot_client_t *client)
{
    return (const char *)(client->activate.timezone);
}

/**
 * @brief Retrieves the Tuya IoT client.
 *
 * This function returns a pointer to the Tuya IoT client structure.
 *
 * @return A pointer to the Tuya IoT client structure.
 */
tuya_iot_client_t *tuya_iot_client_get(void)
{
    if (!s_runtime.mutex || core_mutex_lock(s_runtime.mutex) != OPRT_OK) {
        return NULL;
    }
    tuya_iot_client_t *client = s_runtime.client;
    core_mutex_unlock(s_runtime.mutex);
    return client;
}

/**
 * @brief Checks if the device is connected to the Tuya IoT cloud.
 *
 * @return true if the device is connected to the Tuya IoT cloud, false
 * otherwise.
 */
bool tuya_iot_is_connected(void)
{
    tuya_iot_client_t *client = tuya_iot_client_get();
    return client && tuya_mqtt_connected(&client->mqctx);
}

uint32_t tuya_iot_mqtt_conn_epoch(void)
{
    tuya_iot_client_t *client = tuya_iot_client_get();
    return client ? tuya_mqtt_conn_epoch(&client->mqctx) : 0;
}

/**
 * @brief Dispatches an event for the Tuya IoT client.
 *
 * This function is responsible for dispatching an event for the Tuya IoT
 * client.
 *
 * @param client A pointer to the Tuya IoT client.
 * @return An integer value indicating the status of the event dispatching.
 */
int tuya_iot_dispatch_event(tuya_iot_client_t *client)
{
    return iot_dispatch_event(client);
}
