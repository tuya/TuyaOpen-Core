/**
 * @file mqtt_client_wrapper.c
 * @brief coreMQTT client wrapper: connection lifecycle, publish/subscribe and
 * the receive loop over the transport layer.
 *
 * mqtt_client_new()/mqtt_client_free() own the client object;
 * mqtt_client_init()/mqtt_client_deinit() configure and tear down the coreMQTT
 * context with its TLS transport; connect/disconnect, subscribe/unsubscribe
 * and publish forward to coreMQTT; mqtt_client_yield() drives the receive loop
 * and dispatches incoming packets to the library callback. A registry of live
 * contexts backs the time and transport helper callbacks.
 *
 * @copyright Copyright (c) 2025 Tuya Inc. All Rights Reserved.
 */
#include "tuya_error_code.h"
#include "core_mqtt_config.h"
#include "core_mqtt.h"

#include "mqtt_client_interface.h"

#include "tuya_tls.h"
#include "tuya_transporter.h"
#include "core_log.h"
#include "core_system.h"
#include "core_memory.h"
#include "core_mutex.h"
#include "core_network.h"

#define log_debug PR_DEBUG
#define log_error PR_ERR

#define MQTT_WRAPPER_MAX_PENDING 10

/* coreMQTT is not thread-safe: the cloud task runs MQTT_ProcessLoop while
 * P2P/DP/OTA callbacks publish from other tasks. Serialize every coreMQTT
 * operation. The core mutex is recursive, so a publish issued from inside the
 * receive callback (same thread) still works.
 *
 * The connect/disconnect path runs under a separate conn lock and keeps the
 * TCP/TLS handshake outside this lock (see mqtt_client_connect): holding it
 * across the handshake was the main cause of multi-second P2P publish waits.
 * Publishers now fail fast while the link is CONNECTING.
 *
 * mqtt_client_yield() waits for socket readability *without* holding the MQTT
 * lock (option B): an idle link does not block a publisher, and an IoT device
 * wakes once per MQTT_IDLE_POLL_MS instead of every 200 ms. mbedtls-buffered
 * plaintext is detected through TUYA_TRANSPORTER_TLS_PENDING before waiting.
 * After unlocking, it sleeps MQTT_YIELD_GAP_MS so a burst of back-to-back
 * packets cannot starve a publisher between iterations. */
static MUTEX_HANDLE s_mqtt_lock = NULL;

/* Give a publisher blocked on s_mqtt_lock one scheduling window after the
 * receiver releases it. A port with a coarse scheduler tick may round a 1 ms
 * delay up to the tick (for example 10 ms), still far above what the cloud
 * link needs. */
#define MQTT_YIELD_GAP_MS 1

/* Bound consecutive receive passes so a busy socket cannot starve publishes.
 * core_net_select treats a zero timeout as an indefinite wait. */
#define MQTT_RX_BATCH_MAX 4U
#define MQTT_RX_BATCH_MS  20U
#define MQTT_RX_PROBE_MS  1

static inline void __mqtt_lock(void)
{
    if (s_mqtt_lock != NULL) {
        core_mutex_lock(s_mqtt_lock);
    }
}

static inline void __mqtt_unlock(void)
{
    if (s_mqtt_lock != NULL) {
        core_mutex_unlock(s_mqtt_lock);
    }
}

/* Serializes connect/disconnect (including the TCP/TLS handshake and close)
 * between the cloud task and an application thread calling
 * tuya_mqtt_start/stop. Lock order is always conn_lock -> mqtt_lock; publishers
 * take only mqtt_lock and never wait here. */
static MUTEX_HANDLE s_conn_lock = NULL;

static inline void __conn_lock(void)
{
    if (s_conn_lock != NULL) {
        core_mutex_lock(s_conn_lock);
    }
}

static inline void __conn_unlock(void)
{
    if (s_conn_lock != NULL) {
        core_mutex_unlock(s_conn_lock);
    }
}

typedef struct {
    mqtt_client_config_t config;
    MQTTContext_t mqclient;
    tuya_transporter_t network;
    /* Link state for fail-fast publishers: coreMQTT may only be touched while
     * CONNECTED, and the transport connect/handshake runs outside the MQTT
     * lock. Read with atomics from publisher threads. */
    volatile int link_state;
    /* Lifetime references: 1 for the owner of the client object, +1 for every
     * public call in flight. mqtt_client_free() drops the owner's reference
     * and waits for the rest, closing the free-after-lock window where a
     * publisher blocked on s_mqtt_lock would touch freed memory. */
    volatile int refs;
    /* Set before waking the idle poll, without taking the connection lock. */
    volatile int poll_abort;
    /* One nonblocking loopback socket per client. Once published it stays
     * valid through reconnects until the last client reference is gone. */
    int wake_fd;
    uint16_t wake_port;
    int wake_state;
    /* Skip one idle poll after a send or receive. A bounded publish batch
     * must give ProcessLoop a turn without sleeping a second between batches. */
    volatile int io_activity;
    /* Give the DP work queue time to post its response before going idle. */
    uint64_t reply_window_until;
    /* One-shot receive timeout for the next network_read (0 = default cap).
     * Written and consumed on the cloud task only; set when draining. */
    int read_timeout_override_ms;
    uint8_t mqttbuffer[CORE_MQTT_BUFFER_SIZE];
    /* Since coreMQTT v2.x, QoS1/QoS2 require state records (initialized by
     * MQTT_InitStatefulQoS) */
    MQTTPubAckInfo_t outgoing_records[MQTT_WRAPPER_MAX_PENDING];
    MQTTPubAckInfo_t incoming_records[MQTT_WRAPPER_MAX_PENDING];
} mqtt_client_context_t;

#define MQTT_LINK_DISCONNECTED 0
#define MQTT_LINK_CONNECTING   1
#define MQTT_LINK_CONNECTED    2
#define MQTT_LINK_DEAD         3 /* deinit/free: no further use */

static inline int __link_state_get(const mqtt_client_context_t *context)
{
    return __atomic_load_n(&context->link_state, __ATOMIC_ACQUIRE);
}

static inline void __link_state_set(mqtt_client_context_t *context, int state)
{
    __atomic_store_n(&context->link_state, state, __ATOMIC_RELEASE);
}

/* Take a lifetime reference. Returns false once the owner has freed the
 * object (refs reached 0), in which case the caller must not touch it. */
static inline bool __client_ref(mqtt_client_context_t *context)
{
    int refs = __atomic_load_n(&context->refs, __ATOMIC_ACQUIRE);

    while (refs > 0) {
        if (__atomic_compare_exchange_n(&context->refs, &refs, refs + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

static inline void __client_unref(mqtt_client_context_t *context)
{
    (void)__atomic_sub_fetch(&context->refs, 1, __ATOMIC_ACQ_REL);
}

enum { MQTT_WAKE_IDLE, MQTT_WAKE_WAITING, MQTT_WAKE_PENDING };

/* Connect already owns both locks. Allocate the optional descriptor only
 * after the cloud connection succeeds, so it cannot take the last TCP slot. */
static void mqtt_wake_open(mqtt_client_context_t *context)
{
    if (context->wake_port || context->wake_fd < 0) {
        return;
    }
    int fd = core_net_socket_create(PROTOCOL_UDP);
    uint16_t port = 0;
    if (fd >= 0 && fd < (int)(sizeof(TUYA_FD_SET_T) * 8) && core_net_set_block(fd, false) == OPRT_OK &&
        core_net_bind(fd, TY_IPADDR_LOOPBACK, 0) == 0 && core_net_getsockname(fd, NULL, &port) == OPRT_OK && port) {
        context->wake_fd = fd;
        context->wake_port = port;
        return;
    }
    if (fd >= 0) {
        core_net_close(fd);
    }
    context->wake_fd = -1;
    PR_WARN("MQTT loopback unavailable, using sliced idle poll");
}

void mqtt_client_wake(void *client)
{
    mqtt_client_context_t *context = client;
    if (!context || !__client_ref(context)) {
        return;
    }
    /* Coalesce notifications, never the publishes. The exchange also
     * remembers work queued between the service drain and the idle wait. */
    int prev = __atomic_exchange_n(&context->wake_state, MQTT_WAKE_PENDING, __ATOMIC_ACQ_REL);
    if (prev == MQTT_WAKE_WAITING && context->wake_port) {
        uint8_t byte = 1;
        /* Best effort: the next poll timeout still services the queue. */
        core_net_send_to(context->wake_fd, &byte, sizeof(byte), TY_IPADDR_LOOPBACK, context->wake_port);
    }
    __client_unref(context);
}

static inline int __poll_abort_get(const mqtt_client_context_t *context)
{
    return __atomic_load_n(&context->poll_abort, __ATOMIC_ACQUIRE);
}

static inline void __poll_abort_set(mqtt_client_context_t *context, int abort)
{
    __atomic_store_n(&context->poll_abort, abort, __ATOMIC_RELEASE);
    if (abort) {
        mqtt_client_wake(context);
    }
}

/* The MQTTContext_t of coreMQTT v5.0.2 has no userData field: the wrapper
 * keeps its own registry and the event callback looks up the wrapper context
 * by pContext pointer */
#define MQTT_WRAPPER_MAX_CLIENTS 4
static mqtt_client_context_t *s_ctx_registry[MQTT_WRAPPER_MAX_CLIENTS];

static void core_mqtt_registry_add(mqtt_client_context_t *context)
{
    for (int i = 0; i < MQTT_WRAPPER_MAX_CLIENTS; i++) {
        if (s_ctx_registry[i] == NULL) {
            s_ctx_registry[i] = context;
            return;
        }
    }
    log_error("mqtt wrapper registry full");
}

static void core_mqtt_registry_remove(mqtt_client_context_t *context)
{
    for (int i = 0; i < MQTT_WRAPPER_MAX_CLIENTS; i++) {
        if (s_ctx_registry[i] == context) {
            s_ctx_registry[i] = NULL;
            return;
        }
    }
}

static mqtt_client_context_t *core_mqtt_registry_find(const MQTTContext_t *mqclient)
{
    for (int i = 0; i < MQTT_WRAPPER_MAX_CLIENTS; i++) {
        if (s_ctx_registry[i] != NULL && &s_ctx_registry[i]->mqclient == mqclient) {
            return s_ctx_registry[i];
        }
    }
    return NULL;
}

static void core_mqtt_library_callback(struct MQTTContext *pContext, struct MQTTPacketInfo *pPacketInfo,
                                       struct MQTTDeserializedInfo *pDeserializedInfo)
{
    mqtt_client_context_t *context = core_mqtt_registry_find(pContext);
    if (context == NULL) {
        log_error("mqtt callback: context not found");
        return;
    }

    /* A packet was consumed: the next yield drains without a long poll. */
    __atomic_store_n(&context->io_activity, 1, __ATOMIC_RELEASE);

    uint16_t msgid = pDeserializedInfo->packetIdentifier;

    /* Handle incoming publish. The lower 4 bits of the publish packet
     * type is used for the dup, QoS, and retain flags. Hence masking
     * out the lower bits to check if the packet is publish. */
    if ((pPacketInfo->type & 0xF0U) == MQTT_PACKET_TYPE_PUBLISH) {
        context->reply_window_until = core_system_get_millisecond() + 250U;
        if (context->config.on_message == NULL) {
            return;
        }

        char *topic = core_malloc(pDeserializedInfo->pPublishInfo->topicNameLength + 1);
        if (topic == NULL) {
            return;
        }
        memcpy(topic, pDeserializedInfo->pPublishInfo->pTopicName, pDeserializedInfo->pPublishInfo->topicNameLength);
        topic[pDeserializedInfo->pPublishInfo->topicNameLength] = '\0';

        context->config.on_message(context, msgid,
                                   &(const mqtt_client_message_t){
                                       .topic = topic,
                                       .payload = pDeserializedInfo->pPublishInfo->pPayload,
                                       .length = pDeserializedInfo->pPublishInfo->payloadLength,
                                       .qos = pDeserializedInfo->pPublishInfo->qos,
                                   },
                                   context->config.userdata);
        core_free(topic);

    } else {
        switch (pPacketInfo->type) {
        case MQTT_PACKET_TYPE_SUBACK:
            log_debug("MQTT_PACKET_TYPE_SUBACK id:%d", msgid);
            if (context->config.on_subscribed) {
                context->config.on_subscribed(context, msgid, context->config.userdata);
            }
            break;

        case MQTT_PACKET_TYPE_UNSUBACK:
            log_debug("MQTT_PACKET_TYPE_UNSUBACK id:%d", msgid);
            if (context->config.on_unsubscribed) {
                context->config.on_unsubscribed(context, msgid, context->config.userdata);
            }
            break;

        case MQTT_PACKET_TYPE_PUBACK:
            log_debug("MQTT_PACKET_TYPE_PUBACK id:%d", msgid);
            if (context->config.on_published) {
                context->config.on_published(context, msgid, context->config.userdata);
            }
            break;

        default:
            log_debug("type:0x%02x, id:%d", pPacketInfo->type, msgid);
        }
    }
}

void *mqtt_client_new(void)
{
    mqtt_client_context_t *context = core_malloc(sizeof(mqtt_client_context_t));

    if (context != NULL) {
        memset(context, 0, sizeof(mqtt_client_context_t));
        context->refs = 1; /* owner reference, dropped by mqtt_client_free() */
    }
    return context;
}

void mqtt_client_free(void *client)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL) {
        return;
    }

    /* Wake the receiver before waiting for the connection lock it holds. */
    __poll_abort_set(context, 1);

    __conn_lock();
    __mqtt_lock();
    __link_state_set(context, MQTT_LINK_DEAD);
    __mqtt_unlock();
    __conn_unlock();

    /* Drop the owner reference, then wait for calls that were already in
     * flight. A caller that entered before DEAD holds a reference and will
     * re-check the state under the MQTT lock, so it never touches the
     * transport. */
    __client_unref(context);
    uint64_t wait_start = core_system_get_millisecond();
    while (__atomic_load_n(&context->refs, __ATOMIC_ACQUIRE) > 0) {
        if (core_system_get_millisecond() - wait_start >= 2000ULL) {
            /* An abnormal caller still holds a pointer: leaking this object is
             * strictly safer than freeing memory that caller will touch. */
            PR_ERR("mqtt client free: %d reference(s) still held, leaking context",
                   __atomic_load_n(&context->refs, __ATOMIC_ACQUIRE));
            return;
        }
        core_system_sleep(1);
    }
    if (context->wake_port) {
        core_net_close(context->wake_fd);
    }
    core_free(context);
}

static int network_write(NetworkContext_t *pNetwork, const unsigned char *pMsg, size_t len)
{
    /* pNetworkContext points at the wrapper context (opaque to coreMQTT), so
     * the helpers can also see the one-shot read timeout. */
    mqtt_client_context_t *context = (mqtt_client_context_t *)pNetwork;
    tuya_transporter_t transporter = context->network;
    uint64_t t0 = core_system_get_millisecond();
    int result = tuya_transporter_write(transporter, (uint8_t *)pMsg, len, 0);

    /* Diagnosis: a TLS write that blocks is what makes a publish hold the
     * serialization lock for seconds (or, unlocked, blocks the caller). */
    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt write took %ums len=%u ret=%d", (unsigned)(core_system_get_millisecond() - t0), (unsigned)len,
                result);
    }
    return result;
}

static int network_read(NetworkContext_t *pNetwork, unsigned char *pMsg, size_t len)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)pNetwork;
    tuya_transporter_t transporter = context->network;

    tuya_tls_config_t *tls_config = NULL;

    tuya_transporter_ctrl(transporter, TUYA_TRANSPORTER_GET_TLS_CONFIG, &tls_config);

    int timeout = tls_config ? tls_config->timeout : 5000;

    /* The long wait now happens in the lock-free poll of mqtt_client_yield;
     * this cap only bounds the locked read that finishes a TLS record or
     * services keepalive, so a publisher is not queued behind it for long.
     * A drain (after handled packets / TLS pending bytes) uses an even shorter
     * one-shot timeout. */
    int override = context->read_timeout_override_ms;

    context->read_timeout_override_ms = 0;
    if (override > 0) {
        timeout = override;
    } else if (timeout > (int)MQTT_READ_TIMEOUT_MS) {
        timeout = (int)MQTT_READ_TIMEOUT_MS;
    }

    uint64_t t0 = core_system_get_millisecond();
    int result = tuya_transporter_read(transporter, (uint8_t *)pMsg, len, timeout);

    /* The cloud task holds the MQTT lock across this read. If the transport
     * ignores the 200 ms request, this probe shows the real hold time. */
    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt read took %ums (requested %d) result=%d", (unsigned)(core_system_get_millisecond() - t0), timeout,
                result);
    }

    if (result == OPRT_RESOURCE_NOT_READY) {
        return 0;
    }

    /* Defensive: if an mbedtls sentinel ever reaches this layer (a missed
     * mapping in a transporter), treat it as "retry later" rather than a
     * fatal read error. WANT_READ=-0x6900, WANT_WRITE=-0x6880. */
    if (result == -0x6900 || result == -0x6880) {
        PR_DEBUG("mqtt read wants retry: %d", result);
        return 0;
    }

    /* mbedtls: the peer sent close_notify (normal TLS close, typically the
     * broker kicking us: keepalive, policy or a duplicate client id). */
    if (result == -0x7880) {
        PR_DEBUG("mqtt peer close_notify");
        return result;
    }

    if (result <= 0) {
        log_error("network_read fail: result=%d, len=%zu, timeout=%d", result, len, timeout);
    }

    return result;
}
static uint32_t __mqtt_client_get_current_time(void)
{
    return (uint32_t)core_system_get_millisecond();
}
mqtt_client_status_t mqtt_client_init(void *client, const mqtt_client_config_t *config)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;
    MQTTStatus_t mqtt_status;

    /* Clean memory */
    memset(context, 0, sizeof(mqtt_client_context_t));
    /* mqtt_client_new() already set the owner reference; re-set it because of
     * the memset above (init is called once, by the owning thread). */
    context->refs = 1;
    if (s_mqtt_lock == NULL) {
        if (core_mutex_create_init(&s_mqtt_lock) != OPRT_OK) {
            log_error("mqtt lock create failed");
            return MQTT_STATUS_NETWORK_INIT_FAILED;
        }
    }
    if (s_conn_lock == NULL) {
        if (core_mutex_create_init(&s_conn_lock) != OPRT_OK) {
            log_error("mqtt conn lock create failed");
            return MQTT_STATUS_NETWORK_INIT_FAILED;
        }
    }
    __link_state_set(context, MQTT_LINK_DISCONNECTED);
    core_mqtt_registry_add(context);

    /* Setting data */
    TUYA_TRANSPORT_TYPE_E transport_type = (config->cacert == NULL) ? TRANSPORT_TYPE_TCP : TRANSPORT_TYPE_TLS;
    context->config = *config;
    context->network = tuya_transporter_create(transport_type, NULL);
    if (NULL == context->network) {
        return MQTT_STATUS_NETWORK_INIT_FAILED;
    }
    if (transport_type == TRANSPORT_TYPE_TLS) {
        tuya_tls_config_t tls_config = {
            .ca_cert = (char *)context->config.cacert,
            .ca_cert_size = context->config.cacert_len,
            .hostname = (char *)context->config.host,
            .port = context->config.port,
            .timeout = context->config.timeout_ms,
            .mode = TUYA_TLS_SERVER_CERT_MODE,
            .verify = true,
        };

        int ret = tuya_transporter_ctrl(context->network, TUYA_TRANSPORTER_SET_TLS_CONFIG, &tls_config);
        if (OPRT_OK != ret) {
            log_error("network_tls_init fail:%d", ret);
            return MQTT_STATUS_NETWORK_INIT_FAILED;
        }
    }

    /* Fill in TransportInterface send and receive function pointers.
     * For this demo, TCP sockets are used to send and receive data
     * from network. Network context is SSL context for OpenSSL.*/
    TransportInterface_t transport = {0};
    /* Opaque to coreMQTT; network_read/write cast it back to the wrapper
     * context so they can see the one-shot read timeout. */
    transport.pNetworkContext = (NetworkContext_t *)context;
    transport.send = (TransportSend_t)network_write;
    transport.recv = (TransportRecv_t)network_read;

    /* Fill the values for network buffer. */
    MQTTFixedBuffer_t network_buffer;
    network_buffer.size = CORE_MQTT_BUFFER_SIZE;
    network_buffer.pBuffer = context->mqttbuffer;

    /* Initialize MQTT library. */
    mqtt_status = MQTT_Init(&context->mqclient, &transport, (MQTTGetCurrentTimeFunc_t)__mqtt_client_get_current_time,
                            core_mqtt_library_callback, &network_buffer);

    if (mqtt_status != MQTTSuccess) {
        log_error("MQTT init failed: Status = %s.", MQTT_Status_strerror(mqtt_status));
        tuya_transporter_close(context->network);
        tuya_transporter_destroy(context->network);
        return OPRT_COM_ERROR;
    }

    /* Since coreMQTT v2.x, QoS1/QoS2 subscribe/publish require the in-flight
     * record tables to be initialized */
    mqtt_status = MQTT_InitStatefulQoS(&context->mqclient,
                                       context->outgoing_records, MQTT_WRAPPER_MAX_PENDING,
                                       context->incoming_records, MQTT_WRAPPER_MAX_PENDING);
    if (mqtt_status != MQTTSuccess) {
        log_error("MQTT_InitStatefulQoS failed: Status = %s.", MQTT_Status_strerror(mqtt_status));
        return OPRT_COM_ERROR;
    }

    return MQTT_STATUS_SUCCESS;
}

mqtt_client_status_t mqtt_client_deinit(void *client)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL || !__client_ref(context)) {
        return MQTT_STATUS_INVALID_PARAM;
    }
    /* Same exclusion as disconnect: no publisher may touch the transport
     * after close/destroy. DEAD also closes the window where a connect that
     * already passed its checks would handshake on the destroyed transport. */
    __poll_abort_set(context, 1);
    __conn_lock();
    __mqtt_lock();
    __link_state_set(context, MQTT_LINK_DEAD);
    __mqtt_unlock();

    core_mqtt_registry_remove(context);
    tuya_transporter_close(context->network);
    tuya_transporter_destroy(context->network);
    context->network = NULL; /* reject a second close/destroy */
    __conn_unlock();
    __client_unref(context);
    return MQTT_STATUS_SUCCESS;
}

mqtt_client_status_t mqtt_client_connect(void *client)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL || !__client_ref(context)) {
        return MQTT_STATUS_INVALID_PARAM;
    }
    MQTTStatus_t mqtt_status;
    uint64_t t0;

    __conn_lock();
    if (__link_state_get(context) == MQTT_LINK_DEAD) {
        __conn_unlock();
        __client_unref(context);
        return MQTT_STATUS_CONNECT_FAILED;
    }
    if (__link_state_get(context) == MQTT_LINK_CONNECTED) {
        __conn_unlock();
        __client_unref(context);
        return MQTT_STATUS_SUCCESS;
    }
    if (__link_state_get(context) == MQTT_LINK_CONNECTING) {
        /* Re-entered from a callback while this thread is mid-handshake (the
         * TLS certificate exception callback may call start/stop). Refuse a
         * second handshake instead of corrupting the transport. */
        log_error("mqtt connect re-entered while connecting");
        __conn_unlock();
        __client_unref(context);
        return MQTT_STATUS_CONNECT_FAILED;
    }
    /* A previous disconnect left this set to cut an idle poll short; a new
     * link must be able to wait again. */
    __poll_abort_set(context, 0);
    __link_state_set(context, MQTT_LINK_CONNECTING);

    /* TCP connect + TLS handshake outside the MQTT lock: on a congested link
     * this used to hold the lock for seconds and stalled P2P signaling. A
     * publisher now sees CONNECTING and fails fast instead of queueing. */
    t0 = core_system_get_millisecond();
    int ret = tuya_transporter_connect(context->network, context->config.host, context->config.port,
                                       context->config.timeout_ms);
    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt transport connect took %ums", (unsigned)(core_system_get_millisecond() - t0));
    }
    if (OPRT_OK != ret) {
        tuya_transporter_close(context->network);
        __link_state_set(context, MQTT_LINK_DISCONNECTED);
        __conn_unlock();
        __client_unref(context);
        return MQTT_STATUS_NETWORK_CONNECT_FAILED;
    }

    bool pSessionPresent = false;

    __mqtt_lock();
    /* Do not let a stale drain timeout shorten the CONNACK wait. */
    context->read_timeout_override_ms = 0;
    t0 = core_system_get_millisecond();
    /* Send MQTT CONNECT packet to broker. */
    mqtt_status = MQTT_Connect(&context->mqclient,
                               &(const MQTTConnectInfo_t){.cleanSession = true,
                                                          .keepAliveSeconds = context->config.keepalive,
                                                          .pClientIdentifier = context->config.clientid,
                                                          .clientIdentifierLength = strlen(context->config.clientid),
                                                          .pUserName = context->config.username,
                                                          .userNameLength = strlen(context->config.username),
                                                          .pPassword = context->config.password,
                                                          .passwordLength = strlen(context->config.password)},
                               NULL, context->config.timeout_ms, &pSessionPresent);
    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt CONNACK took %ums", (unsigned)(core_system_get_millisecond() - t0));
    }
    if (MQTTSuccess != mqtt_status) {
        log_error("mqtt connect err: %s(%d)", MQTT_Status_strerror(mqtt_status), mqtt_status);
        __mqtt_unlock();
        tuya_transporter_close(context->network);
        __link_state_set(context, MQTT_LINK_DISCONNECTED);
        __conn_unlock();
        /* coreMQTT v5.0.2 reports all CONNACK rejections (including reason
         * code 5, not authorized) as ServerRefused */
        __client_unref(context);
        if (MQTTServerRefused == mqtt_status) {
            return MQTT_STATUS_NOT_AUTHORIZED;
        }
        return MQTT_STATUS_CONNECT_FAILED;
    }

    mqtt_wake_open(context);
    /* CONNECTED before on_connected: its subscribe/publish calls check the
     * state and must not fail fast. Callbacks must not re-enter
     * connect/disconnect (they would run while conn_lock is held). */
    __link_state_set(context, MQTT_LINK_CONNECTED);
    if (context->config.on_connected) {
        context->config.on_connected(context, context->config.userdata);
    }
    __mqtt_unlock();
    __conn_unlock();
    __client_unref(context);

    return MQTT_STATUS_SUCCESS;
}

static mqtt_client_status_t __mqtt_client_disconnect(mqtt_client_context_t *context, bool send_disc_pkt)
{
    if (context == NULL || !__client_ref(context)) {
        return MQTT_STATUS_INVALID_PARAM;
    }
    MQTTStatus_t mqtt_status;

    /* Wake the receiver before waiting for the connection lock it holds. */
    __poll_abort_set(context, 1);

    uint64_t t0 = core_system_get_millisecond();

    __conn_lock();
    int prev_state = __link_state_get(context);
    if (prev_state == MQTT_LINK_DEAD || prev_state == MQTT_LINK_DISCONNECTED) {
        __conn_unlock();
        __client_unref(context);
        return MQTT_STATUS_SUCCESS;
    }
    /* Only a same-thread re-entry (callback during the handshake) can observe
     * CONNECTING here: an external caller waits on conn_lock. Closing the
     * transport mid-handshake would corrupt it, so ignore the request; the
     * connect path will settle the state. */
    if (prev_state == MQTT_LINK_CONNECTING) {
        log_error("mqtt disconnect during connect ignored (re-entry)");
        __conn_unlock();
        __client_unref(context);
        return MQTT_STATUS_SUCCESS;
    }

    /* Sending DISCONNECT is a courtesy, not a requirement. Skip it when the
     * caller already detected a broken transport, or when the socket is not
     * writable right now (timeout_ms must be >= 1: core_net_select(0) waits
     * forever). */
    bool send_disconnect = false;
    if (send_disc_pkt && (prev_state == MQTT_LINK_CONNECTED) && (context->network != NULL)) {
        int writable = tuya_transporter_poll_write(context->network, 1);
        send_disconnect = (writable > 0);
        if (!send_disconnect) {
            PR_DEBUG("mqtt disconnect: socket not writable (%d), skip DISCONNECT", writable);
        }
    }

    __mqtt_lock();
    /* State first: a publisher that already holds the lock after us must see
     * DISCONNECTED and fail fast. */
    __link_state_set(context, MQTT_LINK_DISCONNECTED);
    if (send_disconnect) {
        mqtt_status = MQTT_Disconnect(&context->mqclient);
        if (MQTTSuccess != mqtt_status) {
            PR_DEBUG("mqtt disconnect pkt skipped/failed: %s(%d)", MQTT_Status_strerror(mqtt_status), mqtt_status);
        }
    }
    __mqtt_unlock();

    /* Close outside the MQTT lock: the TLS close can block. */
    tuya_transporter_close(context->network);

    if (context->config.on_disconnected) {
        context->config.on_disconnected(context, context->config.userdata);
    }
    __conn_unlock();

    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt disconnect took %ums", (unsigned)(core_system_get_millisecond() - t0));
    }
    __client_unref(context);

    return MQTT_STATUS_SUCCESS;
}

mqtt_client_status_t mqtt_client_disconnect(void *client)
{
    return __mqtt_client_disconnect((mqtt_client_context_t *)client, true);
}

uint16_t mqtt_client_subscribe(void *client, const char *topic, uint8_t qos)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL || !__client_ref(context)) {
        return 0;
    }
    MQTTStatus_t mqtt_status;

    /* Fail fast while disconnected/reconnecting: the MQTT lock may be held by
     * MQTT_Connect's CONNACK wait. No packet id is consumed on failure. */
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __client_unref(context);
        return 0;
    }
    __mqtt_lock();
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __mqtt_unlock();
        __client_unref(context);
        return 0;
    }
    uint16_t msgid = MQTT_GetPacketId(&context->mqclient);

    mqtt_status = MQTT_Subscribe(
        &context->mqclient,
        &(const MQTTSubscribeInfo_t){.qos = qos, .pTopicFilter = topic, .topicFilterLength = strlen(topic)}, 1, msgid);

    if (mqtt_status != MQTTSuccess) {
        log_error("Failed to send SUBSCRIBE packet to broker with error = %s.", MQTT_Status_strerror(mqtt_status));
        __mqtt_unlock();
        __client_unref(context);
        return 0;
    }
    __mqtt_unlock();
    __client_unref(context);

    return msgid;
}

uint16_t mqtt_client_unsubscribe(void *client, const char *topic, uint8_t qos)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL || !__client_ref(context)) {
        return 0;
    }
    MQTTStatus_t mqtt_status;

    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __client_unref(context);
        return 0;
    }
    __mqtt_lock();
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __mqtt_unlock();
        __client_unref(context);
        return 0;
    }
    uint16_t msgid = MQTT_GetPacketId(&context->mqclient);

    mqtt_status = MQTT_Unsubscribe(
        &context->mqclient,
        &(const MQTTSubscribeInfo_t){.qos = qos, .pTopicFilter = topic, .topicFilterLength = strlen(topic)}, 1, msgid);

    if (mqtt_status != MQTTSuccess) {
        log_error("Failed to send UNSUBSCRIBE packet to broker with error = %s.", MQTT_Status_strerror(mqtt_status));
        __mqtt_unlock();
        __client_unref(context);
        return 0;
    }
    __mqtt_unlock();
    __client_unref(context);

    return msgid;
}

/* Called under the MQTT lock. The transport owns these records until
 * PUBACK or a clean reconnect, even if a service callback has timed out. */
static bool mqtt_has_publish_slot(const mqtt_client_context_t *context)
{
    for (size_t i = 0; i < MQTT_WRAPPER_MAX_PENDING; ++i) {
        if (context->outgoing_records[i].packetId == MQTT_PACKET_ID_INVALID) {
            return true;
        }
    }
    return false;
}

uint16_t mqtt_client_publish(void *client, const char *topic, const uint8_t *payload, size_t length, uint8_t qos)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL || !__client_ref(context)) {
        return 0;
    }
    MQTTStatus_t mqtt_status;
    uint64_t t0;
    uint64_t t_lock;

    /* Fail fast while disconnected/reconnecting: the MQTT lock may be held by
     * MQTT_Connect's CONNACK wait. No packet id is consumed on failure. */
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __client_unref(context);
        return 0;
    }
    t0 = core_system_get_millisecond();
    __mqtt_lock();
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __mqtt_unlock();
        __client_unref(context);
        return 0;
    }
    /* Check capacity in the same critical section as MQTT_Publish. A full
     * window must not consume a packet ID or attempt another QoS 1 write. */
    if (qos != MQTT_QOS_0 && !mqtt_has_publish_slot(context)) {
        __mqtt_unlock();
        __client_unref(context);
        return 0;
    }
    t_lock = core_system_get_millisecond();
    uint16_t msgid = MQTT_GetPacketId(&context->mqclient);

    mqtt_status = MQTT_Publish(&context->mqclient,
                               &(const MQTTPublishInfo_t){.qos = qos,
                                                          .pTopicName = topic,
                                                          .topicNameLength = strlen(topic),
                                                          .pPayload = payload,
                                                          .payloadLength = length},
                               msgid);
    if (mqtt_status == MQTTSuccess) {
        __atomic_store_n(&context->io_activity, 1, __ATOMIC_RELEASE);
    }

    __mqtt_unlock();
    /* Diagnosis: separate the lock wait from the send so a slow publish can
     * be attributed without a debugger. */
    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt publish took %ums (lock wait %ums) len=%u ret=%d",
                (unsigned)(core_system_get_millisecond() - t0), (unsigned)(t_lock - t0), (unsigned)length,
                (int)mqtt_status);
    }
    __client_unref(context);
    if (MQTTSuccess != mqtt_status) {
        return 0;
    }
    return msgid;
}

/* Caller holds the MQTT lock while querying TLS state. */
static bool mqtt_tls_pending(mqtt_client_context_t *context)
{
    int pending = 0;
    return context->network != NULL &&
           tuya_transporter_ctrl(context->network, TUYA_TRANSPORTER_TLS_PENDING, &pending) == OPRT_OK && pending > 0;
}

/* Poll without the MQTT lock. The connection lock keeps the socket alive. */
static int mqtt_rx_probe(mqtt_client_context_t *context)
{
    int ready = 0;
    __conn_lock();
    if (__link_state_get(context) == MQTT_LINK_CONNECTED && !__poll_abort_get(context) && context->network != NULL) {
        ready = tuya_transporter_poll_read(context->network, MQTT_RX_PROBE_MS);
    }
    __conn_unlock();
    return ready;
}

/* This is the TCP/TLS read poll with an extra local descriptor. The
 * connection lock protects the transport for the entire wait. */
static int mqtt_wait_readable(mqtt_client_context_t *context, int fd, int timeout)
{
    TUYA_FD_SET_T reads, errors;
    core_net_fd_zero(&reads);
    core_net_fd_zero(&errors);
    if (core_net_fd_set(fd, &reads) || core_net_fd_set(fd, &errors) || core_net_fd_set(context->wake_fd, &reads)) {
        return -1;
    }
    int maxfd = fd > context->wake_fd ? fd : context->wake_fd;
    int ready = core_net_select(maxfd + 1, &reads, NULL, &errors, timeout);
    if (ready > 0 && core_net_fd_isset(context->wake_fd, &reads)) {
        uint8_t byte;
        core_net_recvfrom(context->wake_fd, &byte, sizeof(byte), NULL, NULL);
    }
    return ready > 0 && core_net_fd_isset(fd, &errors) ? -1 : ready;
}

static int mqtt_idle_poll(mqtt_client_context_t *context, int remaining, bool *woken)
{
    int fd = -1;
    if (context->wake_port &&
        tuya_transporter_ctrl(context->network, TUYA_TRANSPORTER_GET_TCP_SOCKET, &fd) != OPRT_OK) {
        fd = -1;
    }
    int limit = MQTT_IDLE_POLL_SLICE_MS > 0U ? (int)MQTT_IDLE_POLL_SLICE_MS : remaining;
    if (fd < 0 && limit > 50) {
        limit = 50; /* Ports without a selectable loopback still check for queued work. */
    }
    int ready = 0;
    int prev = __atomic_exchange_n(&context->wake_state, MQTT_WAKE_WAITING, __ATOMIC_ACQ_REL);
    while (prev != MQTT_WAKE_PENDING && remaining > 0 && !__poll_abort_get(context) &&
           __atomic_load_n(&context->wake_state, __ATOMIC_ACQUIRE) == MQTT_WAKE_WAITING) {
        int slice = remaining < limit ? remaining : limit;
        ready = fd < 0 ? tuya_transporter_poll_read(context->network, slice) : mqtt_wait_readable(context, fd, slice);
        if (ready != 0) {
            break;
        }
        remaining -= slice;
    }
    int last = __atomic_exchange_n(&context->wake_state, MQTT_WAKE_IDLE, __ATOMIC_ACQ_REL);
    *woken = prev == MQTT_WAKE_PENDING || last == MQTT_WAKE_PENDING;
    return ready;
}

mqtt_client_status_t mqtt_client_yield(void *client)
{
    return mqtt_client_yield_until(client, UINT64_MAX);
}

mqtt_client_status_t mqtt_client_yield_until(void *client, uint64_t deadline_ms)
{
    mqtt_client_context_t *context = (mqtt_client_context_t *)client;

    if (context == NULL || !__client_ref(context)) {
        return MQTT_STATUS_INVALID_PARAM;
    }
    MQTTStatus_t mqtt_status;
    uint64_t t0;

    /* No coreMQTT call outside CONNECTED: the transport may be handshaking on
     * the connect path (conn lock), which used to make this wait seconds. */
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __client_unref(context);
        return MQTT_STATUS_SUCCESS;
    }

    /* mbedtls may hold already-decrypted bytes that a socket poll cannot see,
     * and the coreMQTT callback may have consumed a packet while more are
     * buffered. In both cases skip the long wait and drain them first. The
     * query runs under the MQTT lock because only that lock serializes SSL
     * state against a concurrent publish. */
    bool skip_poll = false;

    __mqtt_lock();
    if (__link_state_get(context) != MQTT_LINK_CONNECTED) {
        __mqtt_unlock();
        __client_unref(context);
        return MQTT_STATUS_SUCCESS;
    }
    skip_poll = __atomic_exchange_n(&context->io_activity, 0, __ATOMIC_ACQ_REL) != 0;
    bool awaiting_reply = core_system_get_millisecond() < context->reply_window_until;
    if (!skip_poll) {
        skip_poll = mqtt_tls_pending(context);
    }
    __mqtt_unlock();

    bool woken = false;
    if (!skip_poll) {
        /* Wait without the MQTT lock. A local publish or stop can wake
         * the same select that handles inbound traffic. */
        int remaining = (MQTT_IDLE_POLL_MS > 0U) ? (int)MQTT_IDLE_POLL_MS : 1000;
        /* A panel command runs on another work queue. Poll briefly during
         * its response window, without increasing the idle wake rate. */
        if (awaiting_reply && remaining > 50) {
            remaining = 50;
        }
        int ready = OPRT_RESOURCE_NOT_READY;
        bool polled = false;

        __conn_lock();
        if (__link_state_get(context) == MQTT_LINK_CONNECTED && context->network != NULL) {
            polled = true;
            uint64_t now = core_system_get_millisecond();
            if (now >= deadline_ms) {
                ready = 0;
            } else {
                if (deadline_ms - now < (uint64_t)remaining) {
                    remaining = (int)(deadline_ms - now);
                }
                ready = mqtt_idle_poll(context, remaining, &woken);
            }
        }
        __conn_unlock();

        if (__poll_abort_get(context)) {
            /* A disconnect is waiting for the connection lock; it will set the
             * state and close the transport. */
            __client_unref(context);
            return MQTT_STATUS_SUCCESS;
        }
        if (!polled) {
            /* The link changed under us (connect failure / deinit). Nothing to
             * do until the next loop iteration. */
            __client_unref(context);
            return MQTT_STATUS_SUCCESS;
        }
        if (ready < 0) {
            log_error("mqtt idle poll failed: %d", ready);
            (void)__mqtt_client_disconnect(context, false);
            __client_unref(context);
            return MQTT_STATUS_NETWORK_TIMEOUT;
        }
        /* A publish deadline is service work, not an idle keepalive tick.
         * Avoid an extra transport read after the timer has fired. */
        if (ready == 0 && core_system_get_millisecond() >= deadline_ms) {
            __client_unref(context);
            return MQTT_STATUS_SUCCESS;
        }
        /* ready == 0 (idle timeout) still needs one ProcessLoop below so
         * keepalive can send PINGREQ; ready > 0 means data is waiting. */
    }

    /* ProcessLoop consumes at most one MQTT packet. Drain a bounded burst
     * before the next potentially slow write. The idle poll above does not
     * count against the receive budget. */
    t0 = core_system_get_millisecond();
    for (unsigned pass = 0; pass < MQTT_RX_BATCH_MAX; ++pass) {
        __mqtt_lock();
        uint64_t now = core_system_get_millisecond();
        if (__link_state_get(context) != MQTT_LINK_CONNECTED || __poll_abort_get(context) ||
            now >= deadline_ms || (pass && now - t0 >= MQTT_RX_BATCH_MS)) {
            __mqtt_unlock();
            break;
        }

        /* ProcessLoop calls recv even for buffered packets. Keep that read
         * short when draining or waking for an outbound publish, while
         * still servicing simultaneous inbound traffic and keepalive. */
        int read_ms = (pass || woken) ? MQTT_RX_PROBE_MS : (int)MQTT_READ_AFTER_ACTIVITY_MS;
        if (deadline_ms - now < (uint64_t)read_ms) {
            read_ms = (int)(deadline_ms - now);
        }
        context->read_timeout_override_ms = read_ms;
        mqtt_status = MQTT_ProcessLoop(&context->mqclient);
        if (mqtt_status != MQTTSuccess && mqtt_status != MQTTNoDataAvailable && mqtt_status != MQTTNeedMoreBytes) {
            __mqtt_unlock();
            log_error("MQTT_ProcessLoop returned with status = %s.", MQTT_Status_strerror(mqtt_status));
            (void)__mqtt_client_disconnect(context, false);
            __client_unref(context);
            return MQTT_STATUS_NETWORK_TIMEOUT;
        }
        /* Only a successful pass may leave a complete packet in coreMQTT.
         * A partial packet needs more bytes from TLS or the socket. */
        bool buffered = mqtt_status == MQTTSuccess && context->mqclient.index > 0;
        bool active = buffered || mqtt_status == MQTTNeedMoreBytes ||
                      __atomic_load_n(&context->io_activity, __ATOMIC_ACQUIRE);
        now = core_system_get_millisecond();
        if (!active || pass + 1 == MQTT_RX_BATCH_MAX || __poll_abort_get(context) ||
            __link_state_get(context) != MQTT_LINK_CONNECTED || now >= deadline_ms || now - t0 >= MQTT_RX_BATCH_MS) {
            __mqtt_unlock();
            break;
        }
        buffered = buffered || mqtt_tls_pending(context);
        __mqtt_unlock();

        if (!buffered) {
            int ready = mqtt_rx_probe(context);
            if (ready < 0 && !__poll_abort_get(context)) {
                log_error("mqtt receive poll failed: %d", ready);
                (void)__mqtt_client_disconnect(context, false);
                __client_unref(context);
                return MQTT_STATUS_NETWORK_TIMEOUT;
            }
            if (ready <= 0) {
                break;
            }
        }
    }
    if (core_system_get_millisecond() - t0 >= 500ULL) {
        PR_WARN("mqtt processloop took %ums", (unsigned)(core_system_get_millisecond() - t0));
    }

    /* Fairness for publishers during a burst of back-to-back packets: after
     * the lock-free wait this is only a small extra latency per iteration. */
    if (core_system_get_millisecond() < deadline_ms) {
        core_system_sleep(MQTT_YIELD_GAP_MS);
    }
    __client_unref(context);
    return MQTT_STATUS_SUCCESS;
}