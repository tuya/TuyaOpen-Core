/* Offline adapter for the BLE manager. No radio or system bus is needed. */
#include "core_bluetooth_ops.h"

static int stack(uint8_t role) { return OPRT_OK; }
static int register_gap(CORE_BLE_GAP_EVT_FUNC_CB cb) { return OPRT_OK; }
static int register_gatt(CORE_BLE_GATT_EVT_FUNC_CB cb) { return OPRT_OK; }
static int add_service(CORE_BLE_GATTS_PARAMS_T *service) { return OPRT_OK; }

CORE_BLUETOOTH_OPS_T core_bluetooth_ops_platform = {
    .stack_init = stack,
    .stack_deinit = stack,
    .gap_callback_register = register_gap,
    .gatt_callback_register = register_gatt,
    .gatts_service_add = add_service,
};
