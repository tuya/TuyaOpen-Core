/**
 * @file mqtt_window.c
 * @brief Exercise the real coreMQTT QoS records with in-memory transport.
 * @copyright Copyright (c) 2026 Tuya Inc. All Rights Reserved.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* The service tests supply their own publishing stub in test.c. */
#define mqtt_client_publish transport_publish
#define core_system_get_millisecond mqtt_test_clock
#include "mqtt_client_wrapper.c"

static unsigned polls, poll_ms, probes, bytes_sent, read_ms, acks, messages;
static bool tls_ready, poll_error, stop_on_ack;
static uint8_t input[128];
static size_t received, available, chunk = 4;
static SYS_TIME_T tick;
static int peer = -1;
static bool delay_poll;
void test_queue_wake(void *handle, pthread_t receiver);

SYS_TIME_T mqtt_test_clock(void) { return tick; }

static void feed(const uint8_t *bytes, size_t len)
{
    assert(available + len <= sizeof(input));
    memcpy(input + available, bytes, len);
    available += len;
}

static void ack(uint16_t id)
{
    const uint8_t packet[] = {MQTT_PACKET_TYPE_PUBACK, 2, id >> 8, id & 0xff};
    feed(packet, sizeof(packet));
}

static void published(void *client, uint16_t id, void *arg)
{
    ++acks;
    if (stop_on_ack) {
        __poll_abort_set(client, 1);
    }
}

static void message(void *client, uint16_t id, const mqtt_client_message_t *msg, void *arg)
{
    assert(!strcmp(msg->topic, "d") && msg->length == 1 && msg->payload[0] == 'x');
    ++messages;
}

static int32_t send_bytes(tuya_transporter_t *network, const void *buf, size_t n)
{
    bytes_sent += n;
    return n;
}

static int32_t recv_bytes(tuya_transporter_t *network, void *buf, size_t n)
{
    tick += read_ms;
    if (n > chunk) {
        n = chunk;
    }
    if (n > available - received) {
        n = available - received;
    }
    memcpy(buf, input + received, n);
    received += n;
    return n;
}

OPERATE_RET tuya_transporter_poll_read(tuya_transporter_t t, int timeout_ms)
{
    assert(timeout_ms > 0);
    if (delay_poll) {
        usleep(timeout_ms * 1000);
    }
    if (timeout_ms == MQTT_RX_PROBE_MS) {
        ++probes;
    } else {
        ++polls;
        poll_ms += timeout_ms;
    }
    return poll_error ? -1 : received < available;
}
OPERATE_RET tuya_transporter_ctrl(tuya_transporter_t t, uint32_t cmd, void *arg)
{
    if (cmd == TUYA_TRANSPORTER_GET_TCP_SOCKET) {
        *(int *)arg = peer;
        return peer < 0 ? OPRT_COM_ERROR : OPRT_OK;
    }
    assert(cmd == TUYA_TRANSPORTER_TLS_PENDING);
    *(int *)arg = tls_ready ? available - received : 0;
    return OPRT_OK;
}
OPERATE_RET tuya_transporter_poll_write(tuya_transporter_t t, int timeout_ms) { return 0; }
OPERATE_RET tuya_transporter_close(tuya_transporter_t t) { return OPRT_OK; }

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void *idle_yield(void *arg)
{
    assert(mqtt_client_yield(arg) == MQTT_STATUS_SUCCESS);
    return NULL;
}

static pthread_t begin_idle(mqtt_client_context_t *ctx)
{
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, idle_yield, ctx));
    uint64_t deadline = monotonic_ms() + 500;
    while (__atomic_load_n(&ctx->wake_state, __ATOMIC_ACQUIRE) != MQTT_WAKE_WAITING) {
        assert(monotonic_ms() < deadline);
        usleep(1000);
    }
    usleep(10000);
    return thread;
}

static void test_idle_wake(mqtt_client_context_t *ctx)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[0];
    mqtt_wake_open(ctx);
    assert(ctx->wake_port);
    int fd = ctx->wake_fd;
    mqtt_wake_open(ctx);
    assert(ctx->wake_fd == fd);
    ctx->io_activity = 0;
    ctx->reply_window_until = 0;
    uint64_t start = monotonic_ms();
    assert(mqtt_client_yield(ctx) == MQTT_STATUS_SUCCESS);
    assert(monotonic_ms() - start >= MQTT_IDLE_POLL_MS - 10);
    start = monotonic_ms();
    assert(mqtt_client_yield_until(ctx, tick + 40) == MQTT_STATUS_SUCCESS);
    uint64_t elapsed = monotonic_ms() - start;
    assert(elapsed >= 30 && elapsed < 300);

    /* Work between drain and select must not cost another idle interval. */
    mqtt_client_wake(ctx);
    start = monotonic_ms();
    assert(mqtt_client_yield(ctx) == MQTT_STATUS_SUCCESS);
    assert(monotonic_ms() - start < 300);

    pthread_t thread = begin_idle(ctx);
    start = monotonic_ms();
    test_queue_wake(ctx, thread);
    assert(ctx->wake_state == MQTT_WAKE_PENDING);
    assert(mqtt_client_yield(ctx) == MQTT_STATUS_SUCCESS);
    assert(ctx->wake_state == MQTT_WAKE_IDLE);
    assert(monotonic_ms() - start < 300);
    uint8_t byte;
    assert(core_net_recvfrom(fd, &byte, 1, NULL, NULL) < 0);

    /* The broker socket alone also interrupts the combined wait. */
    thread = begin_idle(ctx);
    start = monotonic_ms();
    assert(write(pair[1], "a", 1) == 1);
    assert(!pthread_join(thread, NULL));
    assert(monotonic_ms() - start < 300);
    assert(read(pair[0], &byte, 1) == 1 && byte == 'a');

    /* A queued publish cannot starve a simultaneously readable PUBACK. */
    unsigned before = acks;
    ack(transport_publish(ctx, "dp", NULL, 0, MQTT_QOS_1));
    ctx->io_activity = 0;
    mqtt_client_wake(ctx);
    assert(mqtt_client_yield(ctx) == MQTT_STATUS_SUCCESS && acks == before + 1);

    ctx->io_activity = 0;
    thread = begin_idle(ctx);
    start = monotonic_ms();
    __poll_abort_set(ctx, 1);
    assert(!pthread_join(thread, NULL));
    assert(monotonic_ms() - start < 300 && ctx->refs == 1);
    __poll_abort_set(ctx, 0);
    close(pair[0]);
    close(pair[1]);
    peer = -1;
    core_net_close(fd);
    ctx->wake_port = 0;
    ctx->wake_fd = -1;
    /* Simulate a port with no loopback, with real time spent in each slice. */
    delay_poll = true;
    thread = begin_idle(ctx);
    start = monotonic_ms();
    mqtt_client_wake(ctx);
    assert(!pthread_join(thread, NULL));
    assert(monotonic_ms() - start < 300);
    delay_poll = false;

    mqtt_client_context_t *owner = mqtt_client_new();
    assert(owner);
    mqtt_wake_open(owner);
    assert(owner->wake_port);
    fd = owner->wake_fd;
    mqtt_client_free(owner);
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    puts("PASS idle MQTT: full idle wait, pre-poll wake, queued burst, inbound data, PUBACK, stop, fallback, close");
}

void test_mqtt_window(void)
{
    mqtt_client_context_t ctx = {.refs = 1, .link_state = MQTT_LINK_CONNECTED};
    ctx.network = (tuya_transporter_t)&ctx;
    TransportInterface_t transport = {.pNetworkContext = &ctx.network, .recv = recv_bytes, .send = send_bytes};
    MQTTFixedBuffer_t buffer = {.pBuffer = ctx.mqttbuffer, .size = sizeof(ctx.mqttbuffer)};
    MQTTContext_t *mq = &ctx.mqclient;
    assert(MQTT_Init(mq, &transport, __mqtt_client_get_current_time, core_mqtt_library_callback, &buffer) == MQTTSuccess);
    assert(MQTT_InitStatefulQoS(mq, ctx.outgoing_records, MQTT_WRAPPER_MAX_PENDING,
                                ctx.incoming_records, MQTT_WRAPPER_MAX_PENDING) == MQTTSuccess);
    mq->connectStatus = MQTTConnected;
    ctx.config.on_published = published;
    ctx.config.on_message = message;
    core_mqtt_registry_add(&ctx);
    for (int id = 1; id <= MQTT_WRAPPER_MAX_PENDING; ++id) {
        assert(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1) == id);
    }
    unsigned sent = bytes_sent;
    uint16_t next = mq->nextPacketId;
    assert(!transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1));
    assert(bytes_sent == sent && mq->nextPacketId == next && ctx.refs == 1);
    assert(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_0) == next);

    /* Consume a real PUBACK for an entry in the middle, then reuse just that slot. */
    ack(5);
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS);
    assert(acks == 1 && received == available && !polls && probes == 1);
    assert(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1) == next + 1);
    assert(!transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1));
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && !polls);
    /* No local descriptor: fall back to bounded transport slices. */
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && polls == (MQTT_IDLE_POLL_MS + 49) / 50);
    assert(probes == 1);
    poll_ms = 0;
    assert(mqtt_client_yield_until(&ctx, tick + 37) == MQTT_STATUS_SUCCESS && poll_ms == 37);
    assert(mqtt_client_yield_until(&ctx, tick) == MQTT_STATUS_SUCCESS && poll_ms == 37);
    puts("PASS coreMQTT: full window, QoS 0, out-of-order PUBACK, slot reuse and idle poll");

    /* Three separate records readable on the socket, before the next slow write. */
    ack(1);
    ack(2);
    ack(3);
    /* A nearer service deadline can also stop an active receive batch. */
    read_ms = 3;
    assert(mqtt_client_yield_until(&ctx, tick + 3) == MQTT_STATUS_SUCCESS);
    assert(acks == 2 && available - received == 8 && ctx.read_timeout_override_ms == 3);
    read_ms = 0;
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS);
    assert(acks == 4 && probes == 3 && received == available);

    /* Buffered TLS records need no socket poll. Stop after four packets. */
    tls_ready = true;
    ack(4);
    for (unsigned id = 6; id <= 9; ++id) {
        ack(id);
    }
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS);
    assert(acks == 8 && probes == 3 && available - received == 4);
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && acks == 9);
    tls_ready = false;

    /* Two packets in one read. The second is already inside coreMQTT. */
    chunk = 8;
    ack(10);
    ack(next + 1);
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && acks == 11 && mq->index == 0);

    /* The time budget can end a batch before the packet limit. */
    chunk = 4;
    read_ms = MQTT_RX_BATCH_MS / 2;
    for (int i = 0; i < 3; ++i) {
        ack(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1));
    }
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && acks == 13);
    read_ms = 0;
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && acks == 14);

    /* A fragmented inbound command is preserved and dispatched before its following ACK. */
    const uint8_t command[] = {MQTT_PACKET_TYPE_PUBLISH, 4, 0, 1, 'd', 'x'};
    feed(command, 2);
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && !messages && mq->index == 2);
    feed(command + 2, 4);
    ack(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1));
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && messages == 1 && acks == 15);

    test_idle_wake(&ctx);
    /* Stop requested in a callback must prevent the next read. */
    stop_on_ack = true;
    ack(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1));
    ack(transport_publish(&ctx, "dp", NULL, 0, MQTT_QOS_1));
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_SUCCESS && acks == 17);
    assert(available - received == 4);
    stop_on_ack = false;
    __poll_abort_set(&ctx, 0);
    poll_error = true;
    assert(mqtt_client_yield(&ctx) == MQTT_STATUS_NETWORK_TIMEOUT && acks == 18);
    assert(ctx.refs == 1 && __link_state_get(&ctx) == MQTT_LINK_DISCONNECTED);
    core_mqtt_registry_remove(&ctx);
    puts("PASS coreMQTT: socket/TLS/buffer bursts, fairness, fragmented input, stop and poll failure");
}
