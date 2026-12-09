# POCO F1 (`beryllium`) Hardware Support & Build Notes

- **SoC**: Qualcomm SDM845 (`arch/arm64/boot/dts/beryllium/{board.dts,soc.dtsi}`)
- **Kernel**: XNU `xnu-12377.121.6` + HakiOS (`WIFI_BACKEND=ath10k`)
- **Loader**: `arch/arm64/boot/loader.efi` (`LOADER_CFLAGS="-DHAKIOS_LOADER_NO_RAW_LOG=1"`)

## Hardware Matrix

| Subsystem | Status | Notes |
|---|---|---|
| Boot / CPU / Clock / DDR | Working | `cpus=8 cpufreq=1 ddr=1`, `root_apfs=ufs_darwin` (`sda22`) |
| Display / UI (iOS 27) | Partial | 1080×2246 DSI, **laggy UI on iOS 27** (Metal compositing overhead on Adreno 630) |
| Touch / Buttons | Working | Novatek `nt36672a`, power & volume keys |
| Brightness Slider | Working | PMI8998 WLED (`backlight=2 bl_backend=wled`) + `libhakios-brightness.dylib` |
| GPU (Adreno 630) | Partial | `gpu=1 gpu_va=1 gpu_keep=1 adreno_speed=4 metal_gmem_binning=1` (renders, iOS 27 UI still laggy) |
| Haptics | Not working | PMI8998 SPMI `0x3c0` (`haptic=4`/`5`) initializes in logs, but no physical vibration works on device |
| Thermal / Battery | Working | `thermal=1 battery=1` |
| UFS Persistence | Partial | Standalone `ufs_native=1` + dual write windows (`ufshc_allow_oops_write` + `ufshc_set_write_window` for `darwin` `sda22`); `var_store=1` registers and runs at shutdown |
| Wi-Fi (WCN3990 `ath10k`) | Partial | `mi8rp_mss=4` and `mi8rp_mss=5` pass; `mi8rp_mss=6` panics early before 25 s oops flush |
| Bluetooth (WCN3990 UART6) | Not working | GENI loopback passes (`0x4380e`/`0xc3e0e`); `0xc0` @ 2400 + `0xfc` @ 115200 emits `0x81`, `EDL_PATCH_GETVER` times out at 500 ms |
| Audio (`tas2559` + `wcd9340`) | Not working | `audio=0 adsp=0`; `tas2559` on `i2c5` not ported yet |

## Build Commands

```bash
THEOS=/path/to/theos DARWIN_SDK=/path/to/iPhoneOS16.5.sdk TOOLCHAIN=cctools WIFI_BACKEND=ath10k JOBS=9 kernel/build.sh -j9
LOADER_CFLAGS="-DHAKIOS_LOADER_NO_RAW_LOG=1" arch/arm64/boot/build.sh
```
