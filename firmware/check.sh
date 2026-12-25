#!/bin/sh
# Everything about the firmware that can be checked without a board.
#
# With ESP-IDF exported, the two firmwares are built as well; without it, only
# the host tests run, which is the part that needs nothing but a C compiler.
set -eu

here=$(cd "$(dirname "$0")" && pwd)

echo "== host tests"
make -C "$here/esp32/host_test" clean
make -C "$here/esp32/host_test" check e2e e2e-dongle e2e-mirror e2e-absent

if [ -n "${IDF_PATH:-}" ]; then
    echo "== building the server firmware"
    (cd "$here/esp32" && idf.py build)
    echo "== building the dongle firmware"
    (cd "$here/dongle" && idf.py build)
else
    echo "== ESP-IDF not in the environment, skipping the target builds"
fi
