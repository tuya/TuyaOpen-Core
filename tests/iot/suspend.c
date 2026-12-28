/* Offline Linux lifecycle test. Use real IoT, event, MQTT service and MATOP
 * code. Replace the transport, storage, timer clock and LAN loop. */
#define TUYA_IOT_INTERNAL 1
#include <assert.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include "tuya_iot.h"
#ifdef ENABLE_BLUETOOTH
#include "ble_mgr.h"
#endif
#include "tuya_cert_manager.h"
#include "tuya_iot_dp.h"
#include "tuya_mqtt_dispatch.h"
#include "tuya_device_meta.h"
#include "tuya_device_timer.h"
#include "mqtt_client_interface.h"
#include "core_event_info.h"
#include "core_workq_service.h"

static tuya_iot_client_t client;
static bool online, shared, upgrading, lan_running, pause_on_connect;
static int (*on_disconnect)(tuya_iot_client_t *);
static int (*during_resume)(tuya_iot_client_t *) = NULL;
static int resets = 0;
static int connections, disconnections, loops, suspended, resumed, inits, canceled;
static sem_t parked;
static bool observe_wait, fail_disconnect, meta_running;
static int full_syncs;
static bool fail_sync = false;
static bool dp_running;
static bool fail_dp_init;
static TIMER_ID fail_timer;
static bool cert_test, refresh_running;
static int refresh_error;
static int suspend_events, resume_events;
static int lan_error, lan_attempts, lan_stops;
static pthread_t driver;

static void *submit_request(void *arg)
{
    assert(!during_resume(arg));
    return NULL;
}

/* Let the other thread finish its request before yield continues. */
static void interrupt_resume(void)
{
    if (during_resume) {
        pthread_t task;
        assert(!pthread_create(&task, NULL, submit_request, &client));
        assert(!pthread_join(task, NULL));
        during_resume = NULL;
    }
}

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
#if defined(DISABLE_LAN_AUTO_START) && DISABLE_LAN_AUTO_START
    interrupt_resume();
#endif
    return OPRT_OK;
}

int __wrap_core_workq_init_delayed(WORKQ_SERVICE_E service, WORKQUEUE_CB cb, void *data, DELAYED_WORK_HANDLE *out)
{
    if (cert_test) {
        *out = (DELAYED_WORK_HANDLE)&refresh_running;
        return OPRT_OK;
    }
    if (service == WORKQ_HIGHTPRI && fail_dp_init)
        return OPRT_MALLOC_FAILED;
    *out = (DELAYED_WORK_HANDLE)(service == WORKQ_SYSTEM ? &meta_running : &dp_running);
    return OPRT_OK;
}
int __wrap_core_workq_cancel_delayed(DELAYED_WORK_HANDLE h)
{
    assert(h == (DELAYED_WORK_HANDLE)&refresh_running);
    refresh_running = false;
    return OPRT_OK;
}
int __wrap_core_workq_start_delayed(DELAYED_WORK_HANDLE h, TIME_MS interval, LOOP_TYPE type)
{
    if (h == (DELAYED_WORK_HANDLE)&refresh_running) {
        assert(type == LOOP_ONCE);
        if (refresh_error == OPRT_OK)
            refresh_running = true;
        return refresh_error;
    }
    assert(interval == 5000);
    assert((h == (DELAYED_WORK_HANDLE)&meta_running && type == LOOP_CYCLE) ||
           (h == (DELAYED_WORK_HANDLE)&dp_running && type == LOOP_ONCE));
    *(bool *)h = true;
    return OPRT_OK;
}
int __wrap_core_workq_stop_delayed(DELAYED_WORK_HANDLE h)
{
    if (h == (DELAYED_WORK_HANDLE)&refresh_running) {
        if (refresh_error == OPRT_OK)
            refresh_running = false;
        return refresh_error;
    }
    assert(h == (DELAYED_WORK_HANDLE)&meta_running || h == (DELAYED_WORK_HANDLE)&dp_running);
    *(bool *)h = false;
    return OPRT_OK;
}
int __wrap_tuya_mqtt_protocol_data_publish(tuya_mqtt_context_t *ctx, uint16_t id, const uint8_t *data, uint16_t len)
{
    assert(id == PRO_DEV_DA_REQ && tuya_mqtt_connected(ctx));
    const char request[] = "{\"reqType\":\"timer_full_syn\"}";
    assert(len == sizeof(request) - 1 && !memcmp(data, request, len));
    full_syncs++;
    return fail_sync ? OPRT_COM_ERROR : OPRT_OK;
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
        if (on_disconnect) {
            assert(!on_disconnect(c));
            assert(e->id == TUYA_EVENT_MQTT_DISCONNECT);
            on_disconnect = NULL;
        }
        break;
    case TUYA_EVENT_RESET:
        assert(e->type == TUYA_DATE_TYPE_INTEGER && e->value.asInteger == TUYA_RESET_TYPE_FACTORY);
        resets++;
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

int __wrap_core_kv_del(const char *k) { return OPRT_OK; }
int __wrap_core_kv_get(const char *k, uint8_t **v, size_t *n) { return OPRT_NOT_FOUND; }
int __wrap_core_kv_set(const char *k, const uint8_t *v, size_t n) { return OPRT_OK; }
int __wrap_tuya_endpoint_init(void) { return OPRT_OK; }
const tuya_endpoint_t *__real_tuya_endpoint_get(void);
const tuya_endpoint_t *__wrap_tuya_endpoint_get(void)
{
    static const tuya_endpoint_t endpoint = {.mqtt.host = "fixture.invalid"};
    return cert_test ? &endpoint : __real_tuya_endpoint_get();
}
int __wrap_tuya_endpoint_cert_get(tuya_endpoint_t *e) { return OPRT_OK; }
int __wrap_tuya_endpoint_domain_get(tuya_endpoint_t *e) { return OPRT_OK; }
int __wrap_tuya_cert_manager_init(void) { return OPRT_OK; }
int __wrap_tuya_tls_init(void) { return OPRT_OK; }
int __wrap_atop_service_version_update_v41(const char *a, const char *b, const char *c) { return OPRT_OK; }
int __wrap_tuya_lan_enable(void)
{
    lan_attempts++;
    interrupt_resume();
    return lan_error;
}
BOOL_T __wrap_tuya_sock_loop_shared(void) { return shared; }
BOOL_T __wrap_tuya_sock_loop_is_inited(void) { return lan_running; }
void __wrap_tuya_sock_loop_disable(void) { lan_stops++; }
bool __wrap_iot_ota_busy(void) { return upgrading; }
void __wrap_core_system_sleep(uint32_t ms) {}

static struct {
    CORE_TIMER_CB cb;
    void *arg;
    bool running;
    unsigned starts;
    TIME_MS interval;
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
    if (t == fail_timer)
        return OPRT_TIMEOUT;
    ((typeof(timers[0]) *)t)->interval = ms;
    ((typeof(timers[0]) *)t)->starts++;
    ((typeof(timers[0]) *)t)->running = true;
    return OPRT_OK;
}
int __wrap_core_sw_timer_stop(TIMER_ID t)
{
    if (t == fail_timer)
        return OPRT_TIMEOUT;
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
static void connect_and_check(int expected_inits)
{
    online = true;
    for (int i = 0; i < 10 && !tuya_iot_is_connected(); i++)
        step();
    assert(tuya_iot_is_connected() && inits == expected_inits);
    unsigned count = 0, responses = 0, requests = 0;
    for (tuya_protocol_handle_t *p = client.mqctx.protocol_list; p; p = p->next) {
        count++;
        if (p->id == PRO_DEV_DA_RESP)
            responses++;
        if (p->id == PRO_IOT_DA_REQ)
            requests++;
    }
    assert(count == 7 && responses == 1 && requests == 1);
    unsigned subscriptions = 0;
    for (mqtt_subscribe_handle_t *p = client.mqctx.subscribe_list; p; p = p->next)
        subscriptions++;
    assert(subscriptions == 3);
}
static void connect_again(void)
{
    connect_and_check(1);
}

int __real_tuya_cert_manager_init(void);

/* Fail just the second registration and check the exact callback removed. */
static bool fail_resume_subscription;
static EVENT_SUBSCRIBE_CB pending_suspend;
static const char *pending_desc;

int __real_core_event_subscribe(const char *, const char *, EVENT_SUBSCRIBE_CB, SUBSCRIBE_TYPE_E);
int __wrap_core_event_subscribe(const char *name, const char *desc, EVENT_SUBSCRIBE_CB cb, SUBSCRIBE_TYPE_E type)
{
    if (fail_resume_subscription && !strcmp(name, EVENT_IOT_RESUME)) {
        assert(pending_suspend && !strcmp(desc, pending_desc));
        return OPRT_MALLOC_FAILED;
    }
    int rt = __real_core_event_subscribe(name, desc, cb, type);
    if (fail_resume_subscription && !strcmp(name, EVENT_IOT_SUSPEND)) {
        assert(rt == OPRT_OK && !pending_suspend);
        pending_suspend = cb;
        pending_desc = desc;
    }
    return rt;
}

int __real_core_event_unsubscribe(const char *, const char *, EVENT_SUBSCRIBE_CB);
int __wrap_core_event_unsubscribe(const char *name, const char *desc, EVENT_SUBSCRIBE_CB cb)
{
    int rt = __real_core_event_unsubscribe(name, desc, cb);
    if (fail_resume_subscription && !strcmp(name, EVENT_IOT_SUSPEND)) {
        assert(rt == OPRT_OK && cb == pending_suspend && !strcmp(desc, pending_desc));
        pending_suspend = NULL;
    }
    return rt;
}

static void test_subscription_rollback(void)
{
    fail_resume_subscription = true;
    assert(tuya_iot_dp_init() == OPRT_MALLOC_FAILED && !pending_suspend);
    assert(tuya_device_meta_init() == OPRT_MALLOC_FAILED && !pending_suspend);
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    assert(tuya_device_timer_init() == OPRT_MALLOC_FAILED && !pending_suspend);
#endif
    cert_test = true;
    assert(__real_tuya_cert_manager_init() == OPRT_MALLOC_FAILED && !pending_suspend);
    assert(created == 1 && !timers[0].running);
}

static void test_cert_events(void)
{
    cert_test = true;
    assert(!__real_tuya_cert_manager_init());
    assert(created == 1 && timers[0].running);
    tuya_tls_event_cb on_tls_event = tuya_cert_get_tls_event_cb();
    assert(on_tls_event);
    on_tls_event(TUYA_TLS_CERT_EXPIRED, "fixture.invalid");
    assert(refresh_running);

    fail_timer = (TIMER_ID)&timers[0];
    assert(core_event_publish(EVENT_IOT_SUSPEND, &client) == OPRT_TIMEOUT);
    assert(timers[0].running && !refresh_running);
    assert(core_event_publish(EVENT_IOT_RESUME, &client) == OPRT_TIMEOUT);
    assert(refresh_running);

    refresh_error = OPRT_COM_ERROR;
    assert(core_event_publish(EVENT_IOT_SUSPEND, &client) == OPRT_TIMEOUT);
    fail_timer = NULL;
    assert(core_event_publish(EVENT_IOT_SUSPEND, &client) == OPRT_COM_ERROR);
    assert(!timers[0].running && refresh_running);
    refresh_error = OPRT_OK;
    assert(!core_event_publish(EVENT_IOT_SUSPEND, &client));
    assert(!timers[0].running && !refresh_running);
    refresh_error = OPRT_COM_ERROR;
    assert(core_event_publish(EVENT_IOT_RESUME, &client) == OPRT_COM_ERROR);
    assert(timers[0].running && !refresh_running);
    refresh_error = OPRT_OK;
    assert(!core_event_publish(EVENT_IOT_RESUME, &client));
    assert(timers[0].running && refresh_running);
    tuya_cert_manager_deinit();
}

static int failed_callbacks;
static int fail_once(void *data)
{
    assert(data == &client);
    failed_callbacks++;
    return OPRT_COM_ERROR;
}

static int count_suspend(void *data)
{
    suspend_events++;
    return OPRT_OK;
}

static void count_completions(tuya_iot_client_t *c, tuya_event_msg_t *e)
{
    if (e->id == TUYA_EVENT_IOT_SUSPENDED)
        suspended++;
    if (e->id == TUYA_EVENT_IOT_RESUMED)
        resumed++;
    if (e->id == TUYA_EVENT_MQTT_CONNECTED)
        connections++;
}

static void test_state_transitions(void)
{
    online = true;
    step(); /* network check */
    step(); /* endpoint loaded, MQTT init still pending */
    assert(!inits);
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 1 && !inits);
    assert(!tuya_iot_resume(&client));
    step();
    assert(resumed == 1 && !inits);
    step();
    assert(inits == 1 && !connections);
    connect_again();
    step();

    /* A failed admission check in yield must restore the MQTT loop. */
    assert(!tuya_iot_suspend(&client));
    shared = true;
    assert(tuya_iot_yield(&client) == OPRT_RESOURCE_NOT_READY);
    shared = false;
    step();
    assert(loops == 1 && !disconnections && suspended == 1);

    /* A synchronous disconnect callback can cancel the current suspension. */
    on_disconnect = tuya_iot_stop;
    assert(!tuya_iot_suspend(&client));
    step();
    assert(!on_disconnect && suspended == 1 && suspend_events == 1);
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    step();
    assert(!client.mqctx.is_inited && !tuya_iot_start(&client));
    assert(!tuya_iot_suspend(&client));
    assert(!tuya_iot_reset(&client));
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    assert(!iot_suspending() && suspended == 1);
}

static void test_interrupt(const char *scenario)
{
    connect_again();
    step();
    assert(timers[0].running);
    if (!strcmp(scenario, "reject")) {
        assert(!tuya_iot_suspend(&client));
        /* A one-shot timer is inactive by the time its callback runs. */
        timers[0].running = false;
        timers[0].cb(client.check_upgrade_timer, timers[0].arg);
        shared = true;
        assert(tuya_iot_yield(&client) == OPRT_RESOURCE_NOT_READY);
        shared = false;
        assert(tuya_iot_is_connected() && !suspended && timers[0].running);
        /* Rejection must preserve an existing timer's original deadline. */
        unsigned starts = timers[0].starts;
        assert(!tuya_iot_suspend(&client));
        shared = true;
        assert(tuya_iot_yield(&client) == OPRT_RESOURCE_NOT_READY);
        shared = false;
        assert(timers[0].running && timers[0].starts == starts);
        return;
    }

#ifdef ENABLE_BLUETOOTH
    tuya_ble_cfg_t cfg = {.client = &client};
    assert(!tuya_ble_init(&cfg));
    /* The manager creates the pairing timer followed by the monitor. */
    assert(created == 3 && timers[2].running);
#endif
    bool reset = !strcmp(scenario, "reset");
    on_disconnect = reset ? tuya_iot_reset : tuya_iot_stop;
    assert(!tuya_iot_suspend(&client));
    step(); /* MQTT disconnect calls stop/reset before the internal event */
    assert(!on_disconnect && !suspend_events && !suspended);
    step(); /* complete stop/reset */
    assert(!client.mqctx.is_inited && !timers[0].running);
    /* A callback already dispatched before stop must not restart the check. */
    timers[0].cb(client.check_upgrade_timer, timers[0].arg);
    assert(!timers[0].running);
#ifdef ENABLE_BLUETOOTH
    assert(!timers[2].running);
    fail_timer = (TIMER_ID)&timers[2];
    assert((reset ? tuya_iot_yield(&client) : tuya_iot_start(&client)) == OPRT_TIMEOUT);
    assert(!timers[2].running && !resume_events && !resumed);
    fail_timer = NULL;
#endif
    if (reset) {
        assert(!client.is_activated);
        step(); /* restart for provisioning */
    } else {
        assert(client.is_activated && !tuya_iot_start(&client));
    }
#ifdef ENABLE_BLUETOOTH
    assert(timers[2].running && timers[2].starts == 2);
#endif
    assert(!timers[0].running && !resume_events && !resumed);
    if (!reset) {
        for (int i = 0; i < 10 && !tuya_iot_is_connected(); i++)
            step();
        assert(connections == 2 && timers[0].running);
    }
}

static void test_no_handler(void)
{
    connect_again();
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspend_events == 1 && !suspended && !tuya_iot_is_connected());
    assert(!tuya_iot_resume(&client));
    step();
    assert(resume_events == 1 && !resumed);
    connect_again();
}

static void on_completion(tuya_iot_client_t *c, tuya_event_msg_t *e)
{
    on_event(c, e);
    if (e->id == TUYA_EVENT_IOT_SUSPENDED) {
        if (suspended == 1) {
            assert(!tuya_iot_resume(c));
        } else {
            assert(!tuya_iot_reset(c));
            assert(resets == 1);
            assert(e->id == TUYA_EVENT_IOT_SUSPENDED && e->type == TUYA_DATE_TYPE_UNDEFINED);
        }
    } else if (e->id == TUYA_EVENT_IOT_RESUMED) {
        assert(!tuya_iot_suspend(c));
    }
}

static void test_completion_callbacks(void)
{
    connect_again();
    assert(!tuya_iot_suspend(&client));
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 1 && !resumed);
    step();
    assert(suspended == 1 && resumed == 1);
    step();
    assert(suspended == 2 && resumed == 1 && connections == 1);
    step();
    assert(!client.is_activated);
}

static void test_resume_interrupted(bool reset)
{
    connect_again();
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 1);
    during_resume = reset ? tuya_iot_reset : tuya_iot_stop;
    assert(!tuya_iot_resume(&client));
    step();
    assert(!during_resume && resume_events == 1 && resets == reset);
    assert(!resumed);
    step();
    assert(!client.mqctx.is_inited && client.is_activated == !reset);
    assert(!resumed && connections == 1);
}

static void test_lan_resume(void)
{
    connect_again();
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 1);

    /* A device without LAN must finish resuming even while offline. */
    assert(!lan_stops);
    online = false;
    lan_error = OPRT_SOCK_ERR;
    int attempts = lan_attempts;
    assert(!tuya_iot_resume(&client));
    step();
    assert(resumed == 1 && resume_events == 1 && !tuya_iot_is_connected());
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    for (int i = 0; i < 10; i++)
        step();
#if defined(DISABLE_LAN_AUTO_START) && DISABLE_LAN_AUTO_START
    assert(attempts == 0 && lan_attempts == 0);
#else
    assert(attempts == 2 && lan_attempts == attempts + 1);
#endif

    /* The usual MQTT connection hook can try LAN again. A persistent
     * failure neither suppresses MQTT nor creates a second resume event. */
    connect_again();
    step();
    step();
    assert(connections == 2 && loops == 1 && resumed == 1);
#if defined(DISABLE_LAN_AUTO_START) && DISABLE_LAN_AUTO_START
    assert(lan_attempts == 0);
#else
    assert(lan_attempts == attempts + 2);
#endif
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 2);
    lan_error = OPRT_OK;
    assert(!tuya_iot_resume(&client));
    step();
    assert(resumed == 2 && resume_events == 2);
}

#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
static bool timer_test = false;
static WORKQUEUE_CB recovery = NULL;

int __real_core_workq_schedule(WORKQ_SERVICE_E, WORKQUEUE_CB, void *);
int __wrap_core_workq_schedule(WORKQ_SERVICE_E service, WORKQUEUE_CB cb, void *data)
{
    if (!timer_test)
        return __real_core_workq_schedule(service, cb, data);
    assert(service == WORKQ_SYSTEM && !data && !recovery);
    recovery = cb;
    return OPRT_OK;
}

static void expire_full_sync(void)
{
    assert(timers[1].running && timers[1].interval == 15000);
    timers[1].running = false;
    timers[1].cb((TIMER_ID)&timers[1], timers[1].arg);
}

static void test_timer_recovery(void)
{
    connect_again();
    assert(!full_syncs && !recovery); /* wait for the capability report */
    fail_sync = true;
    assert(!core_event_publish(EVENT_DEVICE_META_REPORT, NULL));
    assert(full_syncs == 1 && created == 3);
    fail_sync = false;
    expire_full_sync();
    assert(full_syncs == 2);

    /* The response timeout expires offline. Retry once after reconnect. */
    assert(!tuya_iot_suspend(&client));
    step();
    online = false;
    assert(!tuya_iot_resume(&client));
    step();
    expire_full_sync();
    assert(full_syncs == 2 && !timers[1].running && timers[2].running);
    connect_again();
    assert(recovery && full_syncs == 2);
    recovery(NULL);
    recovery = NULL;
    assert(full_syncs == 3 && timers[1].running);
    assert(!core_event_publish(EVENT_MQTT_CONNECTED, &client));
    assert(!recovery && full_syncs == 3);

    /* Stop destroys MQTT. A new context needs both dispatch handlers. */
    assert(!tuya_iot_stop(&client));
    step();
    step();
    assert(!tuya_iot_start(&client));
    connect_and_check(2);
    assert(!recovery && full_syncs == 3);
}
#endif

static void test_event_errors(void)
{
    connect_again();
    assert(!core_event_publish(EVENT_TIME_SYNC, NULL));
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    assert(!core_event_publish(EVENT_DEVICE_META_REPORT, NULL));
    assert(created == 3);
#endif
    assert(!tuya_mqtt_client_publish_common(&client.mqctx, "sample", (const uint8_t *)"{}", 2, on_cancel, NULL, 100,
                                            true));
    assert(!tuya_iot_suspend(&client));
    step();
    assert(suspended == 1 && canceled == 1 && !meta_running);

    /* Metadata succeeds after DP fails. It must not mask the DP error. */
    fail_dp_init = true;
    assert(!tuya_iot_resume(&client));
    assert(tuya_iot_yield(&client) == OPRT_MALLOC_FAILED);
    assert(!resumed && !dp_running && meta_running && !iot_work_begin());

    /* A second error must not replace the first. The one-time subscriber
     * must still run and be removed before the next retry. */
    assert(!core_event_subscribe(EVENT_IOT_RESUME, "fail", fail_once, SUBSCRIBE_TYPE_ONETIME));
    assert(tuya_iot_yield(&client) == OPRT_MALLOC_FAILED);
    assert(failed_callbacks == 1 && !resumed);
    fail_dp_init = false;
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    fail_timer = (TIMER_ID)&timers[1];
    assert(tuya_iot_yield(&client) == OPRT_TIMEOUT);
    assert(!resumed && dp_running);
    fail_timer = NULL;
#endif
    step();
    assert(resumed == 1 && dp_running && meta_running);

    /* A later successful subscriber must not mask an earlier failure. */
    assert(!core_event_subscribe(EVENT_IOT_SUSPEND, "fail", fail_once, SUBSCRIBE_TYPE_ONETIME));
    assert(!core_event_subscribe(EVENT_IOT_SUSPEND, "count", count_suspend, SUBSCRIBE_TYPE_NORMAL));
    assert(!tuya_iot_suspend(&client));
    assert(tuya_iot_yield(&client) == OPRT_COM_ERROR);
    assert(failed_callbacks == 2 && suspended == 1 && suspend_events == 1 && !iot_work_begin());
    step();
    assert(suspended == 2 && suspend_events == 2);
    assert(!core_event_unsubscribe(EVENT_IOT_SUSPEND, "count", count_suspend));

    /* Cancel a partially dispatched suspension. Start must rearm services
     * that had already paused before the error. */
    assert(!tuya_iot_resume(&client));
    step();
    assert(resumed == 2 && meta_running && dp_running);
    assert(!tuya_iot_suspend(&client));
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    /* The periodic check runs before the independent full sync. */
    fail_timer = (TIMER_ID)&timers[2];
    assert(tuya_iot_yield(&client) == OPRT_TIMEOUT);
    assert(timers[2].running && !timers[1].running);
    fail_timer = NULL;
#else
    assert(!core_event_subscribe(EVENT_IOT_SUSPEND, "fail", fail_once, SUBSCRIBE_TYPE_ONETIME));
    assert(tuya_iot_yield(&client) == OPRT_COM_ERROR);
#endif
    assert(suspended == 2 && !meta_running && !dp_running);
    assert(!tuya_iot_stop(&client));
    step();
    step();
    assert(!tuya_iot_start(&client));
    assert(meta_running && dp_running && resumed == 2);
}

/* Keep one worker active across a suspend request from the yield owner. */
static void *hold_job(void *arg)
{
    sem_t *release = arg;
    assert(iot_work_begin());
    assert(!sem_post(&parked));
    assert(!sem_wait(release));
    assert(!iot_work_begin());
    iot_work_end();
    return NULL;
}

static void test_suspend_resume(void)
{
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
    assert(!pause_on_connect && !iot_work_begin());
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
    pthread_t worker;
    sem_t release;
    assert(!sem_init(&release, 0, 0));
    assert(!pthread_create(&worker, NULL, hold_job, &release));
    assert(!sem_wait(&parked));
    assert(!tuya_iot_suspend(&client));
    step();
    assert(!canceled && suspended == 2 && suspend_events == 2);
    assert(!sem_post(&release));
    assert(!pthread_join(worker, NULL));
    assert(!sem_destroy(&release));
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
    puts("IoT suspend/resume passed, including 100 reconnect cycles");
}

int main(int argc, char **argv)
{
    driver = pthread_self();
    assert(!core_event_init());
    if (argc == 2 && !strcmp(argv[1], "subscription-rollback")) {
        test_subscription_rollback();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "cert-events")) {
        test_cert_events();
        return 0;
    }
    assert(!sem_init(&parked, 0, 0));
    assert(tuya_iot_suspend(NULL) == OPRT_INVALID_PARM);
    assert(tuya_iot_resume(NULL) == OPRT_INVALID_PARM);
    tuya_iot_config_t cfg = {.uuid = "fixture-00000001",
                             .authkey = "fixture",
                             .productkey = "sample",
                             .software_ver = "1.0",
                             .event_handler = on_event,
                             .network_check = network_check};
    bool event_errors = argc == 2 && !strcmp(argv[1], "event-errors");
    bool lan_resume = argc == 2 && !strcmp(argv[1], "lan-resume");
    bool no_handler = argc == 2 && !strcmp(argv[1], "no-handler");
    bool callbacks = argc == 2 && !strcmp(argv[1], "callbacks");
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    timer_test = argc == 2 && !strcmp(argv[1], "timer-recovery");
    if (timer_test)
        cfg.event_handler = count_completions;
#endif
    if (event_errors || lan_resume)
        cfg.event_handler = count_completions;
    if (no_handler)
        cfg.event_handler = NULL;
    if (callbacks)
        cfg.event_handler = on_completion;
    assert(!tuya_iot_init(&client, &cfg));
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_resume(&client) == OPRT_RESOURCE_NOT_READY);
    client.is_activated = true;
    assert(tuya_iot_suspend(&client) == OPRT_RESOURCE_NOT_READY);
    strcpy(client.activate.devid, "demo");
    assert(!tuya_iot_start(&client));
    step();
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
    if (timer_test) {
        test_timer_recovery();
    } else
#endif
    if (event_errors) {
        test_event_errors();
    } else {
        assert(!core_event_subscribe(EVENT_IOT_SUSPEND, "test", on_suspend, SUBSCRIBE_TYPE_NORMAL));
        assert(!core_event_subscribe(EVENT_IOT_RESUME, "test", on_resume, SUBSCRIBE_TYPE_NORMAL));
        if (argc == 2 && (!strcmp(argv[1], "stop") || !strcmp(argv[1], "reset") || !strcmp(argv[1], "reject")))
            test_interrupt(argv[1]);
        else if (lan_resume)
            test_lan_resume();
        else if (argc == 2 && !strcmp(argv[1], "transitions"))
            test_state_transitions();
        else if (no_handler)
            test_no_handler();
        else if (callbacks)
            test_completion_callbacks();
        else if (argc == 2 && (!strcmp(argv[1], "resume-stop") || !strcmp(argv[1], "resume-reset")))
            test_resume_interrupted(!strcmp(argv[1], "resume-reset"));
        else
            test_suspend_resume();
        assert(!core_event_unsubscribe(EVENT_IOT_SUSPEND, "test", on_suspend));
        assert(!core_event_unsubscribe(EVENT_IOT_RESUME, "test", on_resume));
    }
    assert(!tuya_iot_destroy(&client));
    sem_destroy(&parked);
}
