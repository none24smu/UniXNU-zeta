#!/bin/bash
# Copy the Duo's own ADSP and QCA6490 firmware to /private/var/ngpu/firmware/ on a running boot through the kernel shell
# (ZetaAdsp.c and wifi/zeta_wifi_glue.c read them there). Files already there with the same size are skipped.
#   zeta-push-firmware.sh <stage dir: adsp.mdt adsp.bNN amss.bin amss20.bin m3.bin bdwlan.elf regdb.bin> [capture dir]
# Firmware sources: SD2Firmware dsp_a.img image/adsp.* and modem_a.img image/{amss,amss20,m3,regdb}.bin, bdwlan.elf.
set -u
STAGE=$1; CAPTURE=${2:-}
SHELL_PY=$(dirname "$(readlink -f "$0")")/zeta-shell.py
args=(); [ -n "$CAPTURE" ] && args=(--capture "$CAPTURE")
python3 "$SHELL_PY" "${args[@]}" mkdir /private/var/ngpu/firmware >/dev/null 2>&1
listing=$(python3 "$SHELL_PY" "${args[@]}" ll /private/var/ngpu/firmware 2>/dev/null)
for f in "$STAGE"/hpbtfw10.tlv "$STAGE"/hpnv10.* "$STAGE"/bt-address "$STAGE"/adsp.mdt "$STAGE"/adsp.b* "$STAGE"/m3.bin "$STAGE"/bdwlan.elf "$STAGE"/regdb.bin "$STAGE"/amss.bin "$STAGE"/amss20.bin; do
  [ -f "$f" ] || continue
  name=$(basename "$f"); size=$(stat -c %s "$f")
  if echo "$listing" | grep -qE "(^|[[:space:]])$size[[:space:]].*$name\$"; then echo "skip $name"; continue; fi
  for try in 1 2 3; do
    if python3 "$SHELL_PY" "${args[@]}" --timeout 900 put "$f" "/private/var/ngpu/firmware/$name" >/dev/null 2>&1; then echo "put $name ($size)"; break; fi
    echo "retry $name"; sleep 3
  done
done
python3 "$SHELL_PY" "${args[@]}" ll /private/var/ngpu/firmware
