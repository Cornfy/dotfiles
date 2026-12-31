#!/bin/bash

ROFI_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1

exec "$ROFI_DIR/bin/rofi-bluetooth" \
    -t "$ROFI_DIR/themes/bluetooth.rasi" \
    -p "$ROFI_DIR/themes/bluetooth-pin.rasi"
