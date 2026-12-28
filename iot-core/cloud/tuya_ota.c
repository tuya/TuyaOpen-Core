/**
 * @file tuya_ota.c
 * @brief Implementation of Tuya's Over-The-Air (OTA) update functionality.
 *
 * This file contains the implementation of the OTA update process for Tuya
 * devices. It includes mechanisms for receiving OTA update notifications,
 * downloading firmware updates, reporting update status and progress, and
 * applying the firmware updates. The OTA process ensures that devices can be
 * remotely updated with new firmware versions, improving functionality and
 * security.
 *
 * @copyright Copyright (c) 2021-2024 Tuya Inc. All Rights Reserved.
 *
 */

#include "tuya_iot.h"
#include "cJSON.h"
#include "core_api.h"
#include "tuya_cloud_com_defs.h"
#include "dev_evt.h"
#include "tuya_endpoint.h"
#include "iotdns.h"
#include "mix_method.h"

typedef struct {
    tuya_ota_config_t config;
    tuya_ota_msg_t msg;
    tuya_ota_event_t event;
    uint8_t channel;
    uint8_t progress_percent;
    THREAD_HANDLE upgrade_thrd;
    CORE_HASH_HANDLE sha256;
} tuya_ota_t;

int tuya_ota_upgrade_status_report(tuya_ota_t *handle, int status);
int tuya_ota_upgrade_progress_report(tuya_ota_t *handle, int percent);

static tuya_ota_t *s_ota_ctx = NULL;
static MUTEX_HANDLE s_ota_mutex = NULL;
static bool s_ota_busy = false;

bool iot_ota_busy(void)
{
    if (!s_ota_mutex) {
        return false;
    }
    if (core_mutex_lock(s_ota_mutex) != OPRT_OK) {
        return true;
    }
    bool busy = s_ota_busy;
    core_mutex_unlock(s_ota_mutex);
    return busy;
}

/* Reserve the context before reading it. A started upgrade keeps the
 * reservation until its worker finishes. */
static bool ota_try_acquire(void)
{
    if (core_mutex_lock(s_ota_mutex) != OPRT_OK) {
        return false;
    }
    bool acquired = !s_ota_busy;
    if (acquired) {
        s_ota_busy = true;
    }
    core_mutex_unlock(s_ota_mutex);
    return acquired;
}

static void ota_release(void)
{
    if (core_mutex_lock(s_ota_mutex) == OPRT_OK) {
        s_ota_busy = false;
        core_mutex_unlock(s_ota_mutex);
    }
}

static void file_download_event_cb(http_download_event_id_t id, http_download_event_t *event)
{
    tuya_ota_t *ota = (tuya_ota_t *)event->user_data;
    tuya_ota_event_cb_t event_cb = ota->config.event_cb;
    tuya_iot_client_t *client = ota->config.client;
    uint8_t file_hmac[32];
    uint8_t self_hmac[32];
    uint8_t file_sha256[32 * 2 + 1] = {0};

    switch (id) {
    case DL_EVENT_START:
        PR_DEBUG("DL_EVENT_START");
        tuya_dev_evt_notify(DEV_EVT_OTA, ACTION_BEFORE, NULL);
        tuya_ota_upgrade_status_report(ota, TUS_UPGRDING);
        core_sha256_create_init(&ota->sha256);
        core_sha256_starts_ret(ota->sha256, 0);
        break;

    case DL_EVENT_ON_FILESIZE:
        PR_DEBUG("DL_EVENT_ON_FILESIZE");
        if (0 == ota->channel) {
            core_ota_start_notify(event->file_size, TUYA_OTA_FULL, TUYA_OTA_PATH_AIR);
        } else if (event_cb) {
            ota->event.id = TUYA_OTA_EVENT_START;
            ota->event.file_size = event->file_size;
            ota->event.user_data = ota->config.user_data;
            event_cb(&ota->msg, &ota->event);
        }
        break;

    case DL_EVENT_ON_DATA: {
        PR_DEBUG("DL_EVENT_ON_DATA:%d", event->data_len);
        PR_DEBUG("event->file_size %d, offset:%d, last remain %d", event->file_size, event->offset, event->remain_len);
        if (0 == ota->channel) {
            TUYA_OTA_DATA_T ota_pack;

            ota_pack.total_len = event->file_size;
            ota_pack.offset = event->offset;
            ota_pack.data = event->data;
            ota_pack.len = event->data_len;
            ota_pack.pri_data = NULL;
            core_ota_data_process(&ota_pack, (uint32_t *)&event->remain_len);
            if (event->remain_len) {
                core_sha256_update_ret(ota->sha256, event->data, event->data_len - event->remain_len);
            } else {
                core_sha256_update_ret(ota->sha256, event->data, event->data_len);
            }
        } else if (event_cb) {
            ota->event.id = TUYA_OTA_EVENT_ON_DATA;
            ota->event.data = event->data;
            ota->event.data_len = event->data_len;
            ota->event.offset = event->offset;
            event_cb(&ota->msg, &ota->event);
        }
        uint8_t percent = event->offset * 100 / event->file_size;
        if (percent - ota->progress_percent > 5) {
            PR_DEBUG("File Download Percent: %d%%", percent);
            tuya_ota_upgrade_progress_report(ota, percent);
            ota->progress_percent = percent;
        }
        break;
    }

    case DL_EVENT_FINISH:
        PR_DEBUG("DL_EVENT_FINISH");
        tuya_dev_evt_notify(DEV_EVT_OTA, ACTION_AFTER, NULL);
        PR_DEBUG("File Download Percent: %d%%", 100);
        core_sha256_finish_ret(ota->sha256, file_hmac);
        core_sha256_free(ota->sha256);
        hex2str((uint8_t *)file_sha256, file_hmac, 32);
        core_sha256_mac((const uint8_t *)client->activate.seckey, strlen(client->activate.seckey), file_sha256, 32 * 2,
                       file_hmac);
        ascs2hex(self_hmac, (uint8_t *)(ota->msg.fw_hmac), FW_HMAC_LEN);
        if ((memcmp(self_hmac, file_hmac, 32) == 0)) {
            PR_DEBUG("file hmac check success");
            tuya_ota_upgrade_progress_report(ota, 100);
            tuya_ota_upgrade_status_report(ota, TUS_UPGRD_FINI);
            if (0 == ota->channel) {
                core_ota_end_notify(TRUE);
            } else if (event_cb) {
                ota->event.id = TUYA_OTA_EVENT_FINISH;
                event_cb(&ota->msg, &ota->event);
            }
        }
        break;

    case DL_EVENT_FAULT:
        PR_DEBUG("DL_EVENT_FAULT");
        tuya_dev_evt_notify(DEV_EVT_OTA, ACTION_AFTER, NULL);
        tuya_ota_upgrade_status_report(ota, TUS_UPGRD_EXEC);
        if (event_cb) {
            ota->event.id = TUYA_OTA_EVENT_FAULT;
            event_cb(&ota->msg, &ota->event);
        }
        break;

    default:
        break;
    }
}

/**
 * @brief Initializes the Tuya OTA (Over-The-Air) module.
 *
 * This function initializes the Tuya OTA module with the provided
 * configuration.
 *
 * @param config Pointer to the Tuya OTA configuration structure.
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_ota_init(tuya_ota_config_t *config)
{
    if (!config || !config->client) {
        return OPRT_INVALID_PARM;
    }
    /* Standalone OTA can start before IoT and outlive a client. */
    if (!s_ota_mutex) {
        int rt = OPRT_OK;
        TUYA_CALL_ERR_RETURN(core_mutex_create_init(&s_ota_mutex));
    }
    if (!ota_try_acquire()) {
        return OPRT_RESOURCE_NOT_READY;
    }
    if (s_ota_ctx || tuya_iot_client_get()) {
        ota_release();
        return OPRT_RESOURCE_NOT_READY;
    }

    s_ota_ctx = core_malloc(sizeof(tuya_ota_t));
    if (NULL == s_ota_ctx) {
        ota_release();
        return OPRT_MALLOC_FAILED;
    }
    memset(s_ota_ctx, 0, sizeof(tuya_ota_t));
    s_ota_ctx->config = *config;
    ota_release();
    return OPRT_OK;
}

int tuya_ota_deinit(void *client)
{
    if (client && tuya_iot_client_get() == client) {
        return OPRT_RESOURCE_NOT_READY;
    }
    return iot_ota_detach(client);
}

int iot_ota_detach(void *client)
{
    if (!client) {
        return OPRT_INVALID_PARM;
    }
    if (!s_ota_mutex) {
        return OPRT_OK;
    }
    if (!ota_try_acquire()) {
        return OPRT_RESOURCE_NOT_READY;
    }

    int rt = OPRT_OK;
    if (s_ota_ctx && s_ota_ctx->config.client != client) {
        rt = OPRT_INVALID_PARM;
    } else if (s_ota_ctx) {
        core_free(s_ota_ctx);
        s_ota_ctx = NULL;
    }
    ota_release();
    return rt;
}

static void ota_process_thread_func(void *arg)
{
    tuya_ota_t *ota = (tuya_ota_t *)arg;

    //! get ota cert
    uint8_t *cert = NULL;
    uint16_t cert_len = 0;

    tuya_iotdns_query_domain_certs(ota->msg.fw_url, &cert, &cert_len);

    http_download_config_t download_cfg;
    download_cfg.file_size = ota->msg.file_size;
    download_cfg.range_length = ota->config.range_size;
    download_cfg.timeout_ms = ota->config.timeout_ms;
    download_cfg.cacert = cert;
    download_cfg.cacert_len = cert_len;
    download_cfg.url = ota->msg.fw_url;
    download_cfg.event_handler = file_download_event_cb;
    download_cfg.user_data = ota;

    http_file_download(&download_cfg);
    core_free(cert);
    ota_release();
    iot_work_end();
}

/**
 * @brief Starts the OTA (Over-The-Air) upgrade process.
 *
 * This function is used to initiate the OTA upgrade process for a device.
 *
 * @param upgrade A pointer to a cJSON object containing the upgrade
 * information.
 *
 * @return An integer value indicating the status of the OTA upgrade process.
 *         - 0: Success
 *         - Other values: Error codes indicating the reason for failure
 */
int tuya_ota_start(cJSON *upgrade)
{
    int rt = OPRT_OK;

    cJSON *type_item = cJSON_GetObjectItem(upgrade, "type");
    cJSON *size_item = cJSON_GetObjectItem(upgrade, "size");
    cJSON *url_item = cJSON_GetObjectItem(upgrade, "httpsUrl");
    cJSON *hmac_item = cJSON_GetObjectItem(upgrade, "hmac");
    cJSON *md5_item = cJSON_GetObjectItem(upgrade, "md5");

    if (!cJSON_IsNumber(type_item) || !cJSON_IsString(size_item) || !cJSON_IsString(url_item) ||
        !cJSON_IsString(hmac_item) || !cJSON_IsString(md5_item)) {
        PR_ERR("ota upgrade info invalid");
        return OPRT_CJSON_GET_ERR;
    }

    if (!s_ota_mutex) {
        return OPRT_INVALID_PARM;
    }
    if (!iot_work_begin()) {
        return OPRT_RESOURCE_NOT_READY;
    }
    if (!ota_try_acquire()) {
        iot_work_end();
        return OPRT_RESOURCE_NOT_READY;
    }

    tuya_ota_t *ota = s_ota_ctx;
    if (ota == NULL) {
        ota_release();
        iot_work_end();
        PR_ERR("ota context not initialized");
        return OPRT_INVALID_PARM;
    }

    ota->channel = type_item->valueint;
    ota->msg.file_size = atol(size_item->valuestring);
    strncpy(ota->msg.fw_url, url_item->valuestring, sizeof(ota->msg.fw_url) - 1);
    ota->msg.fw_url[sizeof(ota->msg.fw_url) - 1] = '\0';
    strncpy(ota->msg.fw_hmac, hmac_item->valuestring, sizeof(ota->msg.fw_hmac) - 1);
    ota->msg.fw_hmac[sizeof(ota->msg.fw_hmac) - 1] = '\0';
    strncpy(ota->msg.fw_md5, md5_item->valuestring, sizeof(ota->msg.fw_md5) - 1);
    ota->msg.fw_md5[sizeof(ota->msg.fw_md5) - 1] = '\0';

    THREAD_CFG_T thrd_param = {0};
    thrd_param.priority = THREAD_PRIO_3;
    thrd_param.stackDepth = 4086;
    thrd_param.thrdname = "tuya_ota";
    rt = core_thread_create_and_start(&(ota->upgrade_thrd), NULL, NULL, ota_process_thread_func, ota, &thrd_param);
    if (rt != OPRT_OK) {
        ota_release();
        iot_work_end();
    }

    return rt;
}

/**
 * @brief Reports the upgrade status for Tuya OTA.
 *
 * This function is used to report the upgrade status for Tuya OTA.
 *
 * @param handle Pointer to the Tuya OTA handle.
 * @param status The upgrade status to be reported.
 *
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_ota_upgrade_status_report(tuya_ota_t *handle, int status)
{
    int ret = OPRT_OK;
    tuya_iot_client_t *client = handle->config.client;
    ret = matop_service_upgrade_status_update(&client->matop, handle->channel, status);
    return ret;
}

/**
 * @brief Reports the progress of the OTA upgrade.
 *
 * This function is used to report the progress of the OTA upgrade to the Tuya
 * Cloud.
 *
 * @param handle Pointer to the `tuya_ota_t` structure.
 * @param percent The progress percentage of the OTA upgrade.
 *
 * @return Returns 0 on success, or a negative error code on failure.
 */
int tuya_ota_upgrade_progress_report(tuya_ota_t *handle, int percent)
{
    tuya_iot_client_t *client = handle->config.client;
    return tuya_mqtt_upgrade_progress_report(&client->mqctx, handle->channel, percent);
}
