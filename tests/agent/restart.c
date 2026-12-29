/* Linux offline test using the agent_demo libraries and real Agent workers. */
#include <assert.h>
#include <semaphore.h>
#include <string.h>
#include "core_api.h"
#include "core_event_info.h"
#include "tuya_ai_agent.h"
#include "tuya_ai_internal.h"
#include "tuya_iot.h"
#include "tuya_svc_netmgr.h"

static tuya_iot_client_t client;
static sem_t idle, proceed;
static bool callback = false, backoff = false;
static int clients = 0, inputs = 0, outputs = 0, senders = 0;
static int run_removed = 0, close_removed = 0;

tuya_iot_client_t *__wrap_tuya_iot_client_get(void) { return &client; }

NETWORK_STATUS_E __wrap_tuya_svc_netmgr_get_status(void)
{
    if (backoff)
        return NETWORK_STATUS_MQTT;
    if (callback) {
        assert(!sem_wait(&proceed));
        assert(!core_event_publish(EVENT_AI_CLIENT_RUN, NULL));
    }
    assert(!sem_post(&idle));
    return NETWORK_STATUS_OFFLINE;
}

int __real_core_thread_create_and_start(THREAD_HANDLE *, THREAD_ENTER_CB, THREAD_EXIT_CB, THREAD_FUNC_CB,
                                        const void *, const THREAD_CFG_T *);
int __wrap_core_thread_create_and_start(THREAD_HANDLE *h, THREAD_ENTER_CB enter, THREAD_EXIT_CB exit,
                                        THREAD_FUNC_CB fn, const void *arg, const THREAD_CFG_T *cfg)
{
    int rt = __real_core_thread_create_and_start(h, enter, exit, fn, arg, cfg);
    if (!rt) {
        clients += !strcmp(cfg->thrdname, "ai_client");
        inputs += !strcmp(cfg->thrdname, "ai_agent_input");
        outputs += !strcmp(cfg->thrdname, "ai_agent_output");
        senders += !strcmp(cfg->thrdname, "ai_biz_thread");
    }
    return rt;
}

int __real_core_event_unsubscribe(const char *, const char *, EVENT_SUBSCRIBE_CB);
int __wrap_core_event_unsubscribe(const char *name, const char *desc, EVENT_SUBSCRIBE_CB cb)
{
    int rt = __real_core_event_unsubscribe(name, desc, cb);
    if (!rt && !strcmp(desc, "ai.biz")) {
        run_removed += !strcmp(name, EVENT_AI_CLIENT_RUN);
        close_removed += !strcmp(name, EVENT_AI_CLIENT_CLOSE);
    }
    return rt;
}

int __wrap_core_time_check_time_sync(void) { return OPRT_OK; }
int __wrap_tuya_ai_basic_setup(void)
{
    assert(backoff);
    assert(!sem_post(&idle));
    return OPRT_COM_ERROR;
}

int __wrap_tuya_ai_http_get_secret_key(UCHAR_T *key) { return OPRT_OK; }
int __wrap_tuya_ai_basic_session_new(AI_SESSION_NEW_ATTR_T *session, char *data, UINT_T len) { return OPRT_OK; }
int __wrap_tuya_ai_basic_uuid_v4(char *id)
{
    strcpy(id, "offline");
    return OPRT_OK;
}

static int no_data(AI_BIZ_ATTR_INFO_T *attr, AI_BIZ_HEAD_INFO_T *head, char **data)
{
    return OPRT_RESOURCE_NOT_READY;
}

static void shutdown_done(void *arg)
{
    assert(!sem_post(&proceed));
}

static int stop_on_connect(AI_ALERT_TYPE_E type)
{
    if (type == AT_NETWORK_CONNECTED) {
        AI_AGENT_CFG_T cfg = {0};
        tuya_ai_agent_deinit();
        assert(tuya_ai_agent_init(&cfg) == OPRT_RESOURCE_NOT_READY);
        /* The system queue processes this after the deferred shutdown. */
        assert(!core_workq_schedule(WORKQ_SYSTEM, shutdown_done, NULL));
    }
    return OPRT_OK;
}

static int first_alert(AI_ALERT_TYPE_E type) { return type == AT_NETWORK_CFG ? 1 : OPRT_OK; }
static int second_alert(AI_ALERT_TYPE_E type) { return type == AT_NETWORK_CFG ? 2 : OPRT_OK; }

int main(int argc, char **argv)
{
    assert(argc == 2);
    bool session = !strcmp(argv[1], "session");
    bool early = !strcmp(argv[1], "early");
    callback = !strcmp(argv[1], "callback");
    backoff = !strcmp(argv[1], "backoff");
    assert(!sem_init(&idle, 0, 0));
    assert(!sem_init(&proceed, 0, 0));
    client.mqctx.is_inited = true;
    assert(!core_time_service_init());
    assert(!core_event_init());
    assert(!core_sw_timer_init());
    assert(!core_workq_init());

    for (int n = 1; n <= 3; ++n) {
        AI_AGENT_CFG_T cfg = {0};
        cfg.output.alert_cb = n == 1 ? first_alert : second_alert;
        if (callback)
            cfg.output.alert_cb = stop_on_connect;
        assert(!tuya_ai_agent_init(&cfg));
        assert(clients == n && inputs == n);
#if !defined(AI_OUTPUT_RINGBUF_SIZE) || AI_OUTPUT_RINGBUF_SIZE > 0
        assert(outputs == n);
#else
        assert(!outputs);
#endif
        assert(client.mqctx.protocol_list && client.mqctx.protocol_list->id == 9000);
        if (callback)
            assert(!sem_post(&proceed));
        else
            assert(tuya_ai_output_alert(AT_NETWORK_CFG) == (n == 1 ? 1 : 2));
        if (!early)
            assert(!sem_wait(&idle));
        if (session) {
            /* Exercise the lazy Biz allocation and sender without a cloud connection. */
            assert(!core_event_publish(EVENT_AI_CLIENT_RUN, NULL));
            AI_SESSION_CFG_T send = {.send_num = 1};
            send.send[0].get_cb = no_data;
            char id[AI_UUID_V4_LEN] = {0};
            assert(!tuya_ai_biz_crt_session(0, 0, &send, NULL, 0, NULL, id));
            assert(senders == n);
        }
        if (callback)
            assert(!sem_wait(&proceed));
        else
            tuya_ai_agent_deinit();
        assert(!client.mqctx.protocol_list);
        assert(run_removed == n && close_removed == n);
        assert(!tuya_ai_output_alert(AT_NETWORK_CFG));
        assert(!tuya_ai_agent_is_ready());
    }
    tuya_ai_agent_deinit();
    assert(!sem_destroy(&idle));
    assert(!sem_destroy(&proceed));
    return 0;
}
