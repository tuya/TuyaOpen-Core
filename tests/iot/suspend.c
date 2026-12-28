/* Offline Linux lifecycle test. Use real IoT, event, MQTT service and MATOP
 * code. Replace the transport, storage, timer clock and LAN loop. */
#define TUYA_IOT_INTERNAL 1
#include <assert.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include "tuya_iot.h"
#include "tuya_iot_dp.h"
#include "tuya_mqtt_dispatch.h"
#include "tuya_device_meta.h"
#include "tuya_device_timer.h"
#include "mqtt_client_interface.h"
#include "core_event_info.h"
#include "core_workq_service.h"

static tuya_iot_client_t client;
static bool online, shared, upgrading, lan_running, pause_on_connect;
static int connections, disconnections, loops, suspended, resumed, inits, canceled;
static sem_t parked;
static bool observe_wait, fail_disconnect, meta_running;
static int full_syncs;
static bool dp_running;
static int suspend_events, resume_events;
static pthread_t driver;

/* Internal callbacks run inline in yield. They precede the application
 * notifications, even if additional yield calls are needed for LAN exit. */
static int on_suspend(void *data)
{
    assert(data == &client && pthread_equal(driver, pthread_self()));
    assert(!iot_work_begin());
    assert(!meta_running && !dp_running);
    assert(suspend_events == suspended);
    suspend_events++;
    return OPRT_OK;
}

static int on_resume(void *data)
{
    assert(data == &client && pthread_equal(driver, pthread_self()));
    assert(!tuya_iot_is_connected());
    resume_events++;
    return OPRT_OK;
}

int __wrap_core_workq_init_delayed(WORKQ_SERVICE_E service, WORKQUEUE_CB cb, void *data, DELAYED_WORK_HANDLE *out)
{
    *out = (DELAYED_WORK_HANDLE)(service == WORKQ_SYSTEM ? &meta_running : &dp_running);
    return OPRT_OK;
}
int __wrap_core_workq_start_delayed(DELAYED_WORK_HANDLE h, TIME_MS interval, LOOP_TYPE type)
{
    assert(interval == 5000);
    assert((h == (DELAYED_WORK_HANDLE)&meta_running && type == LOOP_CYCLE) ||
           (h == (DELAYED_WORK_HANDLE)&dp_running && type == LOOP_ONCE));
    *(bool *)h = true;
    return OPRT_OK;
}
int __wrap_core_workq_stop_delayed(DELAYED_WORK_HANDLE h)
{
    assert(h == (DELAYED_WORK_HANDLE)&meta_running || h == (DELAYED_WORK_HANDLE)&dp_running);
    *(bool *)h = false;
    return OPRT_OK;
}
int __wrap_tuya_mqtt_protocol_data_publish(tuya_mqtt_context_t *ctx, uint16_t id, const uint8_t *data, uint16_t len)
{
    assert(id == PRO_DEV_DA_REQ);
    full_syncs++;
    return OPRT_OK;
}

static bool network_check(void) { return online; }
static void on_event(tuya_iot_client_t *c, tuya_event_msg_t *e)
{
    switch (e->id) {
    case TUYA_EVENT_MQTT_CONNECTED:
        connections++;
        if (pause_on_connect) {
            pause_on_connect = false;
            assert(!tuya_iot_suspend(c));
            assert(tuya_iot_is_connected());
        }
        break;
    case TUYA_EVENT_MQTT_DISCONNECT:
        disconnections++;
        break;
    case TUYA_EVENT_IOT_SUSPENDED:
        assert(suspend_events == suspended + 1);
        assert(!lan_running && !tuya_iot_is_connected() && c->is_activated);
        assert(!c->mqctx.subscribe_list && !c->mqctx.publish_count);
        assert(!strcmp(EVENT_ID2STR(e->id), "TUYA_EVENT_IOT_SUSPENDED"));
        suspended++;
        break;
    case TUYA_EVENT_IOT_RESUMED:
        assert(resume_events == resumed + 1);
        assert(!tuya_iot_is_connected());
        assert(!strcmp(EVENT_ID2STR(e->id), "TUYA_EVENT_IOT_RESUMED"));
        resumed++;
        break;
    default:
        break;
    }
}

int __wrap_core_kv_get(const char *k, uint8_t **v, size_t *n) { return OPRT_NOT_FOUND; }
int __wrap_core_kv_set(const char *k, const uint8_t *v, size_t n) { return OPRT_OK; }
int __wrap_tuya_endpoint_init(void) { return OPRT_OK; }
int __wrap_tuya_endpoint_cert_get(tuya_endpoint_t *e) { return OPRT_OK; }
int __wrap_tuya_endpoint_domain_get(tuya_endpoint_t *e) { return OPRT_OK; }
int __wrap_tuya_cert_manager_init(void) { return OPRT_OK; }
int __wrap_tuya_tls_init(void) { return OPRT_OK; }
int __wrap_atop_service_version_update_v41(const char *a, const char *b, const char *c) { return OPRT_OK; }
int __wrap_tuya_lan_enable(void) { return OPRT_OK; }
BOOL_T __wrap_tuya_sock_loop_shared(void) { return shared; }
BOOL_T __wrap_tuya_sock_loop_is_inited(void) { return lan_running; }
void __wrap_tuya_sock_loop_disable(void) {}
bool __wrap_iot_ota_busy(void) { return upgrading; }
void __wrap_core_system_sleep(uint32_t ms) {}

static struct {
    CORE_TIMER_CB cb;
    void *arg;
    bool running;
} timers[8];
static int created;
int __wrap_core_sw_timer_create(CORE_TIMER_CB cb, void *arg, TIMER_ID *out)
{
    assert(created < 8);
    timers[created].cb = cb;
    timers[created].arg = arg;
    *out = (TIMER_ID)&timers[created++];
    return OPRT_OK;
}
int __wrap_core_sw_timer_start(TIMER_ID t, TIME_MS ms, TIMER_TYPE type)
{
    ((typeof(timers[0]) *)t)->running = true;
    return OPRT_OK;
}
int __wrap_core_sw_timer_stop(TIMER_ID t)
{
    ((typeof(timers[0]) *)t)->running = false;
    return OPRT_OK;
}
BOOL_T __wrap_core_sw_timer_is_running(TIMER_ID t) { return ((typeof(timers[0]) *)t)->running; }
int __wrap_core_sw_timer_delete(TIMER_ID t) { return __wrap_core_sw_timer_stop(t); }

static mqtt_client_config_t transport;
void *__wrap_mqtt_client_new(void) { return &transport; }
void __wrap_mqtt_client_free(void *ctx) { assert(ctx == &transport); }
mqtt_client_status_t __wrap_mqtt_client_init(void *ctx, const mqtt_client_config_t *cfg)
{
    inits++;
    transport = *cfg;
    return MQTT_STATUS_SUCCESS;
}
mqtt_client_status_t __wrap_mqtt_client_deinit(void *ctx) { return MQTT_STATUS_SUCCESS; }
mqtt_client_status_t __wrap_mqtt_client_connect(void *ctx)
{
    assert(online && !tuya_iot_is_connected());
    transport.on_connected(ctx, transport.userdata);
    return MQTT_STATUS_SUCCESS;
}
mqtt_client_status_t __wrap_mqtt_client_disconnect(void *ctx)
{
    if (fail_disconnect)
        return MQTT_STATUS_INVALID_PARAM;
    if (tuya_iot_is_connected()) {
        transport.on_disconnected(ctx, transport.userdata);
    }
    return MQTT_STATUS_SUCCESS;
}
mqtt_client_status_t __wrap_mqtt_client_yield(void *c)
{
    loops++;
    return MQTT_STATUS_SUCCESS;
}
uint16_t __wrap_mqtt_client_subscribe(void *c, const char *t, uint8_t qos) { return 1; }
uint16_t __wrap_mqtt_client_unsubscribe(void *c, const char *t, uint8_t qos) { return 1; }
uint16_t __wrap_mqtt_client_publish(void *c, const char *t, const uint8_t *b, size_t len, uint8_t qos) { return 1; }
static void on_cancel(int rc, void *data)
{
    assert(rc == OPRT_COM_ERROR);
    assert(!tuya_iot_dp_sync_start(&client, 5));
    assert(!dp_running);
    canceled++;
}

int __real_core_semaphore_wait(SEM_HANDLE sem, uint32_t timeout);
int __wrap_core_semaphore_wait(SEM_HANDLE sem, uint32_t timeout)
{
    if (observe_wait) {
        assert(timeout == SEM_WAIT_FOREVER);
        sem_post(&parked);
    }
    return __real_core_semaphore_wait(sem, timeout);
}
static void step(void) { assert(!tuya_iot_yield(&client)); }
static void *yield_once(void *arg)
{
    step();
    return NULL;
}
static void connect_again(void)
{
    online = true;
    for (int i = 0; i < 10 && !tuya_iot_is_connected(); i++)
        step();
    assert(tuya_iot_is_connected() && inits == 1);
    unsigned count = 0, dispatch = 0;
    for (tuya_protocol_handle_t *p = client.mqctx.protocol_list; p; p = p->next) {
        count++;
        if (p->id == PRO_DEV_DA_RESP || p->id == PRO_IOT_DA_REQ)
            dispatch++;
    }
    assert(count == 7 && dispatch == 2);
    unsigned subscriptions = 0;
    for (mqtt_subscribe_handle_t *p = client.mqctx.subscribe_list; p; p = p->next)
        subscriptions++;
    assert(subscriptions == 3);
}

int main(void)
{
    driver = pthread_self();
    assert(!core_event_init());
    assert(!sem_init(&parked, 0, 0));
    assert(tuya_iot_suspend(NULL) == OPRT_INVALID_PARM);
    assert(tuya_iot_resume(NULL) == OPRT_INVALID_PARM);
    tuya_iot_config_t cfg = {.uuid = "fixture",
                             .authkey = "fixture",
                             .productkey = "sample",
                             .software_ver = "1.0",
                             .event_handler = on_event,
                             .network_check = network_check};
    assert(!tuya_iot_init(&client, &cfg));
    assert(!iot_power_subscribe("test", on_suspend, on_resume));
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    client.is_activated = true;
    strcpy(client.activate.devid, "demo");
    assert(!tuya_iot_start(&client));
    step();
    shared = true;
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    shared = false;
    upgrading = true;
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    upgrading = false;
    assert(!tuya_iot_suspend(&client));
    assert(suspend_events == 0 && suspended == 0);
    step();
    assert(suspended == 1 && !inits);
    assert(!tuya_iot_suspend(&client));
    assert(!tuya_iot_resume(&client));
    assert(!tuya_iot_resume(&client));
    assert(resume_events == 0 && resumed == 0);
    step();
    assert(resumed == 1 && suspended == 1);
    pause_on_connect = true;
    connect_again();
    assert(!tuya_iot_suspend(&client));
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    step();
    assert(suspended == 2 && disconnections == 1 && !timers[0].running);
    timers[0].cb(client.check_upgrade_timer, timers[0].arg);
    assert(!timers[0].running && !loops);
    assert(tuya_iot_dp_report_json(&client, "{}") == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_reconnect(&client) != OPRT_OK);

    pthread_t owner;
    observe_wait = true;
    assert(!pthread_create(&owner, NULL, yield_once, NULL));
    assert(!sem_wait(&parked));
    assert(!tuya_iot_resume(&client));
    assert(!pthread_join(owner, NULL));
    observe_wait = false;
    online = false;
    step();
    step();
    assert(resumed == 2 && connections == 1);
    connect_again();
    step();
    step();
    assert(loops == 1 && timers[0].running);
    assert(!core_event_publish(EVENT_TIME_SYNC, NULL));
    assert(meta_running);
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    assert(!core_event_publish(EVENT_DEVICE_META_REPORT, NULL));
    assert(full_syncs == 1 && created == 3 && timers[1].running && timers[2].running);
#endif
    assert(!tuya_mqtt_client_publish_common(&client.mqctx, "sample", (const uint8_t *)"{}", 2, on_cancel, NULL, 100,
                                            true));
    assert(iot_work_begin());
    assert(!tuya_iot_suspend(&client));
    step();
    assert(!canceled && suspended == 2 && suspend_events == 2);
    iot_work_end();
    lan_running = true;
    step();
    assert(canceled == 1 && suspended == 2 && suspend_events == 3);
    step();
    assert(suspended == 2 && suspend_events == 3);
    lan_running = false;
    step();
    assert(suspended == 3 && !client.mqctx.publish_count && !meta_running);
    for (int i = 0; i < created; i++)
        assert(!timers[i].running);
    for (int i = 0; i < 100; i++) {
        assert(!tuya_iot_resume(&client));
        step();
        connect_again();
        assert(meta_running && dp_running);
        for (int j = 0; j < created; j++)
            assert(timers[j].running);
        assert(!tuya_iot_suspend(&client));
        if (!i) {
            fail_disconnect = true;
            assert(tuya_iot_yield(&client) == OPRT_COM_ERROR);
            assert(suspended == 3 && tuya_iot_is_connected());
            fail_disconnect = false;
        }
        step();
        assert(!meta_running);
        for (int j = 0; j < created; j++)
            assert(!timers[j].running);
    }
    assert(resumed == 102 && suspended == 103 && disconnections == connections && inits == 1);
    observe_wait = true;
    assert(!pthread_create(&owner, NULL, yield_once, NULL));
    assert(!sem_wait(&parked));
    assert(!tuya_iot_stop(&client));
    assert(!pthread_join(owner, NULL));
    observe_wait = false;
    step();
    assert(!client.mqctx.is_inited && !client.mqctx.protocol_list);
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    step();
    assert(!tuya_iot_start(&client));
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 104);
    assert(!tuya_iot_reset(&client));
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    iot_power_unsubscribe("test", on_suspend, on_resume);
    assert(!tuya_iot_destroy(&client));
    sem_destroy(&parked);
    puts("IoT suspend/resume passed, including 100 reconnect cycles");
}
