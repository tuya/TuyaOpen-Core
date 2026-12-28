/* Drive the LAN worker explicitly and replace socket operations with local fixtures. */
#define TUYA_IOT_INTERNAL 1
#include <assert.h>
#include "core_api.h"
#include "core_network.h"
#include "lan_sock.h"
#include "tuya_lan.h"

static THREAD_FUNC_CB run;
static unsigned closed;
static unsigned opened;
static int fail_bind = -1, fail_alloc;
static bool fail_registration;
static int polls;

void *__real_core_malloc(size_t size);
void *__wrap_core_malloc(size_t size)
{
    if (fail_alloc > 0 && --fail_alloc == 0)
        return NULL;
    return __real_core_malloc(size);
}

int __wrap_core_net_socket_create(TUYA_PROTOCOL_TYPE_E type)
{
    int fd = type == PROTOCOL_TCP ? 10 : 11;
    opened |= 1u << fd;
    return fd;
}

int __wrap_core_net_set_reuse(int fd) { return OPRT_OK; }
int __wrap_core_net_listen(int fd, int backlog) { return OPRT_OK; }
int __wrap_core_net_bind(int fd, TUYA_IP_ADDR_T addr, uint16_t port)
{
    return fd == fail_bind ? -1 : OPRT_OK;
}

int __wrap_core_net_select(int maxfd, TUYA_FD_SET_T *reads, TUYA_FD_SET_T *writes, TUYA_FD_SET_T *errors,
                           uint32_t timeout)
{
    assert(maxfd == 12 && core_net_fd_isset(10, reads) && core_net_fd_isset(11, reads));
    polls++;
    tuya_sock_loop_disable();
    return 0;
}

int __real_core_queue_post(QUEUE_HANDLE queue, void *data, uint32_t timeout);
int __wrap_core_queue_post(QUEUE_HANDLE queue, void *data, uint32_t timeout)
{
    if (fail_registration)
        return OPRT_OS_ADAPTER_QUEUE_SEND_FAIL;
    return __real_core_queue_post(queue, data, timeout);
}

int __wrap_core_thread_create_and_start(THREAD_HANDLE *h, THREAD_ENTER_CB enter, THREAD_EXIT_CB exit_cb,
                                        THREAD_FUNC_CB func, const void *args, const THREAD_CFG_T *cfg)
{
    run = func;
    return OPRT_OK;
}

TUYA_ERRNO __wrap_core_net_close(int fd)
{
    assert(fd == 10 || fd == 11);
    assert(!(closed & (1u << fd)));
    closed |= (1u << fd);
    return 0;
}

static void on_read(int32_t fd) { assert(0); }

static void test_lan_init(void)
{
    tuya_iot_client_t client = {0};
    for (fail_bind = 10; fail_bind <= 11; fail_bind++) {
        opened = closed = 0;
        assert(tuya_lan_init(&client) == OPRT_SOCK_ERR);
        assert(opened == closed);
    }
    fail_bind = -1;

    /* Walk the allocations up to the first successful initialization. */
    for (int i = 1; i <= 16; ++i) {
        opened = closed = 0;
        fail_alloc = i;
        int ret = tuya_lan_init(&client);
        fail_alloc = 0;
        if (ret == OPRT_OK) {
            assert(opened == ((1u << 10) | (1u << 11)));
            assert(tuya_lan_suspend() == OPRT_RESOURCE_NOT_READY);
            run(NULL);
            assert(opened == closed && !tuya_sock_loop_is_inited());
            break;
        }
        assert(ret == OPRT_MALLOC_FAILED && opened == closed);
        assert(!tuya_sock_loop_is_inited() && i < 16);
    }

    /* A failed post closes both sockets. A retry must not attach to a
     * dedicated loop that has been asked to exit but has not run yet. */
    opened = closed = 0;
    fail_registration = true;
    assert(tuya_lan_init(&client) == OPRT_OS_ADAPTER_QUEUE_SEND_FAIL);
    assert(opened == closed && !tuya_get_sock_loop_terminate());
    fail_registration = false;
    opened = closed = 0;
    assert(tuya_lan_init(&client) == OPRT_RESOURCE_NOT_READY);
    assert(opened == closed);
    run(NULL);
    assert(!tuya_sock_loop_is_inited());

    /* A failed LAN registration must leave an existing shared loop intact. */
    assert(!tuya_sock_loop_init());
    opened = closed = 0;
    fail_registration = true;
    assert(tuya_lan_init(&client) == OPRT_OS_ADAPTER_QUEUE_SEND_FAIL);
    assert(opened == closed && tuya_sock_loop_shared() && tuya_get_sock_loop_terminate());
    fail_registration = false;
    opened = closed = 0;
    assert(!tuya_lan_init(&client));
    run(NULL);
    assert(polls == 1 && opened == closed && !tuya_sock_loop_is_inited());
}

int main(void)
{
    assert(!core_time_service_init());
    assert(!tuya_sock_loop_is_inited() && !tuya_sock_loop_shared());
    tuya_sock_loop_disable();
    test_lan_init();
    for (int i = 0; i < 20; i++) {
        closed = 0;
        assert(!tuya_sock_loop_init_lan());
        assert(!tuya_sock_loop_shared());
        assert(!tuya_reg_lan_sock((sloop_sock_t){.sock = 10, .read = on_read}));
        assert(!tuya_reg_lan_sock((sloop_sock_t){.sock = 11, .read = on_read}));
        assert(!tuya_unreg_lan_sock(10));
        tuya_sock_loop_disable();
        assert(tuya_sock_loop_is_inited());
        run(NULL);
        assert(!tuya_sock_loop_is_inited());
        assert(closed == ((1u << 10) | (1u << 11)));
    }
    assert(!tuya_sock_loop_init_lan());
    assert(!tuya_sock_loop_init());
    assert(tuya_sock_loop_shared());
    tuya_sock_loop_disable();
    run(NULL);
    assert(!tuya_sock_loop_shared());
}
