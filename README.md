# UniXNU iOS 16.7.16 on Xiaomi Mi A2 Lite (`xiaomi-daisy`)

Native bring-up of **unmodified iOS 16.7.16 (`20H392`, iPhone X `iPhone10,3`, XNU `8796.141.3`)** on a **Xiaomi Mi A2 Lite (`xiaomi-daisy`, Qualcomm Snapdragon 625 / MSM8953, 8× Cortex-A53, 3/32 GB)** using [UniXNU](https://github.com/UniXNU/UniXNU) and Mu-Silicium UEFI.

> **Status:** Archived / Hand-off release for the community.  
> No proprietary Apple binaries, IPSW files, kernelcaches, or trust caches are included in this repository — only our open-source drivers, board configs, DTS, UEFI overrides, XNU patches, and build scripts.

---

## Hardware-Verified Capabilities (Real `xiaomi-daisy`)

- **Interactive iOS 16.7.16 UI (~5 min cold boot):** Boots directly to the live Lock Screen (real iOS 16 wallpaper), unlocks via bottom edge-swipe to the Home Screen, and opens **Settings**, **Notification Center**, **Control Center**, and **App Library** with zero crashes / zero resprings.
- **8-Core SMP + CPU Overclock (1.69 GHz / 2.02 GHz):** All 8× Cortex-A53 cores online (`CLUSTER_TYPE_SMP`). Direct SPMI voltage control of **`PM8953 S5 (VDD_APC)`** (`ppid=0x120`, `owner=EE0`, 790 mV → 1000–1045 mV) + dual A53 PLL bring-up (`0x0b116000` for Cluster 0 and `0x0b016000` for Cluster 1) verified at **1401 MHz**, **1689 MHz**, and stock max **2016 MHz**.
- **~2.45 GiB Usable RAM (out of 3 GiB physical):** Backported `darwinboot-memory-excluded` to XNU 8796 + `ADD_LIMIT = 3 GiB` in `DaisyBootMemoryDxe.c`, spanning both DRAM banks (`0x4C000000..0xFFFFFFFF`) around the TZ/modem/framebuffer hole (`2,505 MiB` usable verified in `ramoops`).
- **Internal eMMC (`SDCC1`) + 1.5 GiB `/private/var`:** 32-bit **ADMA2** reads (zero PIO fallback) + bounded PIO writes. APFS rootfs (`OS` + `SystemOS` union on `/`) + **1.5 GiB HFSX `/private/var`** on `/dev/daisyvar0` (`LBA 0x2000000..0x2300000`, 0 MiB RAM used, `1.15 GB` free in Settings, automatic clean reformat on dirty/inconsistent non-journaled HFS+).
- **Goodix GT917D Touchscreen (`0x5d`) + Qualcomm RPM SMD:** Custom RPM SMD client (`rpm_requests` over `RPM_MSG_RAM 0x00060000`, word-access 88B) enabling **`PM8953 L6` (1.80 V VDDIO)** and **`L10` (2.85 V AVDD28)**, plus `BLSP1 QUP3` I2C driver (`0x078b7000`, `GPIO 10/11`, `RST 64`, `INT 65`) feeding `SweetHID` (`1080×2280` + 48px bottom edge-swipe).
- **Physical Buttons & Real LCD Backlight (in iOS):** Power & Vol- via `PM8953 PON` SPMI (`0x810`), Vol+ via `TLMM GPIO 85`. Real **PMI8950 WLED** backlight control (`ppid=0x3d8`, reg `0x46`) wired to `SweetFramebuffer` `display on/off`.
- **Lossless USB Kernel Logs:** `lk2nd ramoops` (`0xbfec0000`, 256 KiB) with page retirement in `vm_resident.c`, pullable in 25 ms via `fastboot oem ramoops console` + `fastboot get_staged <file>`.

---

## Known Issues

- **No button input in UEFI / `DarwinBoot` menu (cosmetic):** `uefi-daisy` does not include a `KeypadDxe` (`SimpleTextInput` / `ConIn`) driver for `xiaomi-daisy`, so Mu-Silicium prints `SetupKeypad: Failed to Locate STI Device Path! Status = Not Found` and BDS prints `[Bds] Connect ConIn failed - Not Found!!!`. Navigation keys do not work in the `UniXNU` boot menu; it simply auto-boots entry `1` (`UniXNU`) once the countdown finishes. Physical buttons (`Power`, `Vol+`, `Vol-`) work normally once XNU / iOS boots.
- **Software rendering (~2 FPS):** Adreno 506 GPU acceleration is not enabled yet.
- **Clean shutdown / cold boot time (~5 min):** Non-journaled HFS+ on `/dev/daisyvar0` auto-reformats on dirty boot, so `lsd` rebuilds its database on each reboot.

---

## Repository Layout

| Path | Description |
| :--- | :--- |
| `docs/STATUS.md` | Full engineering notes, memory map, and rebuild commands |
| `docs/ramoops_ios64.txt` | Real hardware boot log (`ios64`: 2.45 GiB RAM, 1.5 GiB `/private/var`, 1689 MHz, Goodix, WLED) |
| `board/` | `UniXNU-daisy` `board.toml`, `dts/daisy.dts`, and live hardware `daisy_live.dts` |
| `uefi/` | `uefi-daisy` `DaisyBootMemoryDxe.c` (`ADD_LIMIT=3GB`), `MemoryMapLib.c`, `daisy.dsc` |
| `xnu/bsd/dev/daisy_input.c` | PM8953 PON + GPIO 85 buttons, RPM SMD (`L6`/`L10`), Goodix GT917D I2C driver |
| `xnu/bsd/dev/vince_mmc.c` | SDCC1 ADMA2 + `/dev/daisyvar0` + PM8953 S5 OC + PMI8950 WLED backlight |
| `xnu/bsd/dev/daisy_var.c` | 1.5 GiB streaming HFSX `/private/var` + dirty/inconsistent auto-reformat |
| `xnu/iokit/Kernel/arm/` | `SweetFramebuffer.cpp` (24bpp RGB888 + WLED), `SweetSurface`, `SweetBattery`, `SweetWatchdog`, `hid/SweetHID.cpp` |
| `xnu/osfmk/` | `darwinboot-memory-excluded` backport for XNU 8796 + `lk2nd ramoops` console |
| `xnu/security/mac_base.c` | Permissive Sandbox MACF stand-in (`daisy_permissive_sb=1`) |
| `drivers/` | `ArmCpu.cpp`, `NativeRamBlock.cpp`, `devicetree.py`, `profile.toml` |
| `scripts/` | `splice_uefi.py`, `make_1536m_var.py`, `append_plists.py` |

---

## What Remains (For Anyone Continuing)

1. **Adreno 506 GPU acceleration** — currently software-rendered (~2 FPS).
2. **Wi-Fi (`WCNSS/Pronto`), Bluetooth & SSH** — see `unixnu-vince` (same MSM8953 SoC) SMD/WLAN patches for reference.
3. **Cellular / SIM / baseband** — not implemented (no modem / QMI / telephony support).
4. **Battery telemetry & charging** — `SweetBattery` is currently a stub (no real PMI8950 fuel gauge / charging status or control).
5. **Backlight brightness control** — currently PMI8950 WLED on/off toggle only (no brightness level adjustment).
6. **Audio (speakers, microphones) & vibration / haptics** — not implemented.
7. **Cameras & sensors** (accelerometer, gyro, proximity, ambient light, fingerprint, etc.) — not implemented.
8. **`App` Cryptex (`/System/Cryptexes/App`)** — mount for Safari + seed remaining stock apps into `/private/var`.
9. **HFS+ clean sync / journaling** — persist `lsd` database across reboots for ~2 min warm boots.

---

## Credits & Upstream Attribution

This port builds on top of several open-source projects and reference ports:

- **[UniXNU](https://github.com/UniXNU/UniXNU)** — build system, `DarwinBoot`, `ArmCpu`, `RamBlock`, `XnuPrelink`, and the `darwinboot-memory-excluded` patch (backported here from XNU 12377 to XNU 8796).
- **Mu-Silicium UEFI / `uefi-whyred` (N1709)** — UEFI base adapted for `xiaomi-daisy` (`MemoryMapLib`, `SimpleFbDxe`, `DaisyBootMemoryDxe`).
- **`unixnu-vince`** — MSM8953 reference port from which the base SDCC1 eMMC driver (`vince_mmc.c`), `SweetFramebuffer` / `SweetSurface` / `SweetBattery` / `SweetWatchdog` / `SweetHID` architecture, and A53 PLL bring-up approach were adapted.
- **Apple Open Source** — XNU `8796.141.3`, `hfs-627.100.6`, and `IOHIDFamily-1915.140.3`.
- **`lk2nd`** — MSM8953 bootloader and `ramoops` USB console mechanism.

**Daisy-specific additions & fixes in this repo:**
- 32-bit **ADMA2** eMMC reads + bounded PIO writes + 1.5 GiB streaming HFSX `/dev/daisyvar0` with dirty/inconsistent auto-reformat (`daisy_var.c`).
- Qualcomm **RPM SMD** client (`rpm_requests` via `RPM_MSG_RAM 0x00060000`, word-access 88B) enabling `PM8953 L6` (1.80 V) & `L10` (2.85 V), **Goodix GT917D (`0x5d`)** I2C touch driver, and Power/Vol+/Vol- buttons (`daisy_input.c`).
- Direct SPMI voltage control of **`PM8953 S5 (VDD_APC)`** (`790 mV → 1000–1045 mV`) + dual A53 PLL overclock (`0x0b116000` & `0x0b016000`) up to **2.02 GHz** on all 8 cores.
- Real **PMI8950 WLED** backlight sleep/wake (`ppid=0x3d8`, reg `0x46`) hooked into `SweetFramebuffer`.
- **~2.45 GiB usable RAM** via `ADD_LIMIT = 3 GiB` in `DaisyBootMemoryDxe.c` + XNU 8796 backport of `darwinboot-memory-excluded`.
- `lk2nd ramoops` persistent USB kernel log (`0xbfec0000`) with page retirement in `vm_resident.c`.

> **Development note:** Drivers, patches, and debugging in this port were developed with AI assistance and verified on real `xiaomi-daisy` hardware.
