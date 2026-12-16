#!/bin/bash

ROFI_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1

"$ROFI_DIR/bin/rofi-polkit-agent" --theme "$ROFI_DIR/themes/polkit.rasi"
