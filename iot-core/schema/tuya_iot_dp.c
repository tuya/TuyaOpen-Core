/**
 * @file tuya_iot_dp.c
 * @brief Implementation of Tuya IoT data point (DP) synchronization functions.
 *
 * This file contains the implementation of functions for synchronizing data
 * points (DPs) between Tuya IoT devices and the Tuya cloud platform. It
 * includes mechanisms for initiating DP synchronization, handling DP
 * synchronization callbacks, and setting the status of DPs based on the
 * synchronization result. The file supports conditional compilation for
 * Bluetooth-enabled devices, allowing for DP synchronization over Bluetooth
 * when available.
 *
 * The DP synchronization process is crucial for ensuring that the state of IoT
 * devices is consistent with the Tuya cloud platform, enabling real-time
 * monitoring and control of devices from remote locations.
 *
 * @copyright Copyright (c) 2021-2024 Tuya Inc. All Rights Reserved.
 *
 */

#include "dp_schema.h"
#include "tuya_iot_dp.h"
#include "core_log.h"
#include "tuya_lan.h"
#include "core_api.h"
#include "mix_method.h"

#ifdef ENABLE_BLUETOOTH
#include "ble_mgr.h"
#include "ble_dp.h"
#endif

static int tuya_iot_dp_sync_start(tuya_iot_client_t *client, uint32_t timeout_s);

/* Called under the publish-list lock. Producers release the schema mutex
 * before queuing. Reject the entire encoded packet if any field changed.
 * The next sync rebuilds it from only the DPs that still need an ACK. */
static bool dp_snapshot_current(void *user_data)
{
    dp_rept_valid_t *snapshot = user_data;
    dp_schema_t *schema = snapshot->schema;
    tuya_iot_client_t *client = tuya_iot_client_get();
    if (!client || !client->is_activated || client->schema != schema) {
        return false;
    }
    bool current = true;
    core_mutex_lock(schema->mutex);
    for (int i = 0; i < snapshot->num; ++i) {
        dp_node_t *node = dp_node_find(schema, snapshot->dpid[i]);
        if (!node || node->report_generation != snapshot->generation) {
            current = false;
            break;
        }
    }
    core_mutex_unlock(schema->mutex);
    return current;
}

static void dp_sync_cb(int result, void *user_data)
{
    dp_rept_valid_t *dpvalid = (dp_rept_valid_t *)user_data;

    tuya_iot_client_t *client = tuya_iot_client_get();
    if (!client || !client->is_activated || client->schema != dpvalid->schema) {
        core_free(dpvalid);
        return;
    }
    if (result == OPRT_OK) {
        /* An older PUBACK must not clear a newer value, especially when
         * that value was rejected because the publish queue was full. */
        dp_schema_t *schema = dpvalid->schema;
        core_mutex_lock(schema->mutex);
        for (int i = 0; i < dpvalid->num; i++) {
            dp_node_t *node = dp_node_find(schema, dpvalid->dpid[i]);
            if (node && node->report_generation == dpvalid->generation) {
                node->pv_stat = PV_STAT_CLOUD;
            }
        }
        core_mutex_unlock(schema->mutex);
    } else if (tuya_mqtt_is_running(&client->mqctx) && result != OPRT_RESOURCE_NOT_READY) {
        /* A superseded replay already has the reconnect sync scheduled. */
        tuya_iot_dp_sync_start(client, 5);
    }

    core_free(dpvalid);
}

/**
 * @brief Processes the synchronization of device data points.
 *
 * This function is responsible for processing the synchronization of device
 * data points. It takes a pointer to the data as a parameter.
 *
 * @param data A pointer to the data to be processed.
 */
void tuya_iot_dp_sync_process(void *data)
{
    tuya_iot_client_t *client = (tuya_iot_client_t *)data;

    if (!client || client != tuya_iot_client_get() || !client->is_activated || !tuya_mqtt_is_running(&client->mqctx)) {
        return;
    }
    if (!tuya_iot_is_connected()) {
        tuya_iot_dp_sync_start(client, 5);
        return;
    }

    dp_rept_valid_t *dpvalid = NULL;
    char *dpsjson = NULL;

    int ret = dp_obj_dump_stat_local_json(client->activate.devid, &dpvalid, &dpsjson, 0);
    if (OPRT_OK != ret) {
        PR_ERR("dp sync stat local failed %d", ret);
        tuya_iot_dp_sync_start(client, 5);
        return;
    }

    /* No DP is pending cloud sync; dp_obj_dump_stat_local_json() returns
     * OPRT_OK with NULL outputs in that case. */
    if (NULL == dpsjson || NULL == dpvalid || 0 == dpvalid->num) {
        core_free(dpsjson);
        core_free(dpvalid);
        return;
    }

    ret = tuya_iot_dp_report_snapshot(client, dpsjson, dpvalid, dp_sync_cb, dp_snapshot_current);
    if (ret != OPRT_OK) {
        /* A rejected submission never calls dp_sync_cb. */
        core_free(dpvalid);
        tuya_iot_dp_sync_start(client, 5);
    }
    core_free(dpsjson);
}

static int tuya_iot_dp_sync_start(tuya_iot_client_t *client, uint32_t timeout_s)
{
    dp_schema_t *schema = client->schema;
    if (!client->is_activated || !schema) {
        return OPRT_RESOURCE_NOT_READY;
    }

    /* The connection callback, local producers and failed ACKs can all
     * request the first retry concurrently. Share a single one-shot timer. */
    int ret = OPRT_OK;
    core_mutex_lock(schema->mutex);
    if (!client->is_activated || client->schema != schema) {
        core_mutex_unlock(schema->mutex);
        return OPRT_RESOURCE_NOT_READY;
    }
    if (!client->dp_sync_work) {
        ret = core_workq_init_delayed(WORKQ_HIGHTPRI, tuya_iot_dp_sync_process, client, &client->dp_sync_work);
    }
    if (ret == OPRT_OK) {
        ret = core_workq_start_delayed(client->dp_sync_work, timeout_s * 1000, LOOP_ONCE);
    }
    core_mutex_unlock(schema->mutex);
    return ret;
}

void tuya_iot_dp_on_connected(tuya_iot_client_t *client)
{
    /* A one-shot retry may have elapsed while MQTT was not running. Allow
     * replayed in-flight reports to be ACKed before rebuilding any snapshot. */
    if (client->is_activated && client->schema && tuya_mqtt_is_running(&client->mqctx) &&
        dp_schema_has_pending_reports(client->schema)) {
        tuya_iot_dp_sync_start(client, 1);
    }
}

void tuya_iot_dp_sync_stop(tuya_iot_client_t *client)
{
    dp_schema_t *schema = client->schema;
    if (!schema) {
        return;
    }
    core_mutex_lock(schema->mutex);
    DELAYED_WORK_HANDLE work = client->dp_sync_work;
    client->dp_sync_work = NULL;
    core_mutex_unlock(schema->mutex);
    if (work) {
        core_workq_cancel_delayed(work);
    }
}

/**
 * @brief Dispatches an event for the Tuya IoT data point (DP).
 *
 * This function is responsible for dispatching an event for the Tuya IoT data
 * point (DP). It takes the type of the DP, the DP data, and user-specific data
 * as parameters.
 *
 * @param type The type of the DP.
 * @param dp_data The DP data.
 * @param user_data User-specific data.
 */
void tuya_iot_dp_event_dispatch(dp_type_t type, void *dp_data, void *user_data)
{
    tuya_iot_client_t *client = (tuya_iot_client_t *)user_data;

    if (client->config.event_handler) {
        tuya_event_msg_t event;

        event.id = T_OBJ == type ? TUYA_EVENT_DP_RECEIVE_OBJ : TUYA_EVENT_DP_RECEIVE_RAW;
        if (T_OBJ == type) {
            event.id = TUYA_EVENT_DP_RECEIVE_OBJ;
            event.value.dpobj = (dp_obj_recv_t *)dp_data;
        } else if (T_RAW == type) {
            event.id = TUYA_EVENT_DP_RECEIVE_RAW;
            event.value.dpraw = (dp_raw_recv_t *)dp_data;
        } else {
            return;
        }
        client->config.event_handler(client, &event);
    }
}

static void tuya_iot_dp_parse_on_worq(void *args)
{
    dp_recv_msg_t *msg = (dp_recv_msg_t *)args;

    int op_ret = dp_data_recv_parse(msg, tuya_iot_dp_event_dispatch);
    if (OPRT_OK != op_ret) {
        PR_ERR("handle_recv_dp err:%d", op_ret);
    }

    cJSON_Delete(msg->data_js);
    core_free(msg);
}

/**
 * @brief Parses the device data point command received from the Tuya IoT
 * platform.
 *
 * This function is responsible for parsing the device data point command
 * received from the Tuya IoT platform.
 *
 * @param client The Tuya IoT client instance.
 * @param cmd_tp The type of the data point command.
 * @param cmd_js The JSON object containing the data point command.
 *
 * @return The status of the parsing operation.
 *     - 0: Success
 *     - Other values: Error codes
 */
int tuya_iot_dp_parse(tuya_iot_client_t *client, dp_cmd_type_t cmd_tp, cJSON *cmd_js)
{
    cJSON *data = cmd_js;
    if (data == NULL) {
        PR_ERR("data null");
        return OPRT_CJSON_GET_ERR;
    }
    char *devId = NULL;
    cJSON *item = cJSON_GetObjectItem(data, "devId");
    if (NULL == item) {
        PR_WARN("devid is null");
        devId = client->activate.devid;
    } else {
        devId = item->valuestring;
    }

    dp_recv_msg_t *msg = core_malloc(sizeof(dp_recv_msg_t));
    if (NULL == msg) {
        return OPRT_MALLOC_FAILED;
    }
    msg->cmd = cmd_tp;
    msg->devid = devId;
    msg->dt_tp = DTT_SCT_UNC;
    msg->data_js = cmd_js;
    msg->user_data = client;

    int ret = core_workq_schedule(WORKQ_HIGHTPRI, tuya_iot_dp_parse_on_worq, msg);
    if (ret != OPRT_OK) {
        /* cmd_js still belongs to the caller on rejection. */
        core_free(msg);
    }
    return ret;
}

/**
 * @brief Reports device object data to the Tuya IoT cloud service.
 *
 * This function is used to report the device object data to the Tuya IoT cloud
 * service.
 *
 * @param client The Tuya IoT client instance.
 * @param devid The device ID. Uses client->activate.devid when NULL or empty.
 * @param dps An array of device object data.
 * @param dpscnt The number of device object data elements in the array.
 * @param flags Additional flags for the report.
 *
 * @return The result of the operation. Returns 0 on success, or a negative
 * error code on failure.
 */
int tuya_iot_dp_obj_report(tuya_iot_client_t *client, const char *devid, dp_obj_t *dps, uint16_t dpscnt, int flags)
{
    int ret = OPRT_OK;

    if (NULL == client) {
        return OPRT_INVALID_PARM;
    }
    if (!client->is_activated) {
        PR_DEBUG("client no active");
        return OPRT_COM_ERROR;
    }
    if (NULL == dps || 0 == dpscnt || dpscnt > UINT8_MAX) {
        return OPRT_INVALID_PARM;
    }

    if (NULL == devid || '\0' == devid[0]) {
        devid = client->activate.devid;
    }

    dp_schema_t *schema = dp_schema_find(devid);
    if (NULL == schema) {
        return OPRT_INVALID_PARM;
    }

    size_t dpvalid_size = sizeof(dp_rept_valid_t) + sizeof(uint8_t) * dpscnt;
    dp_rept_valid_t *dpvalid = core_malloc(dpvalid_size);
    if (NULL == dpvalid) {
        return OPRT_MALLOC_FAILED;
    }
    memset(dpvalid, 0, dpvalid_size);

    PR_DEBUG("dp report: devid %s, dps 0x%08x, dpscnt %d, flags %d", devid ? devid : "null", dps, dpscnt, flags);

    dp_rept_in_t dpin;

    dpin.dps = dps;
    dpin.dpscnt = dpscnt;
    dpin.flags = flags;
    dpin.rept_type = T_OBJ_REPT;

    ret = dp_rept_valid_check(schema, &dpin, dpvalid);
    if (OPRT_OK != ret) {
        core_free(dpvalid);
        return ret;
    }

#ifdef ENABLE_BLUETOOTH
    //! BLE TLV FORMAT
    if (tuya_ble_is_connected()) {
        dp_rept_in_t *ble_dpin = NULL;

        ble_dpin = core_malloc(sizeof(dp_rept_in_t) + sizeof(dp_obj_t) * dpvalid->num);
        if (NULL == ble_dpin) {
            core_free(dpvalid);
            return OPRT_MALLOC_FAILED;
        }
        ble_dpin->flags = flags;
        ble_dpin->rept_type = T_OBJ_REPT;
        ble_dpin->dpscnt = dpvalid->num;
        ble_dpin->dps = (dp_obj_t *)((uint8_t *)ble_dpin + sizeof(dp_rept_in_t));
        //! copy vaild dpid
        int i, j;
        for (i = 0; i < dpvalid->num; i++) {
            for (j = 0; j < dpin.dpscnt; j++) {
                if (dpvalid->dpid[i] != dpin.dps[j].id) {
                    continue;
                }
                memcpy(&ble_dpin->dps[i], &dpin.dps[j], sizeof(dp_obj_t));
            }
        }
        PR_DEBUG("ble channel report");
        ret = tuya_ble_dp_report(ble_dpin);
        core_free(ble_dpin);
        core_free(dpvalid);
        tuya_iot_dp_sync_start(client, 5);

        return ret;
    }
#endif

    dp_rept_out_t dpout;

    memset(&dpout, 0, sizeof(dpout));

    ret = dp_rept_json_output(schema, &dpin, dpvalid, &dpout);
    if (OPRT_OK != ret) {
        core_free(dpvalid);
        PR_DEBUG("dp rept json output error %d", ret);
        return ret;
    }

    bool need_free_dpvalid = true;

    if (tuya_lan_is_connected() && NULL != dpout.dpsjson) {
        char *out = NULL;
        PR_DEBUG("lan channel report");
        ret = dp_rept_json_append(schema, dpout.dpsjson, NULL, NULL, 0, &out);
        if (ret == OPRT_OK) {
            ret = tuya_lan_dp_report(out);
        }
        core_free(out);
        tuya_iot_dp_sync_start(client, 5);
    }

    if (tuya_iot_is_connected() && NULL != dpout.dpsjson) {
        PR_DEBUG("mqtt channel report");
        int mqtt_ret = tuya_iot_dp_report_snapshot(client, dpout.dpsjson, dpvalid, dp_sync_cb, dp_snapshot_current);
        need_free_dpvalid = (mqtt_ret != OPRT_OK);
        if (mqtt_ret != OPRT_OK) {
            ret = mqtt_ret;
            tuya_iot_dp_sync_start(client, 5);
        }
    }

    if (need_free_dpvalid) {
        core_free(dpvalid);
    }

    if (dpout.dpsjson) {
        core_free(dpout.dpsjson);
    }
    if (dpout.timejson) {
        core_free(dpout.timejson);
    }

    return ret;
}

/**
 * @brief Dumps the object representation of the Tuya IoT data point (DP) for a
 * specific device.
 *
 * This function is used to retrieve the object representation of the Tuya IoT
 * data point (DP) for a specific device. The object representation includes
 * information such as the device ID, client information, and flags.
 *
 * @param client The Tuya IoT client.
 * @param devid The device ID for which the DP object is to be dumped.
 * @param flags The flags to control the dumping process.
 *
 * @return A pointer to the dumped DP object.
 */
char *tuya_iot_dp_obj_dump(tuya_iot_client_t *client, char *devid, int flags)
{
    if (!client->is_activated) {
        return NULL;
    }

    if (NULL == devid) {
        devid = client->activate.devid;
    }

    return dp_obj_dump_all_json(devid, flags);
}

/**
 * @brief Dumps the local status of the device's data points.
 *
 * This function is used to dump the local status of the device's data points.
 *
 * @param client The Tuya IoT client.
 * @param dpvalid The structure containing the validity information of the data
 * points.
 * @param flags The flags indicating additional options for dumping the local
 * status.
 *
 * @return The status of the operation.
 *         - 0: Success.
 *         - Other values: Error code.
 */
int tuya_iot_dp_stat_local_dump(tuya_iot_client_t *client, dp_rept_valid_t *dpvalid, int flags)
{
    return OPRT_OK;
}

static void dp_raw_async_cb(int result, void *user_data)
{
    PR_DEBUG("mqtt raw dp send result %d", result);
    //! TODO: event report
}

/**
 * @brief Reports raw data points to the Tuya IoT platform.
 *
 * This function is used to report raw data points to the Tuya IoT platform.
 *
 * @param client The Tuya IoT client instance.
 * @param devid The device ID.
 * @param dp The raw data points to be reported.
 * @param timeout The timeout value for the report operation.
 *
 * @return The result of the report operation.
 *         - 0: Success.
 *         - Other values: Error codes.
 */
int tuya_iot_dp_raw_report(tuya_iot_client_t *client, const char *devid, dp_raw_t *dp, uint32_t timeout)
{
    int ret = OPRT_OK;

    if (client == NULL || dp == NULL) {
        return OPRT_INVALID_PARM;
    }

    if (!client->is_activated) {
        PR_DEBUG("client no active");
        return OPRT_COM_ERROR;
    }

    dp_schema_t *schema = dp_schema_find(devid ? devid : client->activate.devid);
    if (NULL == schema) {
        return OPRT_INVALID_PARM;
    }

#ifdef ENABLE_BLUETOOTH
    //! BLE TLV FORMAT
    if (tuya_ble_is_connected()) {
        dp_rept_in_t dpin;

        dpin.dp = dp;
        dpin.rept_type = T_RAW_REPT;

        ret = tuya_ble_dp_report(&dpin);
        return ret;
    }
#endif

    uint32_t encode_len = (dp->len / 3) * 4 + ((dp->len % 3) ? 4 : 0) + 20 + 1;

    dp_rept_out_t dpout;

    memset(&dpout, 0, sizeof(dpout));

    dpout.dpsjson = core_malloc(encode_len);

    if (NULL == dpout.dpsjson) {
        return OPRT_MALLOC_FAILED;
    }

    int header_len = snprintf(dpout.dpsjson, encode_len, "{\"%d\":\"", dp->id);
    if (header_len < 0 || (uint32_t)header_len >= encode_len) {
        core_free(dpout.dpsjson);
        return OPRT_BUFFER_NOT_ENOUGH;
    }

    tuya_base64_encode(dp->data, dpout.dpsjson + header_len, dp->len);

    size_t current_len = strlen(dpout.dpsjson);
    size_t remain = encode_len > current_len ? encode_len - current_len : 0;
    if (remain == 0) {
        core_free(dpout.dpsjson);
        return OPRT_BUFFER_NOT_ENOUGH;
    }
    int tail_len = snprintf(dpout.dpsjson + current_len, remain, "\"}");
    if (tail_len < 0 || (size_t)tail_len >= remain) {
        core_free(dpout.dpsjson);
        return OPRT_BUFFER_NOT_ENOUGH;
    }

    bool lan_connected = tuya_lan_is_connected();
    if (lan_connected) {
        char *out = NULL;
        ret = dp_rept_json_append(schema, dpout.dpsjson, NULL, NULL, 0, &out);
        if (ret == OPRT_OK) {
            ret = tuya_lan_dp_report(out);
        }
        core_free(out);
    }

    if (tuya_iot_is_connected()) {
        int mqtt_ret = tuya_iot_dp_report_json_async(client, dpout.dpsjson, NULL, dp_raw_async_cb, NULL, timeout);
        if (mqtt_ret != OPRT_OK) {
            ret = mqtt_ret;
        }
    } else if (!lan_connected) {
        /* Raw events have no state cache to replay on reconnect. */
        ret = OPRT_RESOURCE_NOT_READY;
    }

    if (dpout.dpsjson) {
        core_free(dpout.dpsjson);
    }

    return ret;
}
