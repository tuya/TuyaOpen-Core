#!/bin/sh
# Run from a Linux host with GCC and the address/undefined behavior sanitizers.
set -eu
cd "$(dirname "$0")/../.."
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT

cc -std=gnu11 -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -no-pie \
    -pthread -Iport/linux/include/common -Iport/linux/include/system -Iport/linux/interface \
    tests/port/linux_wait.c -o "$build/linux_wait"
"$build/linux_wait"
echo 'Linux queues, timeouts and EINTR passed'

for hz in 100 1000; do
    cc -std=c99 -Wall -Wextra -Werror -DconfigTICK_RATE_HZ=$hz tests/port/esp_wait.c -o "$build/esp_wait"
    "$build/esp_wait"
    echo "ESP-IDF wait conversion at $hz Hz passed (host)"
done
