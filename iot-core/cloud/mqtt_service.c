/**
 * @file mqtt_service.c
 * @brief This file contains the MQTT service implementation for Tuya devices,
 * including functions for MQTT connection management, message subscription and
 * publishing, and protocol message parsing.
 *
 *        It provides mechanisms for secure MQTT communication, handling device
 * activation, and processing incoming protocol messages. The service
 * facilitates the interaction between Tuya devices and the Tuya cloud platform,
 * enabling device control and status updates.
 *
 *        Key functionalities include:
 *        - MQTT client connection and disconnection handling
 *        - Subscription to MQTT topics and message callback registration
 *        - Publishing messages to MQTT topics
 *        - Parsing and processing of Tuya protocol messages
 *        - Secure signature generation for MQTT access
 *
 *        This implementation supports both activated and unactivated devices,
 * with specific handling for each case to ensure secure and efficient
 * communication with the Tuya cloud.
 *
 * @copyright Copyright (c) 2021-2024 Tuya Inc. All Rights Reserved.
 *
 */

#include "tuya_config_defaults.h"

#include "tuya_error_code.h"
#include "mqtt_client_interface.h"
#include "cJSON.h"
#include "mqtt_service.h"
#include "core_security.h"
#include "crc32i.h"
#include "core_api.h"
#include "tuya_protocol.h"
#include "dev_evt.h"

#ifndef MQTT_PUBLISH_QUEUE_MAX
#define MQTT_PUBLISH_QUEUE_MAX (32U)
#endif

/* Bound the work between receive passes. A single TLS write can exceed
 * the time budget, so check it before starting another publish. */
#define MQTT_PUBLISH_BATCH_MAX 4U
#define MQTT_PUBLISH_BATCH_MS  20U

static void on_subscribe_message_default(uint16_t msgid, const mqtt_client_message_t *msg, void *userdata);

static void mqtt_publish_handle_free(mqtt_publish_handle_t *entry)
{
    if (entry == NULL) {
        return;
    }
    if (entry->topic != NULL) {
        core_free(entry->topic);
    }
    if (entry->payload != NULL) {
        core_free(entry->payload);
    }
    core_free(entry);
}

/* Callbacks may enqueue new publishes. Always detach the list first. */
static void mqtt_publish_complete(mqtt_publish_handle_t *list, int result)
{
    while (list != NULL) {
        mqtt_publish_handle_t *entry = list;
        list = entry->next;
        if (entry->cb != NULL) {
            entry->cb(result, entry->user_data);
        } else if (result == OPRT_TIMEOUT) {
            PR_WARN("queued MQTT QoS 0 publish expired");
        }
        mqtt_publish_handle_free(entry);
    }
}

static void mqtt_publish_list_clear(tuya_mqtt_context_t *context, int result)
{
    mqtt_publish_handle_t *list = NULL;

    if (context == NULL) {
        return;
    }

    if (context->publish_mutex != NULL) {
        core_mutex_lock(context->publish_mutex);
    }
    list = context->publish_list;
    context->publish_list = NULL;
    context->publish_count = 0;
    if (context->publish_mutex != NULL) {
        core_mutex_unlock(context->publish_mutex);
    }

    mqtt_publish_complete(list, result);
}

typedef struct {
    uint32_t sequence;
    uint32_t source;
    size_t datalen;
    uint8_t data[0];
} pv22_packet_object_t;

static int tuya_mqtt_signature_tool(const tuya_meta_info_t *input, tuya_mqtt_access_t *signout)
{
    if (NULL == input || signout == NULL) {
        PR_ERR("param error");
        return OPRT_INVALID_PARM;
    }

    // clear
    int i;
    uint8_t digest[16] = {0};
    memset(signout, 0, sizeof(tuya_mqtt_access_t));

    if (input->devid && input->seckey && input->localkey) {
        // ACTIVED
        memcpy(signout->cipherkey, input->localkey, 16);
        snprintf(signout->clientid, sizeof(signout->clientid), "%s", input->devid);
        snprintf(signout->username, sizeof(signout->username), "%s", input->devid);
        core_md5_ret((const uint8_t *)input->seckey, strlen(input->seckey), digest);
        for (i = 0; i < 8; ++i) {
            snprintf(&signout->password[i * 2], sizeof(signout->password) - (i * 2), "%02x",
                     (unsigned char)digest[i + 4]);
        }

        // IO topic
        snprintf(signout->topic_in, sizeof(signout->topic_in), "smart/device/in/%s", input->devid);
        snprintf(signout->topic_out, sizeof(signout->topic_out), "smart/device/out/%s", input->devid);

    } else if (input->uuid && input->authkey) {
        // UNACTIVED
        memcpy(signout->cipherkey, input->authkey, 16);
        snprintf(signout->clientid, sizeof(signout->clientid), "acon_%s", input->uuid);
        snprintf(signout->username, sizeof(signout->username), "acon_%s|pv=%s", input->uuid, TUYA_PV23);
        core_md5_ret((const uint8_t *)input->authkey, strlen(input->authkey), digest);
        for (i = 0; i < 8; ++i) {
            snprintf(&signout->password[i * 2], sizeof(signout->password) - (i * 2), "%02x",
                     (unsigned char)digest[i + 4]);
        }

        // IO topic
        snprintf(signout->topic_in, sizeof(signout->topic_in), "d/ai/%s", input->uuid);
        signout->topic_out[0] = '\0'; // not support publish data on direct mode

    } else {
        PR_ERR("input error");
        return OPRT_INVALID_PARM;
    }
    return OPRT_OK;
}

/**
 * @brief Registers a callback function for handling MQTT subscribe messages.
 *
 * This function allows you to register a callback function that will be called
 * when an MQTT subscribe message is received.
 *
 * @param context The MQTT context.
 * @param topic The topic to subscribe to.
 * @param cb The callback function to be called when a subscribe message is
 * received.
 * @param userdata User-defined data that will be passed to the callback
 * function.
 *
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_subscribe_message_callback_register(tuya_mqtt_context_t *context, const char *topic,
                                                  mqtt_subscribe_message_cb_t cb, void *userdata)
{
    if (!context || !topic) {
        return OPRT_INVALID_PARM;
    }

    uint16_t msgid = mqtt_client_subscribe(context->mqtt_client, topic, MQTT_QOS_1);
    if (msgid <= 0) {
        return OPRT_COM_ERROR;
    }

    /* Repetition filter */
    mqtt_subscribe_handle_t *target = context->subscribe_list;
    while (target) {
        if (!memcmp(target->topic, topic, target->topic_length) && target->cb == cb) {
            PR_WARN("Repetition:%s", topic);
            return OPRT_OK;
        }
        target = target->next;
    }

    /* Intser new handle */
    mqtt_subscribe_handle_t *newtarget = core_calloc(1, sizeof(mqtt_subscribe_handle_t));
    if (!newtarget) {
        PR_ERR("malloc error");
        return OPRT_MALLOC_FAILED;
    }

    newtarget->topic_length = strlen(topic);
    newtarget->topic = core_calloc(1, newtarget->topic_length + 1);
    if (!newtarget->topic) {
        core_free(newtarget);
        return OPRT_MALLOC_FAILED;
    }
    memcpy(newtarget->topic, topic, newtarget->topic_length);

    if (cb) {
        newtarget->cb = cb;
    } else {
        newtarget->cb = on_subscribe_message_default;
    }
    newtarget->userdata = userdata;
    /* LOCK */
    newtarget->next = context->subscribe_list;
    context->subscribe_list = newtarget;
    /* UNLOCK */
    return OPRT_OK;
}

/**
 * Unregisters the callback function for handling MQTT subscribe messages.
 *
 * This function unregisters the callback function that was previously
 * registered for handling MQTT subscribe messages. The callback function will
 * no longer be called when a subscribe message is received for the specified
 * topic.
 *
 * @param context The MQTT context.
 * @param topic The topic for which the callback function should be
 * unregistered.
 * @return Returns 0 on success, or a negative error code on failure.
 */
/* Cross-thread flags: written by the application thread (start/stop/destroy),
 * read by the cloud task. Access them with atomics so TSan/lock-free readers
 * see a consistent value. */
#define MQTT_IS_INITED(c)          __atomic_load_n(&(c)->is_inited, __ATOMIC_ACQUIRE)
#define MQTT_SET_INITED(c, v)      __atomic_store_n(&(c)->is_inited, (v), __ATOMIC_SEQ_CST)
#define MQTT_MANUAL_DISC(c)        __atomic_load_n(&(c)->manual_disconnect, __ATOMIC_ACQUIRE)
#define MQTT_SET_MANUAL_DISC(c, v) __atomic_store_n(&(c)->manual_disconnect, (v), __ATOMIC_RELEASE)
#define MQTT_IS_CONNECTED(c)       __atomic_load_n(&(c)->is_connected, __ATOMIC_ACQUIRE)
#define MQTT_SET_CONNECTED(c, v)   __atomic_store_n(&(c)->is_connected, (v), __ATOMIC_RELEASE)
#define MQTT_CONN_EPOCH(c)         __atomic_load_n(&(c)->conn_epoch, __ATOMIC_ACQUIRE)
#define MQTT_BUMP_CONN_EPOCH(c)    __atomic_add_fetch(&(c)->conn_epoch, 1, __ATOMIC_RELEASE)

int tuya_mqtt_subscribe_message_callback_unregister(tuya_mqtt_context_t *context, const char *topic)
{
    if (!context || !topic) {
        return OPRT_INVALID_PARM;
    }

    size_t topic_length = strlen(topic);

    /* LOCK */
    /* Remove object form list */
    mqtt_subscribe_handle_t **target = &context->subscribe_list;
    while (*target) {
        mqtt_subscribe_handle_t *entry = *target;
        if (entry->topic_length == topic_length && !memcmp(topic, entry->topic, topic_length)) {
            *target = entry->next;
            core_free(entry->topic);
            core_free(entry);
        } else {
            target = &entry->next;
        }
    }
    /* UNLOCK */

    if (!MQTT_IS_CONNECTED(context)) {
        return OPRT_OK;
    }

    uint16_t msgid = mqtt_client_unsubscribe(context->mqtt_client, topic, MQTT_QOS_1);
    if (msgid <= 0) {
        return OPRT_COM_ERROR;
    }

    return OPRT_OK;
}

static void mqtt_subscribe_message_distribute(tuya_mqtt_context_t *context, uint16_t msgid,
                                              const mqtt_client_message_t *msg)
{
    const char *topic = msg->topic;
    size_t topic_length = strlen(msg->topic);

    /* LOCK */
    mqtt_subscribe_handle_t *target = context->subscribe_list;
    for (; target; target = target->next) {
        if (target->topic_length == topic_length && !memcmp(topic, target->topic, target->topic_length)) {
            target->cb(msgid, msg, target->userdata);
        }
    }
    /* UNLOCK */
}

/* -------------------------------------------------------------------------- */
/*                       Tuya internal subscribe message                      */
/* -------------------------------------------------------------------------- */
static int tuya_protocol_message_parse_process(tuya_mqtt_context_t *context, const uint8_t *payload, size_t payload_len)
{
    int ret = OPRT_OK;

    char *jsonstr = NULL;
    ret = tuya_parse_protocol_data(DP_CMD_MQ, (uint8_t *)payload, payload_len, context->signature.cipherkey,
                                   (char **)&jsonstr);
    if (OPRT_OK != ret) {
        PR_ERR("Cmd Parse Fail:%d", ret);
        return OPRT_COM_ERROR;
    }

    /* json parse */
    cJSON *root = NULL;
    cJSON *json = NULL;
    root = cJSON_Parse((const char *)jsonstr);
    core_free(jsonstr);
    if (NULL == root) {
        PR_ERR("JSON parse error");
        return OPRT_CJSON_PARSE_ERR;
    }

    /* JSON key verfiy */
    if ((NULL == cJSON_GetObjectItem(root, "protocol")) || (NULL == cJSON_GetObjectItem(root, "t")) ||
        (NULL == cJSON_GetObjectItem(root, "data"))) {
        PR_ERR("param is no correct");
        cJSON_Delete(root);
        return OPRT_CJSON_GET_ERR;
    }

    /* protocol ID */
    int protocol_id = cJSON_GetObjectItem(root, "protocol")->valueint;
    json = cJSON_GetObjectItem(root, "data");
    if (NULL == json) {
        PR_ERR("get json err");
        cJSON_Delete(root);
        return OPRT_CJSON_GET_ERR;
    }

    /* dispatch */
    tuya_protocol_event_t event;
    event.event_id = protocol_id;
    event.root_json = root;
    event.data = cJSON_GetObjectItem(root, "data");

    /* LOCK */
    tuya_protocol_handle_t *target = context->protocol_list;
    for (; target; target = target->next) {
        if (target->id == protocol_id) {
            event.user_data = target->user_data, target->cb(&event);
        }
    }
    /* UNLOCK */

    cJSON_Delete(root);
    return OPRT_OK;
}

static void on_subscribe_message_default(uint16_t msgid, const mqtt_client_message_t *msg, void *userdata)
{
    tuya_mqtt_context_t *context = (tuya_mqtt_context_t *)userdata;
    int ret = tuya_protocol_message_parse_process(context, msg->payload, msg->length);
    if (ret != OPRT_OK) {
        PR_ERR("protocol message parse error:%d", ret);
    }
}

/* -------------------------------------------------------------------------- */
/*                         MQTT Client event callback                         */
/* -------------------------------------------------------------------------- */

static void mqtt_client_connected_cb(void *client, void *userdata)
{
    client = client;
    tuya_mqtt_context_t *context = (tuya_mqtt_context_t *)userdata;
    PR_INFO("mqtt client connected!");

    tuya_mqtt_subscribe_message_callback_register(context, context->signature.topic_in, on_subscribe_message_default,
                                                  userdata);
    PR_DEBUG("SUBSCRIBE sent for topic %s to broker.", context->signature.topic_in);
    /* Publish the new epoch before producers can observe the new link. */
    (void)MQTT_BUMP_CONN_EPOCH(context);
    MQTT_SET_CONNECTED(context, true);
    if (context->on_connected) {
        context->on_connected(context, context->user_data);
    }
}

static void mqtt_client_disconnected_cb(void *client, void *userdata)
{
    client = client;
    tuya_mqtt_context_t *context = (tuya_mqtt_context_t *)userdata;
    PR_INFO("mqtt client disconnected!");
    MQTT_SET_CONNECTED(context, false);

    /* Keep the previous packet IDs until the next epoch. Clearing them
     * here could move a concurrent write ahead of earlier pending frames. */
    if (context->on_disconnect) {
        context->on_disconnect(context, context->user_data);
    }
}

static void mqtt_client_message_cb(void *client, uint16_t msgid, const mqtt_client_message_t *msg, void *userdata)
{
    client = client;
    tuya_mqtt_context_t *context = (tuya_mqtt_context_t *)userdata;

    /* topic filter */
    PR_DEBUG("recv message TopicName:%s, payload len:%d", msg->topic, msg->length);
    mqtt_subscribe_message_distribute(context, msgid, msg);
}

static void mqtt_client_subscribed_cb(void *client, uint16_t msgid, void *userdata)
{
    client = client;
    userdata = userdata;
    PR_DEBUG("Subscribe successed ID:%d", msgid);
}

static void mqtt_client_puback_cb(void *client, uint16_t msgid, void *userdata)
{
    client = client;
    tuya_mqtt_context_t *context = (tuya_mqtt_context_t *)userdata;
    mqtt_publish_handle_t *entry = NULL;
    uint64_t received = core_system_get_millisecond();
    PR_DEBUG("PUBACK ID:%d", msgid);

    /* Unlink under the list lock; invoke the user callback after unlocking
     * (it may publish, which takes the MQTT lock and can be slow). */
    if (context->publish_mutex != NULL) {
        core_mutex_lock(context->publish_mutex);
    }
    mqtt_publish_handle_t **next_handle = &context->publish_list;
    for (; *next_handle; next_handle = &(*next_handle)->next) {
        if (msgid && msgid == (*next_handle)->msgid && (*next_handle)->epoch == MQTT_CONN_EPOCH(context)) {
            entry = *next_handle;
            *next_handle = entry->next;
            if (context->publish_count > 0) {
                context->publish_count--;
            }
            break;
        }
    }
    if (context->publish_mutex != NULL) {
        core_mutex_unlock(context->publish_mutex);
    }

    if (entry != NULL) {
        if (entry->cb != NULL) {
            /* Deadline is exclusive even if the expiry sweep has not run yet. */
            entry->cb(received >= entry->timeout ? OPRT_TIMEOUT : OPRT_OK, entry->user_data);
        }
        mqtt_publish_handle_free(entry);
    }
}

/**
 * @brief Initializes the Tuya MQTT service.
 *
 * This function initializes the Tuya MQTT service with the provided
 * configuration.
 *
 * @param context Pointer to the MQTT context structure.
 * @param config Pointer to the MQTT configuration structure.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_init(tuya_mqtt_context_t *context, const tuya_mqtt_config_t *config)
{
    int rt = OPRT_OK;
    mqtt_client_status_t mqtt_status;

    /* Clean to zero */
    memset(context, 0, sizeof(tuya_mqtt_context_t));

    /* Keep the event loop from touching publish_list while the caller (app
     * thread or cloud task) appends/removes entries. */
    rt = core_mutex_create_init(&context->publish_mutex);
    if (OPRT_OK != rt) {
        PR_ERR("publish mutex create failed:%d", rt);
        return rt;
    }

    /* configuration */
    context->user_data = config->user_data;
    context->on_unbind = config->on_unbind;
    context->on_connected = config->on_connected;
    context->on_disconnect = config->on_disconnect;

    /* Device token signature */
    rt = tuya_mqtt_signature_tool(
        &(const tuya_meta_info_t){
            .uuid = config->uuid,
            .authkey = config->authkey,
            .devid = config->devid,
            .seckey = config->seckey,
            .localkey = config->localkey,
        },
        &context->signature);
    if (OPRT_OK != rt) {
        PR_ERR("mqtt token sign error:%d", rt);
        core_mutex_release(context->publish_mutex);
        context->publish_mutex = NULL;
        return rt;
    }

    /* MQTT Client object new */
    context->mqtt_client = mqtt_client_new();
    if (context->mqtt_client == NULL) {
        PR_ERR("mqtt client new fault.");
        core_mutex_release(context->publish_mutex);
        context->publish_mutex = NULL;
        return OPRT_MALLOC_FAILED;
    }

    /* MQTT Client init */
    const mqtt_client_config_t mqtt_config = {.cacert = config->cacert,
                                              .cacert_len = config->cacert_len,
                                              .host = config->host,
                                              .port = config->port,
                                              .keepalive = MQTT_KEEPALIVE_INTERVALIN,
                                              .timeout_ms = config->timeout,
                                              .clientid = context->signature.clientid,
                                              .username = context->signature.username,
                                              .password = context->signature.password,
                                              .on_connected = mqtt_client_connected_cb,
                                              .on_disconnected = mqtt_client_disconnected_cb,
                                              .on_message = mqtt_client_message_cb,
                                              .on_subscribed = mqtt_client_subscribed_cb,
                                              .on_published = mqtt_client_puback_cb,
                                              .userdata = context};
    mqtt_status = mqtt_client_init(context->mqtt_client, &mqtt_config);
    if (mqtt_status != MQTT_STATUS_SUCCESS) {
        PR_ERR("MQTT init failed: Status = %d.", mqtt_status);
        /* Do not mqtt_client_free() here: init may have registered the context
         * and created the transport, and free() would leave a dangling
         * registry entry. The caller treats init failure as terminal. */
        core_mutex_release(context->publish_mutex);
        context->publish_mutex = NULL;
        return OPRT_COM_ERROR;
    }

    BackoffAlgorithm_InitializeParams(&context->backoff_algorithm, MQTT_CONNECT_RETRY_MIN_DELAY_MS,
                                      MQTT_CONNECT_RETRY_MAX_DELAY_MS, MQTT_CONNECT_RETRY_MAX_ATTEMPTS);

    // rand
    context->sequence_out = rand() & 0xffff;
    context->sequence_in = -1;

    /* Wait start task */
    MQTT_SET_INITED(context, true);
    MQTT_SET_MANUAL_DISC(context, true);
    return OPRT_OK;
}

/**
 * @brief Starts the MQTT service.
 *
 * This function initializes and starts the MQTT service using the provided
 * context.
 *
 * @param context The MQTT context containing the necessary configuration
 * parameters.
 * @return Returns 0 on success, or a negative error code on failure.
 * @note Start/stop are single-owner: do not call them concurrently with each
 * other (the manual_disconnect flag has a single writer).
 */
int tuya_mqtt_start(tuya_mqtt_context_t *context)
{
    if (context == NULL || MQTT_IS_INITED(context) == false) {
        return OPRT_INVALID_PARM;
    }

    PR_INFO("tuya_mqtt_start...");
    MQTT_SET_MANUAL_DISC(context, false);

    mqtt_client_status_t mqtt_status;

    tuya_dev_evt_notify(DEV_EVT_MQTT_CONNECT, ACTION_BEFORE, NULL);
    mqtt_status = mqtt_client_connect(context->mqtt_client);
    tuya_dev_evt_notify(DEV_EVT_MQTT_CONNECT, ACTION_AFTER, NULL);
    if (MQTT_STATUS_NOT_AUTHORIZED == mqtt_status) {
        PR_ERR("MQTT connect fail:%d", mqtt_status);
        if (context->on_unbind) {
            context->on_unbind(context, context->user_data);
        }
        return OPRT_AUTHENTICATION_FAIL;
    }
    //! TODO: rand
    if (MQTT_STATUS_SUCCESS != mqtt_status) {
        PR_ERR("MQTT connect fail:%d", mqtt_status);
        if (MQTT_MANUAL_DISC(context) || MQTT_IS_INITED(context) == false) {
            return OPRT_COM_ERROR;
        }
        /* Generate a random number and get back-off value (in milliseconds) for
         * the next connection retry. */
        uint16_t nextRetryBackOff = 0U;
        if (BackoffAlgorithm_GetNextBackoff(&context->backoff_algorithm, rand(), &nextRetryBackOff) ==
            BackoffAlgorithmSuccess) {
            PR_WARN("Connection to the MQTT server failed. Retrying "
                    "connection after %hu ms backoff.",
                    (unsigned short)nextRetryBackOff);
            uint32_t remaining = nextRetryBackOff;
            while (remaining > 0 && !MQTT_MANUAL_DISC(context) && MQTT_IS_INITED(context)) {
                uint32_t slice = (remaining > 200U) ? 200U : remaining;
                core_system_sleep(slice);
                remaining -= slice;
            }
        }
        return OPRT_COM_ERROR;
    }
    return OPRT_OK;
}

/**
 * @brief Stops the MQTT service.
 *
 * This function stops the MQTT service associated with the given context.
 *
 * @param context Pointer to the MQTT context.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_stop(tuya_mqtt_context_t *context)
{
    if (context == NULL || MQTT_IS_INITED(context) == false) {
        return OPRT_INVALID_PARM;
    }

    /* Set before anything that can block: otherwise the cloud task can see
     * manual_disconnect==false, is_connected==false and reconnect right after
     * this returns. */
    MQTT_SET_MANUAL_DISC(context, true);

    int ret = tuya_mqtt_subscribe_message_callback_unregister(context, context->signature.topic_in);
    PR_DEBUG("MQTT unsubscribe result:%d", ret);

    mqtt_client_status_t mqtt_status;
    mqtt_status = mqtt_client_disconnect(context->mqtt_client);
    PR_DEBUG("MQTT disconnect result:%d", mqtt_status);

    mqtt_publish_list_clear(context, OPRT_COM_ERROR);
    return OPRT_OK;
}

void tuya_mqtt_abort_wait(tuya_mqtt_context_t *context)
{
    if (context == NULL) {
        return;
    }
    if (MQTT_IS_INITED(context)) {
        MQTT_SET_MANUAL_DISC(context, true);
    }
}

/**
 * @brief Registers a MQTT protocol with the given context.
 *
 * This function registers a MQTT protocol with the specified context. The
 * protocol is identified by the protocol ID. When a message with the registered
 * protocol ID is received, the provided callback function will be called.
 *
 * @param[in] context The MQTT context to register the protocol with.
 * @param[in] protocol_id The ID of the protocol to register.
 * @param[in] cb The callback function to be called when a message with the
 * registered protocol ID is received.
 * @param[in] user_data User data to be passed to the callback function.
 *
 * @return 0 on success, negative error code on failure.
 */
int tuya_mqtt_protocol_register(tuya_mqtt_context_t *context, uint16_t protocol_id, tuya_protocol_callback_t cb,
                                void *user_data)
{
    if (context == NULL || MQTT_IS_INITED(context) == false || cb == NULL) {
        return OPRT_INVALID_PARM;
    }

    /* LOCK */
    /* Repetition filter */
    tuya_protocol_handle_t *target = context->protocol_list;
    while (target) {
        if (target->id == protocol_id && target->cb == cb) {
            return OPRT_COM_ERROR;
        }
        target = target->next;
    }

    tuya_protocol_handle_t *new_handle = core_calloc(1, sizeof(tuya_protocol_handle_t));
    if (!new_handle) {
        return OPRT_MALLOC_FAILED;
    }
    new_handle->id = protocol_id;
    new_handle->cb = cb;
    new_handle->user_data = user_data;
    new_handle->next = context->protocol_list;
    context->protocol_list = new_handle;
    /* UNLOCK */

    return OPRT_OK;
}

/**
 * Unregisters a protocol from the Tuya MQTT service.
 *
 * This function unregisters a protocol identified by the given protocol ID from
 * the Tuya MQTT service. The protocol ID and callback function must match the
 * ones used during registration.
 *
 * @param context The Tuya MQTT context.
 * @param protocol_id The ID of the protocol to unregister.
 * @param cb The callback function associated with the protocol.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_protocol_unregister(tuya_mqtt_context_t *context, uint16_t protocol_id, tuya_protocol_callback_t cb)
{
    if (context == NULL || MQTT_IS_INITED(context) == false || cb == NULL) {
        return OPRT_INVALID_PARM;
    }

    /* LOCK */
    /* Remove object form list */
    tuya_protocol_handle_t **target = &context->protocol_list;
    while (*target) {
        tuya_protocol_handle_t *entry = *target;
        if (entry->id == protocol_id && entry->cb == cb) {
            *target = entry->next;
            core_free(entry);
        } else {
            target = &entry->next;
        }
    }
    /* UNLOCK */

    return OPRT_OK;
}

/* Free the protocol list. Does not check MQTT_IS_INITED: destroy() calls this
 * after mqtt_client_free() has waited for every in-flight yield/on_message to
 * exit, so the cloud task can no longer traverse the list. */
static void __mqtt_protocol_free_all(tuya_mqtt_context_t *context)
{
    tuya_protocol_handle_t *entry = NULL;
    tuya_protocol_handle_t *target = context->protocol_list;

    while (target) {
        entry = target;
        target = entry->next;
        core_free(entry);
    }
    context->protocol_list = NULL;
}

/* Same lifetime rule as __mqtt_protocol_free_all: called after the MQTT
 * client has drained its callbacks. Frees the nodes and their copied topics. */
static void __mqtt_subscribe_free_all(tuya_mqtt_context_t *context)
{
    mqtt_subscribe_handle_t *entry = context->subscribe_list;

    while (entry) {
        mqtt_subscribe_handle_t *next = entry->next;

        core_free(entry->topic);
        core_free(entry);
        entry = next;
    }
    context->subscribe_list = NULL;
}

/**
 * Unregisters all MQTT protocols from the given MQTT context.
 *
 * @param context The MQTT context from which to unregister the protocols.
 * @return Returns an integer value indicating the success or failure of the
 * operation. A return value of 0 indicates success, while a non-zero value
 * indicates failure.
 */
int tuya_mqtt_protocol_unregister_all(tuya_mqtt_context_t *context)
{
    if (context == NULL || MQTT_IS_INITED(context) == false) {
        return OPRT_INVALID_PARM;
    }

    PR_DEBUG("Unregister all MQTT Protocol");
    __mqtt_protocol_free_all(context);

    return OPRT_OK;
}

/* Pair the reference and the init flag with destroy's store and wait. A
 * producer copying a payload may reach this point after shutdown started.
 * No reference is held during cloud I/O or a user callback. */
static bool mqtt_publish_lock(tuya_mqtt_context_t *context)
{
    __atomic_add_fetch(&context->publish_users, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&context->is_inited, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&context->publish_users, 1, __ATOMIC_SEQ_CST);
        return false;
    }
    core_mutex_lock(context->publish_mutex);
    return true;
}

static void mqtt_publish_release(tuya_mqtt_context_t *context, bool wake)
{
    core_mutex_unlock(context->publish_mutex);
    /* Keep the client alive until the local notification is complete. */
    if (wake) {
        mqtt_client_wake(context->mqtt_client);
    }
    __atomic_sub_fetch(&context->publish_users, 1, __ATOMIC_SEQ_CST);
}

static void mqtt_publish_unlock(tuya_mqtt_context_t *context)
{
    mqtt_publish_release(context, false);
}

/**
 * Publishes a message to an MQTT topic using the Tuya MQTT client.
 *
 * @param context The MQTT context.
 * @param topic The topic to publish the message to.
 * @param payload The payload of the message.
 * @param payload_length The length of the payload.
 * @param cb The callback function to be called when the publish operation is
 * complete.
 * @param user_data User data to be passed to the callback function.
 * @param timeout_ms The timeout for the publish operation in milliseconds.
 * @param async Whether to perform the publish operation asynchronously or not.
 *
 * @return 0 on success, or a negative error code on failure.
 */
static int mqtt_publish(tuya_mqtt_context_t *context, const char *topic, const uint8_t *payload, size_t payload_length,
                        mqtt_publish_notify_cb_t cb, void *user_data, int timeout_ms, bool async,
                        mqtt_publish_check_cb_t check)
{
    if (context == NULL || MQTT_IS_INITED(context) == false || topic == NULL || payload == NULL) {
        return OPRT_INVALID_PARM;
    }

    if (async && (!MQTT_IS_CONNECTED(context) || MQTT_MANUAL_DISC(context))) {
        return OPRT_COM_ERROR;
    }

    if (!async && cb == NULL) {
        if (MQTT_IS_CONNECTED(context) == false) {
            return OPRT_COM_ERROR;
        }
        tuya_dev_evt_notify(DEV_EVT_MQTT_PUBLISH, ACTION_BEFORE, NULL);
        uint16_t msgid = mqtt_client_publish(context->mqtt_client, topic, payload, payload_length, MQTT_QOS_0);
        tuya_dev_evt_notify(DEV_EVT_MQTT_PUBLISH, ACTION_AFTER, NULL);
        if (msgid <= 0) {
            return OPRT_COM_ERROR;
        }
        return OPRT_OK;
    }

    if (!mqtt_publish_lock(context)) {
        return OPRT_COM_ERROR;
    }
    bool full = context->publish_count >= MQTT_PUBLISH_QUEUE_MAX;
    mqtt_publish_unlock(context);
    if (full) {
        return OPRT_EXCEED_UPPER_LIMIT;
    }

    mqtt_publish_handle_t *handle = core_calloc(1, sizeof(mqtt_publish_handle_t));
    TUYA_CHECK_NULL_RETURN(handle, OPRT_MALLOC_FAILED);
    size_t topic_len = strlen(topic);
    handle->topic = core_malloc(topic_len + 1);
    if (handle->topic == NULL) {
        core_free(handle);
        return OPRT_MALLOC_FAILED;
    }
    memcpy(handle->topic, topic, topic_len + 1);
    /* core_system_get_millisecond is monotonic uptime: a cloud time sync must
     * not expire (or extend) a pending publish. 0/negative keeps the old
     * practical default of a 5 s wait instead of expiring on the next loop. */
    handle->timeout = (uint64_t)core_system_get_millisecond() +
                      (uint64_t)((timeout_ms > 0) ? timeout_ms : 5000);
    handle->cb = cb;
    handle->check = check;
    handle->epoch = MQTT_CONN_EPOCH(context);
    handle->user_data = user_data;
    handle->payload_length = payload_length;
    if (payload_length > 0) {
        handle->payload = core_malloc(payload_length);
        if (handle->payload == NULL) {
            mqtt_publish_handle_free(handle);
            return OPRT_MALLOC_FAILED;
        }
        memcpy(handle->payload, payload, payload_length);
    }

    if (async == false) {
        tuya_dev_evt_notify(DEV_EVT_MQTT_PUBLISH, ACTION_BEFORE, NULL);
        handle->msgid = mqtt_client_publish(context->mqtt_client, handle->topic, handle->payload,
                                            handle->payload_length, MQTT_QOS_1);
        tuya_dev_evt_notify(DEV_EVT_MQTT_PUBLISH, ACTION_AFTER, NULL);
    }

    /* Recheck both state and capacity after allocation. */
    if (!mqtt_publish_lock(context)) {
        mqtt_publish_handle_free(handle);
        return OPRT_COM_ERROR;
    }
    if (!tuya_mqtt_is_running(context) || (async && !MQTT_IS_CONNECTED(context))) {
        mqtt_publish_unlock(context);
        mqtt_publish_handle_free(handle);
        return OPRT_COM_ERROR;
    }
    if (context->publish_count >= MQTT_PUBLISH_QUEUE_MAX) {
        mqtt_publish_unlock(context);
        mqtt_publish_handle_free(handle);
        return OPRT_EXCEED_UPPER_LIMIT;
    }
    /* Serialize the version check with insertion, not packet construction.
     * A newer producer can update its cache concurrently, but cannot enqueue
     * ahead of this entry after the check has passed. */
    if (check && !check(user_data)) {
        mqtt_publish_unlock(context);
        mqtt_publish_handle_free(handle);
        return OPRT_RESOURCE_NOT_READY;
    }
    if (context->publish_list == NULL) {
        context->publish_list = handle;
    } else {
        mqtt_publish_handle_t *last = context->publish_list;
        while (last->next != NULL) {
            last = last->next;
        }
        last->next = handle;
    }
    context->publish_count++;
    mqtt_publish_release(context, async);

    return OPRT_OK;
}

int tuya_mqtt_client_publish_common(tuya_mqtt_context_t *context, const char *topic, const uint8_t *payload,
                                    size_t payload_length, mqtt_publish_notify_cb_t cb, void *user_data, int timeout_ms,
                                    bool async)
{
    return mqtt_publish(context, topic, payload, payload_length, cb, user_data, timeout_ms, async, NULL);
}

/**
 * Publishes MQTT protocol data with a common topic.
 *
 * @param context The MQTT context.
 * @param topic The topic to publish the data to.
 * @param protocol_id The protocol ID.
 * @param data The data to be published.
 * @param length The length of the data.
 * @param cb The callback function to be called after the publish operation is
 * complete.
 * @param user_data User data to be passed to the callback function.
 * @param timeout_ms The timeout value for the publish operation in
 * milliseconds.
 * @param async Specifies whether the publish operation should be performed
 * asynchronously.
 * @return Returns 0 on success, or a negative error code on failure.
 */
static int mqtt_protocol_publish(tuya_mqtt_context_t *context, const char *topic, uint16_t protocol_id,
                                 const uint8_t *data, uint16_t length, mqtt_publish_notify_cb_t cb, void *user_data,
                                 int timeout_ms, bool async, mqtt_publish_check_cb_t check)
{
    if (context == NULL || MQTT_IS_INITED(context) == false) {
        return OPRT_INVALID_PARM;
    }

    if (MQTT_IS_CONNECTED(context) == false) {
        return OPRT_COM_ERROR;
    }

    int ret = OPRT_OK;

    char *buffer = NULL;
    uint32_t buffer_len = 0;

    ret = tuya_pack_protocol_data(DP_CMD_MQ, (const char *)data, protocol_id, (uint8_t *)context->signature.cipherkey,
                                  &buffer, &buffer_len);
    if (ret != OPRT_OK) {
        PR_ERR("tuya_pack_protocol_data error:%d", ret);
        return ret;
    }

    /* mqtt client publish */
    ret = mqtt_publish(context, topic, (const uint8_t *)buffer, buffer_len, cb, user_data, timeout_ms, async, check);
    core_free(buffer);
    return ret;
}

int tuya_mqtt_protocol_data_publish_with_topic_common(tuya_mqtt_context_t *context, const char *topic,
                                                      uint16_t protocol_id, const uint8_t *data, uint16_t length,
                                                      mqtt_publish_notify_cb_t cb, void *user_data, int timeout_ms,
                                                      bool async)
{
    return mqtt_protocol_publish(context, topic, protocol_id, data, length, cb, user_data, timeout_ms, async, NULL);
}

int tuya_mqtt_protocol_data_enqueue(tuya_mqtt_context_t *context, uint16_t protocol_id, const uint8_t *data,
                                    uint16_t length, mqtt_publish_notify_cb_t cb, void *user_data, int timeout_ms,
                                    mqtt_publish_check_cb_t check)
{
    return mqtt_protocol_publish(context, context->signature.topic_out, protocol_id, data, length, cb, user_data,
                                 timeout_ms, true, check);
}

/**
 * Publishes common MQTT protocol data.
 *
 * This function is used to publish common MQTT protocol data to the specified
 * MQTT context.
 *
 * @param context The MQTT context to publish the data to.
 * @param protocol_id The protocol ID associated with the data.
 * @param data The data to be published.
 * @param length The length of the data.
 * @param cb The callback function to be called when the publish operation is
 * complete.
 * @param user_data User data to be passed to the callback function.
 * @param timeout_ms The timeout value for the publish operation in
 * milliseconds.
 * @param async Specifies whether the publish operation should be performed
 * asynchronously.
 *
 * @return 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_protocol_data_publish_common(tuya_mqtt_context_t *context, uint16_t protocol_id, const uint8_t *data,
                                           uint16_t length, mqtt_publish_notify_cb_t cb, void *user_data,
                                           int timeout_ms, bool async)
{
    return tuya_mqtt_protocol_data_publish_with_topic_common(context, context->signature.topic_out, protocol_id, data,
                                                             length, cb, user_data, timeout_ms, async);
}

/**
 * @brief Publishes protocol data with a specified topic using the MQTT service.
 *
 * This function publishes protocol data with a specified topic using the MQTT
 * service.
 *
 * @param context The MQTT context.
 * @param topic The topic to publish the data to.
 * @param protocol_id The protocol ID.
 * @param data The data to be published.
 * @param length The length of the data.
 * @return The result of the operation.
 */
int tuya_mqtt_protocol_data_publish_with_topic(tuya_mqtt_context_t *context, const char *topic, uint16_t protocol_id,
                                               const uint8_t *data, uint16_t length)
{
    return tuya_mqtt_protocol_data_publish_with_topic_common(context, topic, protocol_id, data, length, NULL, NULL, 0,
                                                             false);
}

/**
 * @brief Publishes protocol data using the MQTT service.
 *
 * This function publishes protocol data using the MQTT service. It takes the
 * MQTT context, protocol ID, data, and length as parameters and calls the
 * `tuya_mqtt_protocol_data_publish_with_topic` function with the appropriate
 * topic.
 *
 * @param context The MQTT context.
 * @param protocol_id The protocol ID.
 * @param data The data to be published.
 * @param length The length of the data.
 * @return The result of the publish operation.
 */
int tuya_mqtt_protocol_data_publish(tuya_mqtt_context_t *context, uint16_t protocol_id, const uint8_t *data,
                                    uint16_t length)
{
    return tuya_mqtt_protocol_data_publish_with_topic(context, context->signature.topic_out, protocol_id, data, length);
}

/* Expiration is independent of FIFO send eligibility, the QoS window and
 * the send batch budget. Return the earliest surviving absolute deadline. */
static uint64_t mqtt_publish_expire(tuya_mqtt_context_t *context)
{
    uint64_t next = UINT64_MAX;
    mqtt_publish_handle_t *expired = NULL;
    mqtt_publish_handle_t **tail = &expired;
    if (!mqtt_publish_lock(context)) {
        return next;
    }
    uint64_t now = core_system_get_millisecond();
    mqtt_publish_handle_t **link = &context->publish_list;
    while (*link) {
        mqtt_publish_handle_t *entry = *link;
        if (entry->timeout <= now) {
            *link = entry->next;
            entry->next = NULL;
            *tail = entry;
            tail = &entry->next;
            context->publish_count--;
        } else {
            if (entry->timeout < next) {
                next = entry->timeout;
            }
            link = &entry->next;
        }
    }
    mqtt_publish_unlock(context);
    mqtt_publish_complete(expired, OPRT_TIMEOUT);
    return next;
}

/* Only the MQTT loop writes queued reports. Keep the slot reserved during
 * I/O, and put QoS 1 entries back in send order before any newer reports.
 * The first entry without a current packet ID is next in FIFO order. */
static uint64_t mqtt_publish_drain(tuya_mqtt_context_t *context)
{
    uint64_t next = mqtt_publish_expire(context);
    if (!mqtt_publish_lock(context)) {
        return next;
    }
    uint32_t budget = context->publish_count;
    mqtt_publish_unlock(context);

    uint32_t sent = 0;
    uint64_t start = core_system_get_millisecond();
    while (budget-- && tuya_mqtt_is_running(context) && MQTT_IS_CONNECTED(context)) {
        uint64_t now = core_system_get_millisecond();
        if (now >= next || !mqtt_publish_lock(context)) {
            break;
        }
        uint32_t epoch = MQTT_CONN_EPOCH(context);
        mqtt_publish_handle_t **link = &context->publish_list;
        while (*link && (*link)->msgid && (*link)->epoch == epoch) {
            link = &(*link)->next;
        }
        mqtt_publish_handle_t *entry = *link;
        if (entry == NULL) {
            mqtt_publish_unlock(context);
            break;
        }
        /* A newer state may already have been acknowledged before the
         * disconnect. Discard the obsolete snapshot, including mixed
         * packets, and let DP sync rebuild only the outstanding fields. */
        bool stale = entry->epoch != epoch && entry->check && !entry->check(entry->user_data);
        *link = entry->next;
        if (stale) {
            context->publish_count--;
            mqtt_publish_unlock(context);
            entry->next = NULL;
            mqtt_publish_complete(entry, OPRT_RESOURCE_NOT_READY);
            continue;
        }
        mqtt_publish_unlock(context);

        /* Never hold the list lock across a TLS write or a user callback. */
        bool expired = entry->timeout <= now;
        uint16_t msgid = 0;
        if (!expired && MQTT_IS_CONNECTED(context)) {
            tuya_dev_evt_notify(DEV_EVT_MQTT_PUBLISH, ACTION_BEFORE, NULL);
            msgid = mqtt_client_publish(context->mqtt_client, entry->topic, entry->payload,
                                        entry->payload_length, entry->cb ? MQTT_QOS_1 : MQTT_QOS_0);
            tuya_dev_evt_notify(DEV_EVT_MQTT_PUBLISH, ACTION_AFTER, NULL);
        }

        bool locked = mqtt_publish_lock(context);
        bool keep = locked && !expired && entry->cb && tuya_mqtt_is_running(context);
        if (keep) {
            entry->msgid = msgid;
            if (msgid) {
                entry->epoch = epoch;
            }
            link = &context->publish_list;
            while (*link && (*link)->msgid && (*link)->epoch == epoch) {
                link = &(*link)->next;
            }
            entry->next = *link;
            *link = entry;
        } else if (locked && context->publish_count) {
            context->publish_count--;
        }
        if (locked) {
            mqtt_publish_unlock(context);
        }

        if (!keep) {
            if (entry->cb) {
                entry->cb(expired ? OPRT_TIMEOUT : OPRT_COM_ERROR, entry->user_data);
            } else if (!msgid) {
                PR_WARN("queued MQTT QoS 0 publish failed or expired");
            }
            mqtt_publish_handle_free(entry);
        }
        if (!expired) {
            /* A full QoS window or a failed write leaves the oldest QoS 1
             * entry first in line. Let the loop service PUBACKs before retrying. */
            if (!msgid || ++sent >= MQTT_PUBLISH_BATCH_MAX ||
                core_system_get_millisecond() - start >= MQTT_PUBLISH_BATCH_MS) {
                break;
            }
        }
    }

    /* A single write can consume the entire remaining timeout. */
    return core_system_get_millisecond() >= next ? mqtt_publish_expire(context) : next;
}

/* Keep the reconnect backoff intact but service deadlines during the wait. */
static void mqtt_reconnect_wait(tuya_mqtt_context_t *context, uint32_t remaining)
{
    while (remaining && tuya_mqtt_is_running(context)) {
        uint64_t next = mqtt_publish_expire(context);
        uint64_t now = core_system_get_millisecond();
        if (next <= now) {
            continue;
        }
        uint32_t slice = remaining > 200U ? 200U : remaining;
        if (next - now < slice) {
            slice = (uint32_t)(next - now);
        }
        core_system_sleep(slice);
        remaining -= slice;
    }
}

/**
 * @brief Executes the MQTT event loop for the Tuya MQTT service.
 *
 * This function is responsible for processing incoming MQTT messages and
 * handling MQTT events for the Tuya MQTT service. It should be called
 * periodically to ensure proper functioning of the MQTT service.
 *
 * @param context Pointer to the Tuya MQTT context structure.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_loop(tuya_mqtt_context_t *context)
{
    if (context == NULL) {
        return OPRT_COM_ERROR;
    }

    int rt = OPRT_OK;
    mqtt_client_status_t mqtt_status;

    if (MQTT_IS_INITED(context) == false || MQTT_MANUAL_DISC(context) == true) {
        return rt;
    }

    /* reconnect */
    if (MQTT_IS_CONNECTED(context) == false) {
        mqtt_publish_expire(context);
        if (!tuya_mqtt_is_running(context)) {
            return rt;
        }
        tuya_dev_evt_notify(DEV_EVT_MQTT_CONNECT, ACTION_BEFORE, NULL);
        mqtt_status = mqtt_client_connect(context->mqtt_client);
        tuya_dev_evt_notify(DEV_EVT_MQTT_CONNECT, ACTION_AFTER, NULL);
        if (mqtt_status == MQTT_STATUS_NOT_AUTHORIZED) {
            if (context->on_unbind) {
                context->on_unbind(context, context->user_data);
            }
            return rt;

        } else if (mqtt_status != MQTT_STATUS_SUCCESS) {
            /* Do not back off/sleep when stop/destroy already asked us to
             * stop: the caller would wait for nothing. */
            if (MQTT_MANUAL_DISC(context) || MQTT_IS_INITED(context) == false) {
                return rt;
            }
            uint16_t nextRetryBackOff = 0U;
            if (BackoffAlgorithm_GetNextBackoff(&context->backoff_algorithm, rand(), &nextRetryBackOff) ==
                BackoffAlgorithmSuccess) {
                PR_WARN("Connection to the MQTT server failed. Retrying "
                        "connection after %hu ms backoff.",
                        (unsigned short)nextRetryBackOff);
                mqtt_reconnect_wait(context, nextRetryBackOff);
                return rt;
            }
        } else {
            /* stop/destroy can race with this connect: it may have passed the
             * manual_disconnect check above, waited on the conn lock and then
             * connected after stop returned. Do not leave the link up. */
            if (MQTT_MANUAL_DISC(context) || MQTT_IS_INITED(context) == false) {
                (void)mqtt_client_disconnect(context->mqtt_client);
            }
        }
        return rt;
    }

    uint64_t deadline = mqtt_publish_drain(context);
    if (tuya_mqtt_is_running(context)) {
        mqtt_client_yield_until(context->mqtt_client, deadline);
        if (core_system_get_millisecond() >= deadline) {
            mqtt_publish_expire(context);
        }
    }

    return rt;
}

/**
 * @brief Destroys the MQTT context.
 *
 * This function is used to destroy the MQTT context and release any allocated
 * resources.
 *
 * @param context Pointer to the MQTT context.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_destory(tuya_mqtt_context_t *context)
{
    if (context == NULL || MQTT_IS_INITED(context) != true) {
        return OPRT_COM_ERROR;
    }

    /* Stop the cloud task from starting another reconnect while the client is
     * being torn down. */
    MQTT_SET_MANUAL_DISC(context, true);
    MQTT_SET_INITED(context, false);
    while (__atomic_load_n(&context->publish_users, __ATOMIC_SEQ_CST)) {
        core_system_sleep(1);
    }

    mqtt_client_status_t mqtt_status = MQTT_STATUS_SUCCESS;
    if (context->mqtt_client) {
        mqtt_status = mqtt_client_deinit(context->mqtt_client);
        mqtt_client_free(context->mqtt_client);
        context->mqtt_client = NULL;
    }

    /* mqtt_client_free() waited for every in-flight yield/on_message to exit,
     * so no cloud-task callback can traverse protocol_list/subscribe_list now.
     * Free them here (the public unregister_all refuses once INITED is
     * cleared). */
    __mqtt_protocol_free_all(context);
    __mqtt_subscribe_free_all(context);

    /* The link is gone for good: notify and release every pending publish
     * outside the lock. */
    mqtt_publish_list_clear(context, OPRT_COM_ERROR);

    if (context->publish_mutex != NULL) {
        core_mutex_release(context->publish_mutex);
        context->publish_mutex = NULL;
    }

    if (mqtt_status != MQTT_STATUS_SUCCESS) {
        return OPRT_COM_ERROR;
    }

    return OPRT_OK;
}

/**
 * @brief Checks if the MQTT connection is established.
 *
 * This function checks if the MQTT connection is established for the given MQTT
 * context.
 *
 * @param context The MQTT context.
 * @return `true` if the MQTT connection is established, `false` otherwise.
 */
bool tuya_mqtt_connected(tuya_mqtt_context_t *context)
{
    if (context == NULL) {
        return false;
    }
    return MQTT_IS_CONNECTED(context);
}

bool tuya_mqtt_is_running(tuya_mqtt_context_t *context)
{
    return context && MQTT_IS_INITED(context) && !MQTT_MANUAL_DISC(context);
}

uint32_t tuya_mqtt_conn_epoch(tuya_mqtt_context_t *context)
{
    if (context == NULL) {
        return 0;
    }
    return MQTT_CONN_EPOCH(context);
}

/**
 * @brief Reports the progress of an upgrade operation over MQTT.
 *
 * This function is used to report the progress of an upgrade operation over
 * MQTT.
 *
 * @param context Pointer to the MQTT context.
 * @param channel The channel number of the upgrade operation.
 * @param percent The progress percentage of the upgrade operation.
 *
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_mqtt_upgrade_progress_report(tuya_mqtt_context_t *context, int channel, int percent)
{
    if (percent > 100) {
        PR_ERR("input invalid:%d", percent);
        return OPRT_INVALID_PARM;
    }

    uint8_t *data_buf = core_malloc(128);
    if (NULL == data_buf) {
        return OPRT_MALLOC_FAILED;
    }

    int buffer_size = snprintf((char *)data_buf, 128, "{\"progress\":\"%d\",\"firmwareType\":%d}", percent,
                               channel);
    if (buffer_size < 0 || buffer_size >= 128) {
        core_free(data_buf);
        return OPRT_BUFFER_NOT_ENOUGH;
    }
    uint16_t msgid = tuya_mqtt_protocol_data_publish(context, PRO_UPGE_PUSH, data_buf, (uint16_t)buffer_size);
    core_free(data_buf);
    if (msgid <= 0) {
        return OPRT_COM_ERROR;
    }
    return OPRT_OK;
}
