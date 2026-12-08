#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

rm -rf /tmp/aera_vab_ota 2>/dev/null

# Detect a stock OxygenOS/ColorOS payload by the "my_product" marker near
# the start of the file (heuristic, matches how these payloads self-identify
# their partition list) and precreate the my_company/my_preload super stubs
# stock first-stage init expects, before the flash happens. See
# vab_guard/README.md for the full safety gating this goes through.
if [ -f "$1" ] && head -c 2097152 "$1" 2>/dev/null | grep -aq "my_product"; then
    [ -x /system/bin/aston-vab-guard ] && /system/bin/aston-vab-guard --precreate-oplus
fi
exit 0
