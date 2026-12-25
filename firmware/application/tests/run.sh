#!/bin/sh
# Builds the real button, slot LED and animation code for the host and runs test_led_animations.c.
# Usage: run.sh [firmware/application/src directory to test]
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../src}
common=$here/../../common
sdk=$here/../../nrf52_sdk
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

# Headers that are not listed here are replaced by sdk_stub.h
real=" nrfx_pwm.h nrf_drv_pwm.h hal/nrf_pwm.h nrf52840_bitfields.h app_cmd.h battery_health.h bsp_delay.h bsp_time.h dataframe.h \
device_info.h hw_connect.h netdata.h rfid_main.h rgb_marquee.h settings.h syssleep.h tag_base_type.h tag_emulation.h usb_main.h \
utils.h stdint.h stdlib.h string.h stdbool.h stdio.h stddef.h math.h sys/types.h "
sources="$src/app_main.c $src/rfid_main.c $src/rgb_marquee.c $src/utils/dataframe.c $src/utils/syssleep.c
$src/utils/battery_health.c $src/bsp/bsp_time.c $src/bsp/bsp_delay.c $common/hw_connect.c
$sdk/modules/nrfx/drivers/src/nrfx_pwm.c"
headers="$src/*.h $src/bsp/*.h $src/utils/*.h $src/rfid/nfctag/tag_emulation.h $common/hw_connect.h
$sdk/modules/nrfx/drivers/include/nrfx_pwm.h $sdk/modules/nrfx/hal/nrf_pwm.h"
for h in $(cat $sources $headers | sed -n 's/^ *#include *[<"]\([^>"]*\)[>"].*/\1/p' | sort -u); do
    case "$real" in *" $h "*) continue ;; esac
    mkdir -p "$out/stub/$(dirname "$h")"
    echo '#include "sdk_stub.h"' > "$out/stub/$h"
done
${CC:-gcc} -std=gnu11 -g -O1 -Wall -Werror -Wno-unused -Wno-array-parameter -Wno-int-to-pointer-cast -Wno-format-overflow \
    -fshort-enums -fsanitize=address,undefined \
    -DPROJECT_CHAMELEON_ULTRA -DFW_VER_NUM=0 $CFLAGS \
    -I"$out/stub" -I"$here" -I"$src" -I"$src/bsp" -I"$src/utils" -I"$src/rfid/nfctag" -I"$common" \
    -I"$sdk/integration/nrfx/legacy" -I"$sdk/modules/nrfx/drivers/include" -I"$sdk/modules/nrfx" -I"$sdk/modules/nrfx/mdk" \
    -Dmain=firmware_main $sources "$here/test_led_animations.c" -lm -o "$out/test"
"$out/test"
