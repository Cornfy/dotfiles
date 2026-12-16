#!/bin/bash

ROFI_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1

exec "$ROFI_DIR/bin/rofi-iwd" \
    -t "$ROFI_DIR/themes/wifi.rasi" \
    -p "$ROFI_DIR/themes/wifi-password.rasi"
