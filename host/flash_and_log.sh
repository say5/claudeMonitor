#!/bin/sh
# Flash a firmware image, then save 20 seconds of device output to build/device.log.
# Usage: host/flash_and_log.sh [port] [image] [offset]
# Writes only the app by default, so saved Wi-Fi settings survive. For a full
# image use: host/flash_and_log.sh PORT build/hwtest.bin 0x0
set -e
cd "$(dirname "$0")/.."
PORT=${1:-/dev/ttyUSB0}
IMAGE=${2:-build/monitor-app.bin}
OFFSET=${3:-0x10000}
if [ "$OFFSET" = 0x10000 ]; then
    # After a Wi-Fi update the second slot is active: go back to the first.
    esptool --chip esp32 --port "$PORT" --baud 460800 erase-region 0xe000 0x2000
fi
esptool --chip esp32 --port "$PORT" --baud 460800 write-flash "$OFFSET" "$IMAGE" 2>&1 | tee build/flash.log
python3 - "$PORT" <<'PY' | tee build/device.log
import sys, time
import serial
s = serial.Serial(sys.argv[1], 115200, timeout=0.2)
s.dtr = False
s.rts = True
time.sleep(0.2)
s.rts = False
end = time.time() + 20
while time.time() < end:
    sys.stdout.write(s.read(4096).decode("utf-8", "replace"))
    sys.stdout.flush()
PY
