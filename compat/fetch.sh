#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Fetch the headers that the layers are compiled against, and the examples that their checks
# build: NimBLE as ESP-IDF uses it, the parts of ESP-IDF itself that are needed, and BTstack.
# None of it is copied into btshare: it is fetched at a fixed version into upstream/, which git
# ignores. NimBLE and ESP-IDF are Apache-2.0.
set -e
cd "$(dirname "$0")"
IDF_TAG=v6.1.1
NIMBLE_COMMIT=544bb668add673bc8ab66877773cfa86067df1ea	# what ESP-IDF v6.1.1 uses

mkdir -p upstream
if [ ! -d upstream/esp-nimble/nimble ]; then
	rm -rf upstream/esp-nimble
	git init -q upstream/esp-nimble
	git -C upstream/esp-nimble fetch -q --depth 1 https://github.com/espressif/esp-nimble "$NIMBLE_COMMIT"
	git -C upstream/esp-nimble -c advice.detachedHead=false checkout -q FETCH_HEAD
fi
if [ ! -d upstream/esp-idf/components/bt/porting ]; then
	rm -rf upstream/esp-idf
	git clone -q --depth 1 --filter=blob:none --sparse -b "$IDF_TAG" -c advice.detachedHead=false \
		https://github.com/espressif/esp-idf upstream/esp-idf
	git -C upstream/esp-idf sparse-checkout set components/bt/porting components/bt/host/nimble/port \
		components/bt/host/bluedroid/api/include \
		examples/bluetooth/nimble/common/nimble_peripheral_utils examples/bluetooth/nimble/bleprph \
		examples/bluetooth/bluedroid/ble/gatt_server/main examples/bluetooth/bluedroid/ble/gatt_server_service_table/main \
		examples/bluetooth/bluedroid/ble/gatt_security_server/main
fi
# BTstack is under BlueKitchen's own licence, which allows use for personal benefit only: see
# compat/btstack/README.md before using it for anything else.
BTSTACK_TAG=v1.8.3
if [ ! -d upstream/btstack/src ]; then
	rm -rf upstream/btstack
	git clone -q --depth 1 --filter=blob:none --sparse -b "$BTSTACK_TAG" -c advice.detachedHead=false \
		https://github.com/bluekitchen/btstack upstream/btstack
	git -C upstream/btstack sparse-checkout set src platform/posix tool example
fi
