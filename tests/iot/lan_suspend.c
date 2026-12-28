/* Delay the LAN worker until suspension has already been requested. */
#define TUYA_IOT_INTERNAL 1
#include <assert.h>
#include "core_api.h"
#include "core_network.h"
#include "lan_sock.h"

static THREAD_FUNC_CB run;
static unsigned closed;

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

int main(void)
{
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
