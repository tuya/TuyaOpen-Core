/* Offline fault injection for tuya_iot_init. Keep the real module setup,
 * event registry, mutexes and semaphores. No worker threads or network. */
#include <assert.h>
#include <string.h>
#include "tuya_ota.h"
#include "tuya_iot.h"
#include "tuya_cert_manager.h"
#include "tuya_mqtt_dispatch.h"
#include "core_event_info.h"
#include "core_workq_service.h"

static tuya_iot_client_t client;
static const tuya_iot_config_t config = {.uuid = "fixture", .productkey = "demo", .authkey = "fixture"};
static const char *failure;
static bool upgrade_timer, cert_timer, delayed;
static cJSON *late_upgrade = NULL;
static int semaphores, mutexes;
static EVENT_SUBSCRIBE_CB subscriptions[24];
static size_t count;

static bool fail(const char *step)
{
    return failure && !strcmp(failure, step);
}

int __real_tuya_tls_init(void);
int __wrap_tuya_tls_init(void)
{
    return fail("tls") ? OPRT_TIMEOUT : __real_tuya_tls_init();
}

int __real_tuya_register_center_init(void);
int __wrap_tuya_register_center_init(void)
{
    return fail("register") ? OPRT_TIMEOUT : __real_tuya_register_center_init();
}

int __wrap_core_kv_get(const char *key, uint8_t **value, size_t *len)
{
    *value = NULL;
    *len = 0;
    if (!strcmp(key, "region")) {
        if (fail("region"))
            return OPRT_TIMEOUT;
        if (fail("regist_key")) {
            *value = core_malloc(2);
            memcpy(*value, "eu", 2);
            *len = 2;
            return OPRT_OK;
        }
    }
    if (!strcmp(key, "regist_key") && fail("regist_key"))
        return OPRT_TIMEOUT;
    return OPRT_NOT_FOUND;
}

int __wrap_core_kv_del(const char *key)
{
    assert(0 && "initialization must not erase persisted data");
    return OPRT_COM_ERROR;
}

int __real_core_semaphore_create_init(SEM_HANDLE *, uint32_t, uint32_t);
int __wrap_core_semaphore_create_init(SEM_HANDLE *out, uint32_t initial, uint32_t max)
{
    if (fail("semaphore"))
        return OPRT_TIMEOUT;
    int rt = __real_core_semaphore_create_init(out, initial, max);
    if (rt == OPRT_OK)
        semaphores++;
    return rt;
}

int __real_core_semaphore_release(SEM_HANDLE);
int __wrap_core_semaphore_release(SEM_HANDLE handle)
{
    semaphores--;
    return __real_core_semaphore_release(handle);
}

int __wrap_core_sw_timer_create(CORE_TIMER_CB cb, void *arg, TIMER_ID *out)
{
    if (fail(arg ? "upgrade_timer" : "cert_timer"))
        return OPRT_TIMEOUT;
    bool *timer = arg ? &upgrade_timer : &cert_timer;
    assert(!*timer);
    *timer = true;
    *out = (TIMER_ID)timer;
    return OPRT_OK;
}

int __wrap_core_sw_timer_start(TIMER_ID timer, TIME_MS ms, TIMER_TYPE type)
{
    assert(timer == (TIMER_ID)&cert_timer && cert_timer);
    return fail("cert_start") ? OPRT_TIMEOUT : OPRT_OK;
}

int __wrap_core_sw_timer_delete(TIMER_ID timer)
{
    assert(*(bool *)timer);
    if (timer == (TIMER_ID)&upgrade_timer && late_upgrade) {
        /* Simulate an upgrade response arriving partway through destroy. */
        assert(tuya_ota_start(late_upgrade) == OPRT_INVALID_PARM);
        late_upgrade = NULL;
    }
    *(bool *)timer = false;
    return OPRT_OK;
}

int __wrap_core_workq_init_delayed(WORKQ_SERVICE_E service, WORKQUEUE_CB cb, void *data, DELAYED_WORK_HANDLE *out)
{
    if (fail("cert_work"))
        return OPRT_TIMEOUT;
    assert(!delayed);
    delayed = true;
    *out = (DELAYED_WORK_HANDLE)&delayed;
    return OPRT_OK;
}

int __wrap_core_workq_cancel_delayed(DELAYED_WORK_HANDLE handle)
{
    assert(delayed && handle == (DELAYED_WORK_HANDLE)&delayed);
    delayed = false;
    return OPRT_OK;
}

int __real_tuya_ota_init(tuya_ota_config_t *);
int __wrap_tuya_ota_init(tuya_ota_config_t *cfg)
{
    return fail("ota") ? OPRT_TIMEOUT : __real_tuya_ota_init(cfg);
}

/* Hold the worker until the caller has checked the busy paths. */
static THREAD_FUNC_CB ota_worker = NULL;
static void *ota_arg = NULL;

int __wrap_core_thread_create_and_start(THREAD_HANDLE *handle, THREAD_ENTER_CB enter, THREAD_EXIT_CB exit_cb,
                                        THREAD_FUNC_CB func, const void *args, const THREAD_CFG_T *cfg)
{
    assert(!strcmp(cfg->thrdname, "tuya_ota") && !ota_worker);
    if (fail("ota_thread"))
        return OPRT_MALLOC_FAILED;
    ota_worker = func;
    ota_arg = (void *)args;
    return OPRT_OK;
}

int __wrap_tuya_iotdns_query_domain_certs(char *url, uint8_t **cert, uint16_t *len)
{
    return OPRT_NOT_FOUND;
}

int __wrap_http_file_download(http_download_config_t *cfg)
{
    return OPRT_TIMEOUT;
}

static void test_ota(void)
{
    tuya_iot_client_t other = {0};
    tuya_ota_config_t cfg = {.client = &client};
    tuya_ota_config_t other_cfg = {.client = &other};
    cJSON *msg = cJSON_Parse("{\"type\":0,\"size\":\"1\",\"httpsUrl\":\"fixture.invalid\",\"hmac\":\"\",\"md5\":\"\"}");
    assert(msg);
    assert(tuya_ota_init(NULL) == OPRT_INVALID_PARM);
    assert(tuya_ota_init(&(tuya_ota_config_t){0}) == OPRT_INVALID_PARM);
    assert(tuya_ota_deinit(NULL) == OPRT_INVALID_PARM);
    assert(!tuya_ota_deinit(&client));
    failure = "ota_mutex";
    assert(tuya_ota_init(&cfg) == OPRT_TIMEOUT);
    failure = NULL;
    assert(!tuya_ota_init(&cfg));
    client.config.uuid = config.uuid;
    assert(tuya_ota_init(&cfg) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_init(&client, &config) == OPRT_RESOURCE_NOT_READY);
    assert(client.config.uuid == config.uuid);
    assert(tuya_ota_init(&other_cfg) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_ota_deinit(&other) == OPRT_INVALID_PARM);
    failure = "ota_thread";
    assert(tuya_ota_start(msg) == OPRT_MALLOC_FAILED);
    failure = NULL;
    assert(!tuya_ota_start(msg));
    assert(tuya_ota_deinit(&client) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_ota_init(&cfg) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_ota_start(msg) == OPRT_RESOURCE_NOT_READY);
    ota_worker(ota_arg);
    ota_worker = NULL;
    assert(!tuya_ota_deinit(&client));
    assert(!tuya_ota_deinit(&client));
    assert(tuya_ota_start(msg) == OPRT_INVALID_PARM);

    assert(!tuya_iot_init(&client, &config));
    assert(tuya_ota_deinit(&client) == OPRT_RESOURCE_NOT_READY);
    assert(!tuya_ota_start(msg));
    assert(tuya_iot_destroy(&client) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_client_get() == &client);
    assert(client.token_get.sem && client.check_upgrade_timer);
    ota_worker(ota_arg);
    ota_worker = NULL;
    late_upgrade = msg;
    assert(!tuya_iot_destroy(&client));
    assert(!late_upgrade && !ota_worker);
    assert(tuya_ota_start(msg) == OPRT_INVALID_PARM);
    assert(!tuya_ota_init(&other_cfg));
    assert(!tuya_ota_deinit(&other));
    cJSON_Delete(msg);
}

#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
int __real_tuya_mqtt_dispatch_register(uint16_t, const char *, const char *, tuya_mqtt_dispatch_callback_t, void *);
int __wrap_tuya_mqtt_dispatch_register(uint16_t id, const char *name, const char *desc,
                                       tuya_mqtt_dispatch_callback_t cb, void *data)
{
    return fail(name) ? OPRT_TIMEOUT : __real_tuya_mqtt_dispatch_register(id, name, desc, cb, data);
}

int __real_tuya_device_meta_add_number(const char *, int);
int __wrap_tuya_device_meta_add_number(const char *key, int value)
{
    return fail(key) ? OPRT_TIMEOUT : __real_tuya_device_meta_add_number(key, value);
}
#endif

int __real_core_mutex_create_init(MUTEX_HANDLE *);
int __wrap_core_mutex_create_init(MUTEX_HANDLE *out)
{
    if (fail("state_mutex") || fail("ota_mutex"))
        return OPRT_TIMEOUT;
    if (fail("dispatch_mutex") && mutexes == 1)
        return OPRT_TIMEOUT;
    int rt = __real_core_mutex_create_init(out);
    if (rt == OPRT_OK)
        mutexes++;
    return rt;
}

int __real_core_mutex_release(MUTEX_HANDLE);
int __wrap_core_mutex_release(MUTEX_HANDLE handle)
{
    mutexes--;
    return __real_core_mutex_release(handle);
}

int __real_core_event_subscribe(const char *, const char *, EVENT_SUBSCRIBE_CB, SUBSCRIBE_TYPE_E);
int __wrap_core_event_subscribe(const char *name, const char *desc, EVENT_SUBSCRIBE_CB cb, SUBSCRIBE_TYPE_E type)
{
    if (fail(name) || (fail(desc) && !strcmp(name, EVENT_IOT_RESUME)))
        return OPRT_TIMEOUT;
    int rt = __real_core_event_subscribe(name, desc, cb, type);
    if (rt == OPRT_OK) {
        for (size_t i = 0; i < count; i++)
            if (subscriptions[i] == cb)
                return rt;
        assert(count < sizeof(subscriptions) / sizeof(subscriptions[0]));
        subscriptions[count++] = cb;
    }
    return rt;
}

int __real_core_event_unsubscribe(const char *, const char *, EVENT_SUBSCRIBE_CB);
int __wrap_core_event_unsubscribe(const char *name, const char *desc, EVENT_SUBSCRIBE_CB cb)
{
    int rt = __real_core_event_unsubscribe(name, desc, cb);
    for (size_t i = 0; i < count; i++) {
        if (subscriptions[i] == cb && rt == OPRT_OK) {
            subscriptions[i] = subscriptions[--count];
            break;
        }
    }
    return rt;
}

int main(int argc, char **argv)
{
    assert(!core_event_init());
    if (argc == 2 && !strcmp(argv[1], "ota")) {
        test_ota();
        return 0;
    }
    /* Activation is client data and can be queried before runtime setup. */
    assert(tuya_iot_activated(&(tuya_iot_client_t){.is_activated = true}));
    failure = "state_mutex";
    assert(tuya_iot_init(&client, &config) == OPRT_TIMEOUT);
    assert(!tuya_iot_client_get() && !semaphores && !count);
    failure = "tls";
    assert(tuya_iot_init(&client, &config) == OPRT_TIMEOUT);
    /* Exclude persistent IoT, OTA, TLS and event runtime locks from client counts. */
    assert(!__real_tuya_tls_init());
    mutexes = 0;
    const char *steps[] = {"register", "region", "regist_key", "semaphore", "upgrade_timer",
                           "cert_timer", "cert_start", "cert_man", EVENT_RSC_UPDATE, "cert_work",
                           "ota", "tuya_iot_dp", EVENT_MQTT_CONNECTED, "dispatch_mutex", "tuya_device_meta",
#if defined(ENABLE_DEVICE_TIMER) && ENABLE_DEVICE_TIMER
                           "tuya_device_timer", "timer_full_syn", "timer_sync", "timerCapability",
                           EVENT_DEVICE_META_REPORT, EVENT_RESET,
#endif
    };
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        failure = steps[i];
        assert(tuya_iot_init(&client, &config) == OPRT_TIMEOUT);
        assert(!tuya_iot_client_get() && tuya_iot_start(&client) != OPRT_OK);
        assert(!client.token_get.sem && !client.check_upgrade_timer && !client.schema);
        assert(!semaphores && !mutexes && !count);
        assert(!upgrade_timer && !cert_timer && !delayed && !tuya_cert_get_tls_event_cb());
    }

    failure = NULL;
    assert(!tuya_iot_init(&client, &config));
    assert(tuya_iot_client_get() == &client && !client.is_activated);
    assert(tuya_iot_init(&client, &config) == OPRT_RESOURCE_NOT_READY);
    tuya_iot_client_t other = {0};
    assert(tuya_iot_init(&other, &config) == OPRT_RESOURCE_NOT_READY);
    assert(tuya_iot_destroy(&other) == OPRT_INVALID_PARM && tuya_iot_client_get() == &client);
    assert(client.token_get.sem && client.check_upgrade_timer && semaphores == 1);
    assert(!tuya_iot_destroy(&client));
    assert(!semaphores && !upgrade_timer);

    /* A failed retry must preserve services retained by the previous client. */
    int shared_mutexes = mutexes;
    size_t shared_subscriptions = count;
    failure = "tuya_iot_dp";
    assert(tuya_iot_init(&client, &config) == OPRT_TIMEOUT);
    assert(cert_timer && delayed && shared_mutexes == mutexes && shared_subscriptions == count);
    failure = NULL;
    assert(!tuya_iot_init(&client, &config));
    assert(!tuya_iot_destroy(&client));
    assert(!semaphores && !upgrade_timer && shared_mutexes == mutexes && shared_subscriptions == count);
    return 0;
}
