/**
 * @file tuya_iot_dp.h
 * @brief Header file for Tuya IoT Data Point (DP) operations.
 *
 * This file provides the function declarations for Tuya IoT Data Point (DP)
 * operations, including parsing DPs, creating DP schemas, reporting object and
 * raw type DPs, and dumping DP objects. It serves as an interface for managing
 * and interacting with data points, which are the fundamental units of data
 * exchange between IoT devices and the Tuya cloud platform. These operations
 * are essential for the implementation of device control and status reporting
 * functionalities in IoT applications.
 *
 * @copyright Copyright (c) 2021-2024 Tuya Inc. All Rights Reserved.
 *
 */

#ifndef __TUYA_IOT_DP_H__
#define __TUYA_IOT_DP_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "tuya_iot.h"

/* Internal hooks between the IoT connection and the DP service. */
void tuya_iot_dp_on_connected(tuya_iot_client_t *client);
void tuya_iot_dp_sync_stop(tuya_iot_client_t *client);
int tuya_iot_dp_report_snapshot(tuya_iot_client_t *client, const char *json, dp_rept_valid_t *snapshot,
                                tuya_dp_notify_cb_t cb, mqtt_publish_check_cb_t check);

/**
 * @brief
 *
 * @param client
 * @param tp
 * @param cmd_js Ownership transfers to the worker only on success.
 * @return int
 */
int tuya_iot_dp_parse(tuya_iot_client_t *client, dp_cmd_type_t tp, cJSON *cmd_js);

/**
 * @brief
 *
 * @param devid
 * @param schema_json
 * @param dp_schema_out
 * @return int
 */
int tuya_iot_dp_schema_create(char *devid, char *schema_json, dp_schema_t **dp_schema_out);

/**
 * @brief Report object DPs without waiting for network or radio writes.
 *
 * The caller may reuse its input buffers on return. Each selected channel
 * queues an independent snapshot. Success is local acceptance, not a remote
 * ACK. One channel can reject a report already queued on another channel.
 * With no link, the local cache retains the latest object values for sync.
 */
int tuya_iot_dp_obj_report(tuya_iot_client_t *client, const char *devid, dp_obj_t *dps, uint16_t dpscnt, int flags);

/**
 * @brief Submit raw DP data for asynchronous delivery.
 *
 * The caller may reuse the raw data on return. The MQTT timeout applies to
 * the queued message in milliseconds. Queue and encoding errors are returned.
 * With no connected channel, return OPRT_RESOURCE_NOT_READY. Raw events
 * cannot be reconstructed from the state cache on reconnect.
 */
int tuya_iot_dp_raw_report(tuya_iot_client_t *client, const char *devid, dp_raw_t *dp, uint32_t timeout);

/**
 * @brief
 *
 * @param client
 * @param devid
 * @param flags
 * @return char*
 */
char *tuya_iot_dp_obj_dump(tuya_iot_client_t *client, char *devid, int flags);

#ifdef __cplusplus
}
#endif
#endif
