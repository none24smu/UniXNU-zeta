# SM8350 sibling-port fixes wired into zeta (2026-12-18)

Every piece is off unless its boot-arg is given, so one kernel carries all of them. The boot-args line is limited to 1023
bytes and the running image already uses 1013, so `zhw=<n>` turns them on in one argument: bit 0 ADSP + battery, bit 1
Wi-Fi with mip's whole verified profile below (and `wifi_fw=amss.bin`), bit 2 power + volume keys, bits 4..6 the
Bluetooth mode. The image uses `zhw=103`: battery, Wi-Fi, keys and the native Bluetooth stack. `zhw=87` has the Bluetooth LE scan instead; a long argument, when given, wins over zhw. Firmware is the Duo's own, copied to
`/private/var/ngpu/firmware/` by `./build.py install` (sources: `dsp_a`
image/adsp.*, `modem_a` image/{amss,amss20,m3,regdb}.bin + bdwlan.elf, `bluetooth_a` image/hpbtfw10.tlv + hpnv10.*).

| Piece | Source | Files | Boot-arg | Log / shell |
|---|---|---|---|---|
| ADSP + battery (pmic_glink battmgr, IOPMPowerSource) | GuoTailor/mip `ci-battery.patch` (Mi 11 Pro, xnu-12377.121.6, device-verified) | `package/ZetaAdsp*.{c,inc}`, `ZetaBattery*` | `zeta-adsp=1` | `adsp:` lines; shell `adsp status`, `hw`; sysctl `kern.zeta_battery` |
| Wi-Fi QCA6490 (PCIe0, MHI, QMI, ath11k, Apple80211, en0) | mip `ci-wifi.patch` + `tools/mk-ath11k.sh` + `wifi/lx` | `package/wifi/`, `scripts/mk-ath11k.sh` | `hakiospcie_wifi=24 hakiospcie_runtime=1 hakiospcie_dma_verified=1 wifi_board_cap=0 wifi_mem_real=1 wifi_board_elf=1 wifi_grant=1 wifi_fw=amss.bin` (+ `wifi_early=1` if the log stops at dma-prepare) | `wifi-pcie:` / `lx:` lines; `zeta-wifi:` firmware reads |
| Large kernel events (Wi-Fi join) | mip `ci-wifi.patch` kern_event.c | `unixnu/patches/xnu-12377/zzzzzzzzzzz-zeta-kev-cluster.patch` | always | - |
| Bluetooth QCA6490 (UART, re-pinned SE18 -> SE13) | ouou12138/hackios-venus `bluetooth/` | `package/bt/` | `vbt=5` (identify + firmware + LE scan) or `vbt=6` (native stack) | `bt-venus:` lines |
| Volume keys | HackiOS `drivers/board/buttons.c` rules, Duo dtbo | `package/HidInputProbe.cpp` | `offline-power-key=1 offline-volume-keys=1` | `zeta-hid: volume` |
| CAMetalLayer drawable unstick | HackiOS 2d101f8 (Arcturus, iOS 27.2) | `package/NativeMetal-zzzzz-drawable-unstick.patch` | on; `m2v_unstick=0` off | `drawables: unstick #n` |
| Render-server QoS | HackiOS 0988e7a | `package/NativeMetal-zzzzzz-render-server-qos.patch` | always (backboardd only) | - |

Duo-vs-donor checks (vendor_boot DT "Lahaina V2.1", dtbo "Surface Duo2 MP", msm-5.4 gcc-lahaina.c / pinctrl-lahaina.c):
- Wi-Fi: wlan-en gpio64, bt-en gpio65, sw-ctrl gpio153, PERST gpio94, CLKREQ gpio95, the identical 75-entry pcie0 PHY
  sequence, supplies smpe2/smpb11/smpb10/smpc1/smpb12/ldoe7 at mars's voltages. Only the firmware differs: the Duo's
  amss.bin is 5,244,640 bytes (mip pins mars's 5,236,304 by CRC), hence `wifi_fw=amss.bin`; try `wifi_fw=amss20.bin` if
  the chip reports v2.
- BT: Duo uses QUP wrapper 1 SE13 (0xa94000, gpio0 CTS / 1 RTS / 2 RX / 3 TX, function qup13), not SE18: GCC votes
  0x52008 bits 18-21,27, CBCRs 0x18004/0x18008/0x185fc, RCG 0x18600 (same parent map and table as venus's).
- ADSP: SMEM 0x80900000, pil_adsp 0x86100000 + 0x2100000, Duo adsp.mdt relocatable within it.
- Not ported: mip's cpufreq (our sheng CpuFreqProbe already does EPSS with a cap), mip GPU patches (its own Adreno
  driver), UniXNU upstream NativeMetal (now an A740-only PM4 driver), HackiOS BoardGPU (its own GPU kext), UniXNU
  turnip fence-watcher QoS (our Turnip Darwin KMD has no watcher), NativeIOA2Audio (bound to iOS 24A446's
  IOAudio2Family; ours is the macOS 26.5 KDK's, different vtable). No XNU port drives WSA883x/SoundWire speakers yet.
