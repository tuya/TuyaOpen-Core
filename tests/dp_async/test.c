/**
 * @file test.c
 * @brief Host tests for DP report ownership, ordering and lifecycle.
 * @copyright Copyright (c) 2026 Tuya Inc. All Rights Reserved.
 */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Only the LAN data path uses these stubs. The MQTT wake test uses real sockets. */
#define core_net_send      lan_test_send
#define core_net_get_errno lan_test_errno

/* Drive the production queue consumers directly, without starting services. */
#include "mqtt_service.c"
#include "tuya_iot.c"
#include "dp_schema.c"
#include "tuya_lan.c"
#include "lan_sock.c"
#include "ble_mgr.c"

static tuya_iot_client_t client;
static SYS_TIME_T now;
static int retries;
static TIME_MS sync_due;
static WORKQUEUE_CB sync_cb;
static WORKQUEUE_CB worker;
static void *work_arg;
static int schedule_ret, command_ret;
static WORKQUEUE_CB dispatch;
static void *command;
static int echoes;

void *core_malloc(size_t size) { return malloc(size); }
void *core_calloc(size_t n, size_t size) { return calloc(n, size); }
void core_free(void *ptr) { free(ptr); }
SYS_TIME_T core_system_get_millisecond(void) { return now; }
TIME_T core_time_get_posix(void) { return 12345; }
static unsigned slept_ms;
void core_system_sleep(uint32_t ms)
{
    slept_ms += ms;
    now += ms;
}
void core_log_hex_dump(CORE_LOG_LEVEL_E level, const char *file, int line, const char *title, uint8_t width,
                       uint8_t *buf, uint16_t size) {}
int core_log_print_secure(BOOL_T constant, CORE_LOG_LEVEL_E level, const char *file, int line, const char *fmt, ...)
{
    return 0;
}

int core_mutex_create_init(MUTEX_HANDLE *lock)
{
    pthread_mutex_t *m = malloc(sizeof(*m));
    assert(m && !pthread_mutex_init(m, NULL));
    *lock = (MUTEX_HANDLE)m;
    return OPRT_OK;
}
int core_mutex_lock(MUTEX_HANDLE lock) { return pthread_mutex_lock((pthread_mutex_t *)lock); }
int core_mutex_unlock(MUTEX_HANDLE lock) { return pthread_mutex_unlock((pthread_mutex_t *)lock); }
int core_mutex_release(MUTEX_HANDLE lock)
{
    assert(!pthread_mutex_destroy((pthread_mutex_t *)lock));
    free(lock);
    return OPRT_OK;
}

int core_workq_init_delayed(WORKQ_SERVICE_E service, WORKQUEUE_CB cb, void *arg, DELAYED_WORK_HANDLE *handle)
{
    assert(service == WORKQ_HIGHTPRI && arg == &client && !sync_cb);
    sync_cb = cb;
    *handle = (DELAYED_WORK_HANDLE)&retries;
    return OPRT_OK;
}
int core_workq_start_delayed(DELAYED_WORK_HANDLE handle, TIME_MS ms, LOOP_TYPE type)
{
    assert(handle == (DELAYED_WORK_HANDLE)&retries && type == LOOP_ONCE);
    sync_due = ms;
    ++retries;
    return OPRT_OK;
}
int core_workq_cancel_delayed(DELAYED_WORK_HANDLE handle)
{
    assert(handle == (DELAYED_WORK_HANDLE)&retries);
    sync_due = 0;
    sync_cb = NULL;
    return OPRT_OK;
}
int core_workq_schedule(WORKQ_SERVICE_E service, WORKQUEUE_CB cb, void *arg)
{
    if (service == WORKQ_HIGHTPRI) {
        if (command_ret) {
            return command_ret;
        }
        assert(!dispatch);
        dispatch = cb;
        command = arg;
        return OPRT_OK;
    }
    assert(service == WORKQ_SYSTEM);
    if (!schedule_ret) {
        worker = cb;
        work_arg = arg;
    }
    return schedule_ret;
}
void tuya_dev_evt_notify(DEV_EVT_E event, DEV_ACTION_E action, void *ctx) {}

static int writes, lan_writes, ble_writes;
static unsigned write_ms;
void test_mqtt_window(void);
static bool fail_write;
static bool stall_write, stall_radio;
static int radio_frames;
static bool radio_data[BLE_DP_QUEUE_SIZE + 1];
static bool stall_pack;
static pthread_barrier_t entered, resume;
static char sent[96][192];
static uint8_t qos_log[96];

int tuya_pack_protocol_data(DP_CMD_TYPE_E cmd, const char *src, uint32_t pro, uint8_t *key, char **out, uint32_t *len)
{
    if (cmd == DP_CMD_LAN) {
        assert(strstr(src, "switch") != NULL);
        if (lan_writes == LAN_DP_QUEUE_SIZE) {
            assert(strstr(src, "YWJj")); /* Base64 of the raw snapshot */
        } else {
            assert(strstr(src, lan_writes % 2 ? ":true" : ":false"));
        }
    }
    if (stall_pack && cmd == DP_CMD_MQ) {
        pthread_barrier_wait(&entered);
        pthread_barrier_wait(&resume);
    }
    *out = strdup(src);
    *len = strlen(src);
    return OPRT_OK;
}

uint16_t mqtt_client_publish(void *handle, const char *topic, const uint8_t *data, size_t len, uint8_t qos)
{
    assert(!pthread_mutex_trylock((pthread_mutex_t *)client.mqctx.publish_mutex));
    core_mutex_unlock(client.mqctx.publish_mutex);
    if (stall_write) {
        pthread_barrier_wait(&entered);
        pthread_barrier_wait(&resume);
    }
    if (fail_write) {
        return 0;
    }
    assert(writes < 96 && len < sizeof(sent[0]));
    memcpy(sent[writes], data, len);
    sent[writes][len] = 0;
    qos_log[writes] = qos;
    now += write_ms;
    return ++writes;
}

int lpv35_frame_buffer_size_get(lpv35_frame_object_t *frame) { return frame->data_len; }
int lpv35_frame_serialize(const uint8_t *key, int keylen, const lpv35_frame_object_t *in, uint8_t *out, int *len)
{
    memcpy(out, in->data, in->data_len);
    *len = in->data_len;
    return OPRT_OK;
}
static int slow_attempts;
static TUYA_ERRNO send_error;
static unsigned short_write;
static uint8_t slow_bytes[4096];
static size_t slow_len, fast_len;
static uint8_t fast_bytes[4096];
static int live_fd = -1;
static unsigned live_reads;

TUYA_ERRNO core_net_send(int fd, const void *buf, uint32_t n)
{
    assert(n > 0);
    if (fd == live_fd) {
        int rc = send(fd, buf, n, 0);
        if (rc < 0) {
            assert(errno == EAGAIN || errno == EWOULDBLOCK);
            send_error = UNW_EAGAIN;
        }
        return rc;
    }
    if (fd == 8) {
        ++slow_attempts;
        if (send_error) {
            return -1;
        }
        if (short_write && n > short_write) {
            n = short_write;
        }
        assert(slow_len + n <= sizeof(slow_bytes));
        memcpy(slow_bytes + slow_len, buf, n);
        slow_len += n;
        return n;
    }
    assert(fd == 7 && fast_len + n <= sizeof(fast_bytes));
    memcpy(fast_bytes + fast_len, buf, n);
    fast_len += n;
    ++lan_writes;
    return n;
}
TUYA_ERRNO core_net_get_errno(void) { return send_error; }

int uni_random_bytes(unsigned char *out, size_t len) { return 0; }
uint8_t tuya_ble_encryption(ble_crypto_param_t *p, uint8_t mode, uint8_t *iv, uint8_t *in, uint32_t len,
                            uint32_t *out_len, uint8_t *out)
{
    assert(len >= 17);
    if (stall_radio) {
        assert(radio_frames < BLE_DP_QUEUE_SIZE + 1);
        radio_data[radio_frames++] = in[len - 3];
    } else if (ble_writes == 0) {
        assert(in[len - 3] == 1); /* Switch turned on */
    } else {
        assert(!memcmp(in + len - 5, "abc", 3));
    }
    memset(out, 0, len); /* Simulate a radio frame, without real credentials. */
    *out_len = len;
    return 0;
}
int core_ble_server_common_send(CORE_BLE_DATA_T *data)
{
    assert(data->len && pthread_mutex_trylock((pthread_mutex_t *)s_ble_send_lock) == EBUSY);
    ++ble_writes;
    if (stall_radio && radio_frames == 1) {
        pthread_barrier_wait(&entered);
        pthread_barrier_wait(&resume);
        return OPRT_COM_ERROR;
    }
    return OPRT_OK;
}

static int report_switch(bool on)
{
    dp_obj_t dp = {.id = 1, .type = PROP_BOOL, .value.dp_bool = on};
    return tuya_iot_dp_obj_report(&client, NULL, &dp, 1, 0);
}

static void report_raw(void)
{
    dp_raw_t *raw = calloc(1, sizeof(*raw) + 3);
    raw->id = 3;
    raw->len = 3;
    memcpy(raw->data, "abc", 3);
    assert(!tuya_iot_dp_raw_report(&client, NULL, raw, 5000));
    free(raw);
}

void tuya_iot_dp_sync_process(void *data);
static unsigned int callbacks;
static SYS_TIME_T callback_time;
static void notify(int result, void *arg)
{
    assert(result == *(int *)arg);
    assert(!pthread_mutex_trylock((pthread_mutex_t *)client.mqctx.publish_mutex));
    core_mutex_unlock(client.mqctx.publish_mutex);
    callback_time = now;
    ++callbacks;
}

/* Reproduce the Switch Demo handler for commands already received by MQTT. */
static void echo_switch(tuya_iot_client_t *iot, tuya_event_msg_t *event)
{
    assert(event->id == TUYA_EVENT_DP_RECEIVE_OBJ);
    dp_obj_recv_t *obj = event->value.dpobj;
    assert(!tuya_iot_dp_obj_report(iot, obj->devid, obj->dps, obj->dpscnt, 0));
    ++echoes;
}

static void receive_switch(bool on)
{
    cJSON *root = cJSON_Parse(on ? "{\"data\":{\"dps\":{\"1\":true}}}" : "{\"data\":{\"dps\":{\"1\":false}}}");
    tuya_protocol_event_t event = {.root_json = root, .data = cJSON_GetObjectItem(root, "data"), .user_data = &client};
    mqtt_service_dp_receive_on(&event);
    cJSON_Delete(root);
    assert(dispatch);
}

static void process_switch(void)
{
    dispatch(command);
    dispatch = NULL;
    command = NULL;
}

static void *cloud_writer(void *arg)
{
    mqtt_publish_drain(arg);
    return NULL;
}

static void test_mqtt(dp_schema_t *schema)
{
    tuya_mqtt_context_t *mq = &client.mqctx;
    int timeout = OPRT_TIMEOUT;
    int success = OPRT_OK;
    char json[] = "{\"1\":true}";
    assert(!tuya_iot_dp_report_json(&client, json));
    json[2] = '9';
    assert(!tuya_iot_dp_report_json_with_notify(&client, json, NULL, notify, &success, 500));
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &timeout, 50));
    assert(!writes);
    mqtt_publish_drain(mq);
    assert(writes == 3 && mq->publish_count == 2);
    assert(strstr(sent[0], "\"1\":true") && strstr(sent[1], "\"9\":true"));
    assert(qos_log[0] == MQTT_QOS_0 && qos_log[1] == MQTT_QOS_1);
    mqtt_client_puback_cb(NULL, 2, mq);
    now = 55;
    mqtt_publish_drain(mq);
    assert(callbacks == 2 && !mq->publish_count);

    /* Block a write, reconnect and replay. No old state may overtake the final one. */
    assert(!report_switch(true) && !report_switch(false));
    fail_write = true;
    mqtt_publish_drain(mq);
    assert(writes == 3 && mq->publish_count == 2);
    fail_write = false;
    mqtt_publish_drain(mq);
    assert(strstr(sent[3], ":true") && strstr(sent[4], ":false"));
    mqtt_client_disconnected_cb(NULL, mq);
    assert(tuya_iot_dp_report_json(&client, json) != 0);
    MQTT_BUMP_CONN_EPOCH(mq);
    mq->is_connected = true;
    mqtt_client_puback_cb(NULL, 5, mq); /* Old session cannot complete OFF. */
    assert(mq->publish_count == 2);
    mqtt_publish_drain(mq);
    assert(writes == 6 && strstr(sent[5], ":false"));
    assert(schema->node[0].pv_stat == PV_STAT_LOCAL);
    mqtt_client_puback_cb(NULL, 6, mq);
    assert(schema->node[0].pv_stat == PV_STAT_CLOUD);
    assert(!mq->publish_count);

    int base = writes;
    for (int i = 0; i < MQTT_PUBLISH_QUEUE_MAX; ++i) {
        assert(!report_switch(i % 2));
    }
    assert(report_switch(false) == OPRT_EXCEED_UPPER_LIMIT);
    assert(retries == 1 && writes == base);
    tuya_iot_dp_sync_process(&client);
    assert(retries == 2);
    for (int i = 0; i < MQTT_PUBLISH_QUEUE_MAX; ++i) {
        if (writes == base + i) {
            mqtt_publish_drain(mq);
            assert(writes == base + i + MQTT_PUBLISH_BATCH_MAX);
        }
        assert(strstr(sent[base + i], i % 2 ? ":true" : ":false"));
        mqtt_client_puback_cb(NULL, base + i + 1, mq);
    }
    assert(!mq->publish_count && schema->node[0].pv_stat == PV_STAT_LOCAL);
    tuya_iot_dp_sync_process(&client);
    mqtt_publish_drain(mq);
    assert(strstr(sent[writes - 1], ":false"));
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(schema->node[0].pv_stat == PV_STAT_CLOUD);
    tuya_iot_dp_sync_process(&client);
    assert(!mq->publish_count && retries == 2);

    assert(!report_switch(true));
    mq->manual_disconnect = true;
    mqtt_publish_list_clear(mq, OPRT_COM_ERROR);
    assert(retries == 2 && !mq->publish_count);
    mq->manual_disconnect = false;

    /* The second switch command must return while the first write is stalled. */
    pthread_t writer;
    assert(!pthread_barrier_init(&entered, NULL, 2));
    assert(!pthread_barrier_init(&resume, NULL, 2));
    client.config.event_handler = echo_switch;
    receive_switch(true);
    process_switch();
    receive_switch(false);
    stall_write = true;
    assert(!pthread_create(&writer, NULL, cloud_writer, mq));
    pthread_barrier_wait(&entered);
    process_switch();
    assert(echoes == 2 && mq->publish_count == 2);
    pthread_barrier_wait(&resume);
    assert(!pthread_join(writer, NULL));
    stall_write = false;
    pthread_barrier_destroy(&entered);
    pthread_barrier_destroy(&resume);
    puts("PASS Switch Demo echo: second queued command handled while first MQTT write is blocked");
    mqtt_publish_drain(mq);
    assert(strstr(sent[writes - 2], ":true") && strstr(sent[writes - 1], ":false"));
    mqtt_client_puback_cb(NULL, writes - 1, mq);
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(!mq->publish_count && !mq->publish_users);
    int before_raw = writes;
    report_raw();
    assert(writes == before_raw);
    mqtt_publish_drain(mq);
    assert(writes == before_raw + 1 && strstr(sent[writes - 1], "YWJj"));
    mqtt_client_puback_cb(NULL, writes, mq);

    /* Even one slow write must leave a receive turn for the preceding ACK. */
    write_ms = 500;
    int before_slow = writes;
    for (int i = 0; i < 10; ++i) {
        /* The last write ends exactly at the exclusive deadline. */
        int *expected = i == 9 ? &timeout : &success;
        assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, expected, 5000));
    }
    for (int i = 1; i <= 10; ++i) {
        mqtt_publish_drain(mq);
        assert(writes == before_slow + i);
        mqtt_client_puback_cb(NULL, writes, mq);
    }
    assert(callbacks == 12 && !mq->publish_count);
    /* Short writes consume a cumulative budget, independent of QoS. */
    write_ms = MQTT_PUBLISH_BATCH_MS / 2;
    for (int i = 0; i < 3; ++i) {
        assert(!tuya_iot_dp_report_json(&client, json));
    }
    mqtt_publish_drain(mq);
    assert(mq->publish_count == 1);
    mqtt_publish_drain(mq);
    assert(!mq->publish_count);
    write_ms = 0;
    mq->is_connected = false;
    puts("PASS MQTT: deferred QoS 0/1, FIFO, ACK, timeout, reconnect, saturation, retry, stop");
}

/* Exercise the service-to-wrapper notification after queue insertion. */
void test_queue_wake(void *handle, pthread_t receiver)
{
    tuya_mqtt_context_t *mq = &client.mqctx;
    mq->mqtt_client = handle;
    mq->is_connected = true;
    int base = writes;
    for (int i = 0; i < 3; i++) {
        assert(!tuya_iot_dp_report_json(&client, i == 1 ? "{\"1\":true}" : "{\"1\":false}"));
        /* Force the second and third reports into the gap after the first
         * wake but before the next drain. All three must remain in order. */
        if (!i) {
            assert(!pthread_join(receiver, NULL));
        }
    }
    assert(writes == base && mq->publish_count == 3);
    mqtt_publish_drain(mq);
    assert(writes == base + 3 && !mq->publish_count && !mq->publish_users);
    assert(strstr(sent[base], ":false") && strstr(sent[base + 1], ":true") && strstr(sent[base + 2], ":false"));
    mq->mqtt_client = NULL;
    mq->is_connected = false;
}

static void expire_sync_timer(void)
{
    assert(sync_due && sync_cb);
    now += sync_due;
    sync_due = 0;
    sync_cb(&client);
}

static void test_sync_reconnect(dp_schema_t *schema)
{
    tuya_mqtt_context_t *mq = &client.mqctx;
    core_mutex_create_init(&s_dp_lock);
    assert(!tuya_queue_create(LAN_DP_QUEUE_SIZE, sizeof(char *), &s_dp_queue));
    s_dp_clients = 1;
    /* A new activation must not retain the previous timer or callback. */
    client.is_activated = false;
    tuya_iot_dp_sync_stop(&client);
    assert(!client.dp_sync_work && !sync_cb && !sync_due);
    client.is_activated = true;
    schema->report_generation = UINT32_MAX; /* Wrap must skip the reserved generation. */
    /* Before first MQTT initialization, then again during an explicit restart.
     * No further panel input should be needed to get the latest value online. */
    for (int restart = 0; restart < 2; ++restart) {
        int before = writes;
        mq->is_inited = restart;
        mq->manual_disconnect = restart;
        mq->is_connected = false;
        assert(!report_switch(!restart));
        assert(schema->node[0].report_generation != 0);
        assert(sync_due == 5000);
        expire_sync_timer();
        assert(!sync_due && !mq->publish_count && dp_schema_has_pending_reports(schema));
        mq->is_inited = true;
        mq->manual_disconnect = false;
        mq->is_connected = true;
        tuya_iot_dp_on_connected(&client);
        expire_sync_timer();
        mqtt_publish_drain(mq);
        assert(writes == before + 1 && strstr(sent[before], restart ? "\"1\":false" : "\"1\":true"));
        assert(!strstr(sent[before], "\"2\":")); /* Never assigned, must not invent a default. */
        mqtt_client_puback_cb(NULL, writes, mq);
        tuya_iot_dp_on_connected(&client);
        assert(!sync_due && !dp_schema_has_pending_reports(schema));
    }
    s_dp_clients = 0;
    lan_dp_discard_locked();
    tuya_queue_release(s_dp_queue);
    s_dp_queue = NULL;
    core_mutex_release(s_dp_lock);
    s_dp_lock = NULL;
    puts("PASS DP sync: first connection, explicit restart, no invalid or acknowledged values");
}

static void *retry_report(void *arg)
{
    tuya_iot_dp_sync_process(arg);
    return NULL;
}

static void test_sync_order(dp_schema_t *schema)
{
    tuya_mqtt_context_t *mq = &client.mqctx;
    int before = writes;
    mq->is_connected = false;
    dp_obj_t values[] = {{.id = 1, .type = PROP_BOOL, .value.dp_bool = true},
                         {.id = 2, .type = PROP_BOOL, .value.dp_bool = true}};
    assert(!tuya_iot_dp_obj_report(&client, NULL, values, 2, 0));
    mq->is_connected = true;
    /* Preempt the old two-DP packet after its snapshot but before admission. */
    pthread_t retry;
    assert(!pthread_barrier_init(&entered, NULL, 2));
    assert(!pthread_barrier_init(&resume, NULL, 2));
    stall_pack = true;
    assert(!pthread_create(&retry, NULL, retry_report, &client));
    pthread_barrier_wait(&entered);
    stall_pack = false;
    assert(!report_switch(false));
    pthread_barrier_wait(&resume);
    assert(!pthread_join(retry, NULL));
    pthread_barrier_destroy(&entered);
    pthread_barrier_destroy(&resume);
    /* The stale packet must not follow the new OFF. The other field is
     * rebuilt on retry, without replaying the already confirmed switch. */
    assert(mq->publish_count == 1 && !mq->publish_users);
    mqtt_publish_drain(mq);
    assert(writes == before + 1 && strstr(sent[before], "\"1\":false"));
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(schema->node[0].pv_stat == PV_STAT_CLOUD && !schema->node[0].prop.prop_bool.value);
    expire_sync_timer();
    mqtt_publish_drain(mq);
    assert(writes == before + 2 && strstr(sent[before + 1], "\"2\":true") && !strstr(sent[before + 1], "\"1\":"));
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(!dp_schema_has_pending_reports(schema) && !mq->publish_count && !sync_due);
    /* A received command is not an application confirmation. */
    client.config.event_handler = NULL;
    receive_switch(true);
    process_switch();
    tuya_iot_dp_on_connected(&client);
    assert(!sync_due && !dp_schema_has_pending_reports(schema));
    mq->is_connected = false;
    puts("PASS DP sync: racing snapshot rejected, unrelated field recovered, unreported command excluded");
}

static void test_command_rejection(void)
{
    command_ret = OPRT_EXCEED_UPPER_LIMIT;
    for (int i = 0; i < 16; ++i) {
        cJSON *root = cJSON_Parse("{\"data\":{\"dps\":{\"1\":true}}}");
        tuya_protocol_event_t ev = {.root_json = root, .data = cJSON_GetObjectItem(root, "data"), .user_data = &client};
        mqtt_service_dp_receive_on(&ev);
        cJSON_Delete(root);
        assert(!dispatch && !command);
        /* Direct callers retain ownership if the command could not be queued. */
        cJSON *data = cJSON_Parse("{\"dps\":{\"1\":false}}");
        assert(tuya_iot_dp_parse(&client, DP_CMD_BT, data) == command_ret);
        cJSON_Delete(data);
    }
    command_ret = 0;
    assert(!tuya_iot_is_connected() && !tuya_ble_is_connected() && !tuya_lan_is_connected());
    dp_raw_t *raw = calloc(1, sizeof(*raw) + 1);
    raw->id = 3;
    raw->len = 1;
    assert(tuya_iot_dp_raw_report(&client, NULL, raw, 5000) == OPRT_RESOURCE_NOT_READY);
    free(raw);
    puts("PASS DP commands: rejected work releases messages and preserves caller ownership");
}

static void test_replay_order(dp_schema_t *schema)
{
    tuya_mqtt_context_t *mq = &client.mqctx;
    mq->is_connected = true;
    /* Only the newer OFF was acknowledged. Replaying the older mixed
     * packet would undo it on the broker. DP 2 still needs to be sent. */
    dp_obj_t values[] = {{.id = 1, .type = PROP_BOOL, .value.dp_bool = true},
                         {.id = 2, .type = PROP_BOOL, .value.dp_bool = true}};
    assert(!tuya_iot_dp_obj_report(&client, NULL, values, 2, 0));
    assert(!report_switch(false));
    mqtt_publish_drain(mq);
    assert(mq->publish_count == 2);
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(schema->node[0].pv_stat == PV_STAT_CLOUD);
    int before = writes;
    mqtt_client_disconnected_cb(NULL, mq);
    MQTT_BUMP_CONN_EPOCH(mq);
    mq->is_connected = true;
    tuya_iot_dp_on_connected(&client);
    mqtt_publish_drain(mq);
    assert(writes == before && !mq->publish_count);
    expire_sync_timer();
    mqtt_publish_drain(mq);
    assert(writes == before + 1 && !strstr(sent[before], "\"1\":") && strstr(sent[before], "\"2\":true"));
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(!mq->publish_count && !dp_schema_has_pending_reports(schema));
    mq->is_connected = false;
    puts("PASS reconnect: newer ACK preserved, mixed snapshot rebuilt");
}

static void test_interrupted_batch(void)
{
    /* An in-progress write belongs after the previous unacknowledged
     * publish even if disconnect happens while it is outside the list. */
    tuya_mqtt_context_t *mq = &client.mqctx;
    int success = OPRT_OK;
    unsigned before = callbacks;
    mq->is_connected = true;
    assert(!tuya_iot_dp_report_json_async(&client, "{\"1\":1}", NULL, notify, &success, 5000));
    mqtt_publish_drain(mq);
    int first = writes;
    assert(!tuya_iot_dp_report_json_async(&client, "{\"1\":2}", NULL, notify, &success, 5000));
    pthread_t writer;
    assert(!pthread_barrier_init(&entered, NULL, 2));
    assert(!pthread_barrier_init(&resume, NULL, 2));
    stall_write = true;
    assert(!pthread_create(&writer, NULL, cloud_writer, mq));
    pthread_barrier_wait(&entered);
    assert(!tuya_iot_dp_report_json_async(&client, "{\"1\":3}", NULL, notify, &success, 5000));
    mqtt_client_disconnected_cb(NULL, mq);
    pthread_barrier_wait(&resume);
    assert(!pthread_join(writer, NULL));
    stall_write = false;
    pthread_barrier_destroy(&entered);
    pthread_barrier_destroy(&resume);
    assert(writes == first + 1 && mq->publish_count == 3);
    MQTT_BUMP_CONN_EPOCH(mq);
    mq->is_connected = true;
    mqtt_client_puback_cb(NULL, first, mq);
    assert(callbacks == before);
    mqtt_publish_drain(mq);
    assert(writes == first + 4);
    assert(strstr(sent[writes - 3], ":1}") && strstr(sent[writes - 2], ":2}") && strstr(sent[writes - 1], ":3}"));
    for (int i = 0; i < 3; ++i) {
        mqtt_client_puback_cb(NULL, writes - i, mq);
    }
    assert(callbacks == before + 3 && !mq->publish_count && !mq->publish_users);
    mq->is_connected = false;
    puts("PASS MQTT: interrupted write preserves FIFO and callback ownership across sessions");
}

static void test_publish_deadlines(void)
{
    tuya_mqtt_context_t *mq = &client.mqctx;
    const char *json = "{\"1\":true}";
    int timeout = OPRT_TIMEOUT, success = OPRT_OK;
    unsigned before = callbacks;
    mq->is_connected = true;
    fail_write = true;
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &success, 5000));
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &timeout, 50));
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, NULL, NULL, 40));
    assert(mqtt_publish_drain(mq) == now + 40);
    now += 49;
    assert(mqtt_publish_drain(mq) == now + 1);
    assert(callbacks == before && mq->publish_count == 2);
    ++now;
    mqtt_publish_drain(mq);
    assert(callbacks == before + 1 && mq->publish_count == 1);
    fail_write = false;
    mqtt_publish_drain(mq);
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(callbacks == before + 2 && !mq->publish_count);

    /* An ACK just before the deadline still succeeds. */
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &success, 50));
    mqtt_publish_drain(mq);
    now += 49;
    mqtt_client_puback_cb(NULL, writes, mq);
    assert(callbacks == before + 3 && !mq->publish_count);
    before = callbacks;

    /* A late ACK and the next drain must agree on expiry and complete once. */
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &timeout, 50));
    mqtt_publish_drain(mq);
    now += 50;
    mqtt_client_puback_cb(NULL, writes, mq);
    mqtt_client_puback_cb(NULL, writes, mq);
    mqtt_publish_drain(mq);
    assert(callbacks == before + 1 && !mq->publish_count);
    /* One slow write crosses its own deadline. The late ACK is harmless. */
    write_ms = 60;
    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &timeout, 50));
    mqtt_publish_drain(mq);
    write_ms = 0;
    assert(callbacks == before + 2 && !mq->publish_count);
    mqtt_client_puback_cb(NULL, writes, mq);

    assert(!tuya_iot_dp_report_json_async(&client, json, NULL, notify, &timeout, 37));
    mq->is_connected = false;
    SYS_TIME_T start = now;
    mqtt_reconnect_wait(mq, 450);
    assert(now == start + 450 && callback_time == start + 37);
    assert(callbacks == before + 3 && !mq->publish_count);
    puts("PASS MQTT deadlines: blocked head, QoS 0, late ACK, slow write and reconnect backoff");
}

static void read_command(int fd)
{
    char c;
    assert(recv(fd, &c, 1, MSG_DONTWAIT) == 1 && c == 'c');
    assert(tuya_lan_tx_poll(fd, false)); /* New input precedes the pending write. */
    ++live_reads;
}

static void test_lan_select(lan_session_t *session)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    session->fd = live_fd = pair[0];
    assert(!core_net_set_block(live_fd, false));
    sloop_sock_t readers[LAN_UDP_READER_CNT + CLIENT_LMT] = {0};
    LAN_SLOOP_S loop = {.readers = readers};
    g_sloop = &loop;
    for (unsigned i = 0; i < __ty_sock_get_reader_num(); ++i) {
        readers[i].sock = -1;
    }
    readers[0].sock = live_fd;
    readers[0].read = read_command;

    char buf[4096] = {0};
    while (send(live_fd, buf, sizeof(buf), 0) > 0) {}
    assert(errno == EAGAIN || errno == EWOULDBLOCK);
    assert(!lan_send(session, 0, FRM_TP_HB, 0, (uint8_t *)"x", 1, false));
    for (unsigned i = 0; i < 2; ++i) {
        if (i) {
            while (recv(pair[1], buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
        }
        assert(send(pair[1], "c", 1, 0) == 1);
        TUYA_FD_SET_T r, w, e;
        core_net_fd_zero(&r);
        core_net_fd_zero(&w);
        core_net_fd_zero(&e);
        __sock_table_set_fds(&r, &w, &e);
        assert(core_net_fd_isset(live_fd, &w));
        assert(core_net_select(live_fd + 1, &r, &w, &e, 100) > 0);
        assert(!!core_net_fd_isset(live_fd, &w) == i);
        __sock_dispatch(&r, &w, &e);
        assert(live_reads == i + 1 && tuya_lan_tx_poll(live_fd, false) == !i);
    }
    assert(recv(pair[1], buf, sizeof(buf), MSG_DONTWAIT) == sizeof(lpv35_plaintext_data_t) + 1);
    assert(buf[sizeof(lpv35_plaintext_data_t)] == 'x');
    close(pair[0]);
    close(pair[1]);
    g_sloop = NULL;
    live_fd = -1;
    lan_session_free(session);
}

static void test_lan_backpressure(void)
{
    lan_session_t sessions[] = {{.active = true, .fd = 8, .secret_key = {1}},
                                {.active = true, .fd = 7, .secret_key = {1}}};
    lan_cfg_t cfg = {.client_num = 2};
    lan_mgr_t lan = {.fd_num = 2, .session = sessions, .cfg = &cfg, .iot_client = &client};
    s_lan_mgr = &lan;
    core_mutex_create_init(&lan.mutex);
    core_mutex_create_init(&s_dp_lock);
    assert(!tuya_queue_create(LAN_DP_QUEUE_SIZE, sizeof(char *), &s_dp_queue));
    lan_dp_clients_update(&lan);
    lan_writes = 0;
    fast_len = 0;
    for (int i = 0; i < LAN_DP_QUEUE_SIZE; ++i) {
        assert(!report_switch(i % 2));
    }
    unsigned before = slept_ms;
    send_error = UNW_EAGAIN;
    assert(tuya_lan_dp_report_flush());
    assert(slept_ms == before && slow_attempts == 1 && !sessions[0].fault);
    while (tuya_lan_dp_report_flush()) {}
    assert(lan_writes == LAN_DP_QUEUE_SIZE && slow_attempts == 1);
    assert(tuya_lan_tx_poll(8, false) && !tuya_lan_tx_poll(7, false));
    send_error = UNW_EINTR;
    assert(tuya_lan_tx_poll(8, true));
    send_error = 0;
    short_write = 3;
    assert(tuya_lan_tx_poll(8, true) && slow_len == 3);
    for (int i = 0; i < 2; ++i) {
        assert(!lan_send(&sessions[i], 0, FRM_TP_HB, 0, NULL, 0, false));
    }
    short_write = 0;
    for (int i = 0; i < LAN_DP_QUEUE_SIZE && tuya_lan_tx_poll(8, true); ++i) {}
    assert(!tuya_lan_tx_poll(8, false) && !sessions[0].tx_bytes);
    assert(slow_len == fast_len && !memcmp(slow_bytes, fast_bytes, fast_len));
    assert(sessions[0].sequence_out == sessions[1].sequence_out && slept_ms == before);

    /* Only the peer that exhausts its backlog is disconnected. */
    send_error = UNW_EAGAIN;
    uint8_t payload[2048] = {0};
    for (int i = 0; i < 3; ++i) {
        assert(!lan_send(sessions, 0, FRM_TP_STAT_REPORT, 0, payload, sizeof(payload), false));
    }
    assert(lan_send(sessions, 0, FRM_TP_STAT_REPORT, 0, payload, sizeof(payload), false) == OPRT_EXCEED_UPPER_LIMIT);
    assert(sessions[0].fault && !sessions[0].tx_head && !sessions[0].tx_bytes && s_dp_clients == 1);
    lan_session_free(sessions);
    sessions[0].fd = 8;
    sessions[0].active = true;
    assert(!lan_send(sessions, 0, FRM_TP_HB, 0, NULL, 0, false) && sessions[0].tx_head);
    lan_session_free(sessions);
    assert(sessions[0].fd == -1 && !sessions[0].tx_head && !sessions[0].tx_bytes);
    test_lan_select(&sessions[1]);
    send_error = 0;
    tuya_queue_release(s_dp_queue);
    s_dp_queue = NULL;
    s_lan_mgr = NULL;
    core_mutex_release(lan.mutex);
    core_mutex_release(s_dp_lock);
    s_dp_lock = NULL;
    puts("PASS LAN: slow peer isolation, ordered short writes, capacity and full-duplex select");
}

static void test_lan(void)
{
    lan_session_t session = {.active = true, .fd = 7, .secret_key = {1}};
    lan_cfg_t cfg = {.client_num = 1};
    lan_mgr_t lan = {.fd_num = 1, .session = &session, .cfg = &cfg, .iot_client = &client};
    s_lan_mgr = &lan;
    core_mutex_create_init(&lan.mutex);
    core_mutex_create_init(&s_dp_lock);
    assert(!tuya_queue_create(LAN_DP_QUEUE_SIZE, sizeof(char *), &s_dp_queue));
    lan_dp_clients_update(&lan);
    /* Simulate the socket task holding the send lock throughout the burst. */
    core_mutex_lock(lan.mutex);
    for (int i = 0; i < LAN_DP_QUEUE_SIZE; ++i) {
        assert(!report_switch(i % 2));
    }
    assert(report_switch(true) == OPRT_EXCEED_UPPER_LIMIT);
    assert(!lan_writes);
    core_mutex_unlock(lan.mutex);
    assert(tuya_lan_dp_report_flush());
    assert(lan_writes == LAN_TX_BATCH);
    while (tuya_lan_dp_report_flush()) {}
    assert(lan_writes == LAN_DP_QUEUE_SIZE);
    report_raw();
    assert(lan_writes == LAN_DP_QUEUE_SIZE);
    tuya_lan_dp_report_flush();
    assert(!report_switch(false));
    session.active = false;
    lan_dp_clients_update(&lan);
    tuya_lan_dp_report_flush();
    assert(lan_writes == LAN_DP_QUEUE_SIZE + 1 && !tuya_lan_is_connected());
    tuya_queue_release(s_dp_queue);
    s_dp_queue = NULL;
    s_lan_mgr = NULL;
    core_mutex_release(lan.mutex);
    core_mutex_release(s_dp_lock);
    s_dp_lock = NULL;
    puts("PASS LAN: producer independent of socket lock, bounded queue, release on disconnect");
}

static void *radio_worker(void *arg)
{
    ble_dp_flush(arg);
    return NULL;
}

static void test_ble(void)
{
    tuya_ble_mgr_t ble = {.is_paired = true, .is_bound = &client.is_activated};
    s_ble_mgr = &ble;
    core_mutex_create_init(&s_ble_dp_lock);
    core_mutex_create_init(&s_ble_send_lock);
    assert(!tuya_queue_create(BLE_DP_QUEUE_SIZE, sizeof(ble_packet_t), &s_ble_dp_queue));
    s_ble_dp_ready = true;
    char value[] = "abc";
    dp_obj_t str = {.id = 2, .type = PROP_STR, .value.dp_str = value};
    dp_rept_in_t in = {.rept_type = T_OBJ_REPT, .dpscnt = 1, .dps = &str};
    schedule_ret = OPRT_COM_ERROR;
    assert(tuya_ble_dp_report(&in) == schedule_ret);
    schedule_ret = 0;
    core_mutex_lock(s_ble_send_lock);
    assert(!report_switch(true));
    assert(!tuya_ble_dp_report(&in));
    value[0] = 'X';
    report_raw();
    assert(worker && !ble_writes);
    core_mutex_unlock(s_ble_send_lock);
    worker(work_arg);
    assert(ble_writes == 3 && !s_ble_dp_scheduled);
    value[0] = 'a';
    for (int i = 0; i < BLE_DP_QUEUE_SIZE; ++i) {
        assert(!tuya_ble_dp_report(&in));
    }
    assert(tuya_ble_dp_report(&in) == OPRT_EXCEED_UPPER_LIMIT);
    worker(work_arg);
    assert(ble_writes == 7 && s_ble_dp_scheduled);
    void *stale = work_arg;
    ble_dp_stop(false);
    s_ble_dp_ready = true;
    assert(!tuya_ble_dp_report(&in));
    worker(stale);
    assert(ble_writes == 7);
    worker(work_arg);
    assert(ble_writes == 8);

    /* A busy radio must not stall producers. Fail the first transmission
     * and every reschedule, then drain exactly the accepted snapshots. */
    assert(!pthread_barrier_init(&entered, NULL, 2));
    assert(!pthread_barrier_init(&resume, NULL, 2));
    stall_radio = true;
    assert(!report_switch(false));
    pthread_t radio;
    assert(!pthread_create(&radio, NULL, radio_worker, work_arg));
    pthread_barrier_wait(&entered);
    for (int i = 1; i <= BLE_DP_QUEUE_SIZE; ++i) {
        assert(!report_switch(i % 2));
    }
    assert(report_switch(true) == OPRT_EXCEED_UPPER_LIMIT);
    schedule_ret = OPRT_COM_ERROR;
    pthread_barrier_wait(&resume);
    assert(!pthread_join(radio, NULL));
    pthread_barrier_destroy(&entered);
    pthread_barrier_destroy(&resume);
    stall_radio = false;
    schedule_ret = 0;
    assert(!s_ble_dp_scheduled && radio_frames == BLE_DP_QUEUE_SIZE + 1);
    for (int i = 0; i < radio_frames; ++i) {
        assert(radio_data[i] == i % 2);
    }
    puts("PASS BLE: stalled radio, failed send and reschedule, ordered recovery");
    ble_dp_stop(true);
    core_mutex_release(s_ble_dp_lock);
    core_mutex_release(s_ble_send_lock);
    s_ble_dp_lock = s_ble_send_lock = NULL;
    s_ble_mgr = NULL;
    puts("PASS BLE: deferred string/raw, overload, scheduling failure, stale work after reconnect");
}

int main(void)
{
    s_iot_client_solo = &client;
    client.is_activated = true;
    client.mqctx.is_connected = true;
    client.mqctx.is_inited = true;
    core_mutex_create_init(&client.mqctx.publish_mutex);
    strcpy(client.activate.devid, "switch");
    dp_schema_t *schema = calloc(1, sizeof(*schema) + 2 * sizeof(dp_node_t));
    core_mutex_create_init(&schema->mutex);
    strcpy(schema->devid, "switch");
    schema->num = 1;
    schema->node[0].desc.id = 1;
    schema->node[0].desc.type = T_OBJ;
    schema->node[0].desc.prop_tp = PROP_BOOL;
    schema->node[0].desc.trig = TRIG_DIRECT;
    s_dsmgr.schema_list[0] = schema;
    client.schema = schema;
    test_mqtt(schema);
    test_mqtt_window();
    schema->num = 2;
    schema->node[1].desc = schema->node[0].desc;
    schema->node[1].desc.id = 2;
    test_sync_reconnect(schema);
    test_sync_order(schema);
    test_command_rejection();
    test_replay_order(schema);
    test_lan();
    test_lan_backpressure();
    test_publish_deadlines();
    test_interrupted_batch();
    test_ble();
    client.is_activated = false;
    tuya_iot_dp_sync_stop(&client);
    tuya_iot_dp_on_connected(&client);
    assert(!sync_due && !sync_cb && !client.dp_sync_work);
    core_mutex_release(client.mqctx.publish_mutex);
    core_mutex_release(schema->mutex);
    free(schema);
    return 0;
}
