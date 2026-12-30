#!/usr/bin/env bash
# Run on Linux without a board, cloud credentials or radio.
set -eu
cd "$(dirname "$0")/../.."
bin=$(mktemp)
trap 'rm -f "$bin"' EXIT
cc -std=gnu99 -O1 -g -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -fsanitize=address,undefined -static-libasan -fno-sanitize-recover=all -fno-omit-frame-pointer -no-pie \
    -DENABLE_BLUETOOTH=1 -DLITTLE_END=1 -DMBEDTLS_CONFIG_FILE='"tuya_tls_config.h"' \
    -Iiot-core/{cloud,protocol,schema,lan,ble,utilities,core_system/include} \
    -Iiot-core/tuya_transport/{include/{transport,tls,http,mqtt},config} \
    -Ithird_party/{coreHTTP/source/include,coreMQTT/source/include,backoffAlgorithm/source/include,cJSON,mbedtls/include} \
    -Iport/linux/{include/{bluetooth,common,system},interface} \
    -Iiot-core/tuya_transport/src/mqtt tests/dp_async/{test,mqtt_window}.c \
    third_party/coreMQTT/source/{core_mqtt,core_mqtt_serializer,core_mqtt_state}.c \
    iot-core/core_system/src/{tuya_queue,core_network}.c third_party/cJSON/cJSON.c \
    iot-core/ble/{ble_dp,ble_trsmitr}.c iot-core/schema/tuya_iot_dp.c \
    iot-core/utilities/{mix_method,crc_16,tuya_list}.c third_party/mbedtls/library/{base64,constant_time}.c -lm -o "$bin"
timeout 15s "$bin"
