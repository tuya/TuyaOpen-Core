/* Exercise the client worker and packet reader with a silent local peer. */
#include <assert.h>
#include <poll.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "core_api.h"
#include "core_netif.h"
#include "tuya_ai_client.h"
#include "tuya_ai_private.h"
#include "tuya_iot.h"
#include "tuya_svc_netmgr.h"
#include "tuya_transporter.h"

static tuya_iot_client_t client;
static sem_t waiting;
static int sockets[2];
static int remaining;
enum read_mode { RUNNING, AUTH, BEFORE_READ, BODY_RETRY };
static enum read_mode scenario;
static bool timeout_once;
static bool blocked;

tuya_iot_client_t *__wrap_tuya_iot_client_get(void) { return &client; }
NETWORK_STATUS_E __wrap_tuya_svc_netmgr_get_status(void) { return NETWORK_STATUS_MQTT; }
int __wrap_core_time_check_time_sync(void) { return OPRT_OK; }
int __wrap_core_netif_get_ip(NW_IP_S *ip)
{
    strcpy(ip->ip, "127.0.0.1");
    return OPRT_OK;
}

int __wrap_tuya_ai_mq_ser_cfg_req(void) { return OPRT_OK; }
int __wrap_tuya_ai_basic_client_hello(AI_SERVER_CFG_INFO_T *cfg, AI_SECURITY_CFG_T *security) { return OPRT_OK; }
int __real_tuya_ai_auth_resp(void);
int __wrap_tuya_ai_auth_resp(void)
{
    if (scenario == BEFORE_READ) {
        /* Stop after the worker has committed to this state but before it
         * starts the first read. No socket has been published yet. */
        assert(!sem_post(&waiting));
        while (!ai_client_is_stopping())
            core_system_sleep(1);
        return __real_tuya_ai_auth_resp();
    }
    return scenario == AUTH ? __real_tuya_ai_auth_resp() : OPRT_OK;
}

static int read_packet(tuya_transporter_t t, uint8_t *buf, int len, int timeout)
{
    assert(scenario != BEFORE_READ && timeout == 10000);
    if (!remaining) {
        if (timeout_once) {
            timeout_once = false;
            return OPRT_RESOURCE_NOT_READY;
        }
        assert(!blocked);
        blocked = true;
        assert(!sem_post(&waiting));
    }
    struct pollfd pfd = {.fd = sockets[0], .events = POLLIN};
    int ready = poll(&pfd, 1, timeout);
    assert(ready >= 0);
    if (!ready)
        return OPRT_RESOURCE_NOT_READY;
    int n = recv(pfd.fd, buf, len, 0);
    assert(n >= 0 && n <= remaining);
    remaining -= n;
    return n;
}

static int ctrl(tuya_transporter_t t, uint32_t cmd, void *arg)
{
    if (cmd == TUYA_TRANSPORTER_GET_TCP_SOCKET) {
        assert(scenario != BEFORE_READ);
        *(int *)arg = sockets[0];
    }
    return OPRT_OK;
}

tuya_transporter_t __wrap_tuya_transporter_create(TUYA_TRANSPORT_TYPE_E type, tuya_transporter_t dependency)
{
    static struct tuya_transporter_inter_t transport = {.f_read = read_packet, .f_ctrl = ctrl};
    return &transport;
}

int main(void)
{
    /* A v2 header with sequence 1 and a 16-byte payload. Stop during
     * authentication, a fresh header, a partial header, length and body. */
    const uint8_t packet[] = {2, 0, 1, 0, 16, 0, 0, 0, 0, 0};
    const struct {
        const char *name;
        int bytes;
        enum read_mode mode;
    } cases[] = {
        {"auth response", 0, AUTH},
        {"header", 0, RUNNING},
        {"partial header", 1, RUNNING},
        {"length", 5, RUNNING},
        {"body", sizeof(packet), RUNNING},
        {"body after ordinary timeout", sizeof(packet), BODY_RETRY},
        {"stop before read", 0, BEFORE_READ},
    };
    AI_SECURITY_CFG_T cfg = {0};
    assert(!sem_init(&waiting, 0, 0));
    client.mqctx.is_inited = true;
    assert(!core_time_service_init());
    assert(!core_event_init());
    assert(!core_sw_timer_init());
    assert(!core_workq_init());
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
        remaining = cases[i].bytes;
        scenario = cases[i].mode;
        /* A normal body timeout must still retry before stop is requested. */
        timeout_once = (scenario == BODY_RETRY);
        blocked = false;
        assert(write(sockets[1], packet, remaining) == remaining);
        assert(!tuya_ai_client_init(NULL, &cfg));
        assert(!sem_wait(&waiting));
        uint64_t start = core_system_get_millisecond();
        tuya_ai_client_deinit();
        unsigned elapsed = core_system_get_millisecond() - start;
        printf("%s stopped in %u ms\n", cases[i].name, elapsed);
        assert(elapsed < 1000);
        assert(!remaining && !timeout_once);
        assert(blocked == (scenario != BEFORE_READ));
        tuya_ai_client_deinit();
        /* Stopping the reader must leave the sending side open. */
        assert(write(sockets[0], "x", 1) == 1);
        char ch;
        assert(read(sockets[1], &ch, 1) == 1 && ch == 'x');
        close(sockets[0]);
        close(sockets[1]);
    }
    assert(!sem_destroy(&waiting));
    return 0;
}
