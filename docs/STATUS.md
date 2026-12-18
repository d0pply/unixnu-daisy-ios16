# UniXNU on Xiaomi Mi A2 Lite (`xiaomi-daisy`) — Status & Handoff

**Last updated**: 2026-12-12  
**Target device**: Xiaomi Mi A2 Lite (`xiaomi-daisy`, 3/32 GB, Qualcomm Snapdragon 625 / MSM8953, 8× Cortex-A53 ARMv8.0, 4 KiB pages)  
**Target OS**: Unmodified iOS 16.7.16 (build `20H392`, iPhone X `iPhone10,3`, XNU `8796.141.3`)  
**Boot chain**: `lk2nd` → `fastboot boot <boot.img>` → Mu-Silicium UEFI (`uefi-daisy`, `ADD_LIMIT=3GB` + `ios44.dtb`) → `UniXNURamDiskDxe` (`uefi-chunks`) → `DarwinBoot` (`darwinboot-memory-excluded`, **~2.2–2.45 GiB usable RAM**) → prelinked XNU 8796.141.3 (23 Apple kexts + built-in `SweetHID`) → **8-Core SMP @ 1689 MHz (up to 2016 MHz via `PM8953 S5` SPMI)** → eMMC `SDCC1` (32-bit **ADMA2** read + bounded PIO write) → APFS rootfs (`OS` + `SystemOS` union on `/`) + **1.5 GiB HFSX `/private/var` on eMMC `/dev/daisyvar0` (0 MiB RAM!)** → `/sbin/launchd` (PID 1) → **LIVE INTERACTIVE iOS 16.7.16 LOCK SCREEN + HOME SCREEN + SETTINGS + NOTIFICATION CENTER IN ~5 MIN, WITH WORKING GOODIX GT917D TOUCHSCREEN, POWER/VOL+/VOL- BUTTONS, AND PMI8950 WLED BACKLIGHT!**

---

## 1. Current Milestone (Hardware-Verified on Real `xiaomi-daisy`)

**Real unmodified iOS 16.7.16 boots in ~5 min (cold boot) to the interactive Lock Screen & Home Screen (`Settings`, Notification Center, Control Center, App Library — zero crashes / zero resprings!), with:**
- **~2.20–2.45 GiB usable RAM** (out of 3 GiB physical DRAM, backported `darwinboot-memory-excluded` spanning both DRAM banks `0x4C000000..0xFFFFFFFF` around the TZ/modem/FB hole!)
- **1.5 GiB writable HFSX `/private/var` on eMMC `/dev/daisyvar0`** (`1.15 GB` free in Settings, 0 MiB RAM, auto-reformats cleanly on dirty/inconsistent non-journaled HFS+ in <1s)
- **Full 8-core SMP @ 1689 MHz** (`PM8953 S5 VDD_APC` boosted via SPMI `790 mV → 1000 mV`, both Cluster 0 `0x0b116000` & Cluster 1 `0x0b016000` A53 PLLs locked; also verified up to stock max **2016 MHz @ 1045 mV**!)
- **Working Goodix GT917D touchscreen (`0x5d`)** powered by real **RPM SMD (`rpm_requests`, `RPM_MSG_RAM 0x00060000`, word-access 88B)** enabling `PM8953 L6` (1.80V VDDIO) + `L10` (2.85V AVDD28), with 48px bottom edge-swipe to unlock!
- **Working Power / Vol+ / Vol- buttons** (`PM8953 PON` SPMI + `TLMM GPIO 85`)
- **Working PMI8950 WLED real LCD backlight** (`ppid=0x3d8`, reg `0x46`) wired to `SweetFramebuffer` `display on/off` (Power button turns real panel backlight off & on!)
- **Lossless USB console logging** via `fastboot oem ramoops console` + `fastboot get_staged <file>`

Verified working builds:
1. **`daisy-xnu-ios64.img`** — Latest (`owned_memory_size = 0xB4000000`, ~2.45 GiB physical max RAM + 1.5 GiB `/dev/daisyvar0` + 1689 MHz 8-core + WLED + Goodix touch + buttons).
2. **`daisy-xnu-ios63.img`** — Hardware-verified: 5 min boot, 2.20 GiB RAM (`free=2064MB`), 1.5 GiB `/dev/daisyvar0` (`1.15 GB` free in Settings), zero crashes in Settings & Notification Center, working Goodix touch, Power/Vol buttons, PMI8950 WLED backlight, 1689 MHz 8-core SMP.
3. **`daisy-xnu-ios60.img`** — Hardware-verified: 2016 MHz (2.0 GHz) on all 8 cores @ 1045 mV + PMI8950 WLED backlight.
4. **`daisy-xnu-ios55.img`** — Hardware-verified: first unlock to live iOS 16.7.16 Home Screen with working Goodix GT917D touchscreen + RPM SMD `L6`/`L10`.
5. **`daisy-xnu-ios44.img`** — Contains the proven 3783-byte `daisy.dtb` (no `ramoops@bfe80000` hole splitting Bank 1; kernel retires `0xbfe80..0xbff00` in `vm_resident.c`).

---

## 2. Key Technical Details (What Was Fixed)

1. **UEFI + RAM (`~2.2–2.45 GiB`)**:
   - `uefi-daisy/Platforms/Xiaomi/daisyPkg/Drivers/DaisyBootMemoryDxe/DaisyBootMemoryDxe.c`: `ADD_LIMIT` raised from `2 GiB` → `3 GiB`.
   - Backported `darwinboot-memory-excluded` (`window-memory-excluded-ranges.patch`) to XNU 8796 (`bsd/vm/vm_unix.c`, `osfmk/arm/pmap/pmap.c`, `pmap.h`, `osfmk/arm64/arm_vm_init.c`, `osfmk/vm/vm_resident.c`).
   - `UniXNU-daisy/board.toml`: `owned_memory_size = "0xB4000000"`, `owned_memory_excluded_ranges = 32`.
   - Always splice the newly built `SILICIUM_UEFI.fd.gz` + the proven 3783-byte `ios44.dtb` (because `UniXNU-daisy/dts/daisy.dts` has `ramoops@bfe80000` which splits Bank 1; XNU's `vm_resident.c` already retires `0xbfe80..0xbff00`).
2. **8-Core CPU Overclock (`1401` / `1689` / `2016 MHz`)**:
   - `VDD_APC` on MSM8953 is **`PM8953 S5`** (`ppid=0x120`, `apid=49`, `owner=EE0` = APPS, FTSMPS Range 0 = `5 mV/step`; `lk2nd` leaves it at `0x9e` = 790 mV).
   - `vince_mmc.c` (`daisy_oc_init()`, controlled by `daisyoc=<MHz>` boot-arg, runs right after `daisy_ramoops_init()`): boosts `S5` via SPMI command channel `0x02400000 + 0x8000 * apid` (`0xbe` = 950 mV for 1401 MHz, `0xc8` = 1000 mV for 1689 MHz, `0xd1` = 1045 mV for 2016 MHz), verifies readback, then locks **both** Cluster 0 (`0x0b116000`) and Cluster 1 (`0x0b016000`) A53 PLLs and switches `0x0b111054` / `0x0b011054` to `0x501`.
3. **RPM SMD + Goodix GT917D Touchscreen + Buttons + WLED Backlight**:
   - `bsd/dev/daisy_input.c`: maps both `SMEM_PA` (`0x86300000`) and `RPM_MSG_RAM_PA` (`0x00060000`, 32 KiB), supports `aux_base`, `$TOC` partitions, and **word-access SMD (`isz=88`, `rx` at `+44`)**; opens `rpm_requests` (`cid=4`) and enables `PM8953 L6` (1.80V) + `L10` (2.85V).
   - Goodix GT917D (`0x5d` on `BLSP1 QUP3` `0x078b7000`, `GPIO 10/11` I2C, `GPIO 64` RST, `GPIO 65` INT): 60 ms INT-LOW sync after RST HIGH, `NO_PULL` input, `0x8040=0`, `0x814E` polling → `sweet_hid_touch()` (`SweetHID`, `1080×2280` + 48px edge-swipe).
   - Power & Vol- via `PM8953 PON 0x810` (`apid=44`), Vol+ via `TLMM GPIO 85` → `sweet_hid_key()`.
   - `vince_mmc.c` (`daisy_wled_set()`): toggles `PMI8950 WLED_CTRL` (`ppid=0x3d8`, `apid=6`, reg `0x46` = `0x80`/`0x00`) from `SweetFramebuffer.cpp` on `display on/off`.
4. **1.5 GiB `/private/var` on eMMC `/dev/daisyvar0`**:
   - `vince_mmc.c`: hard-fenced to `LBA 0x2000000..0x2300000` (`DAISY_VAR_NSECT = 0x300000ULL` = 1536 MiB).
   - `daisy_var.c` + `daisy_var_image.h`: 1.5 GiB HFSX (`393,216` blocks) + 5 `skip-setup` binary plists (`20H392`). Auto-reformats in <1s whenever `dirty` (`!kHFSVolumeUnmountedBit`), `inconsistent` (`kHFSVolumeInconsistentBit`), `free < 8192`, or `totalBlocks != 393216`.

---

## 3. Next Steps (Roadmap)

1. **Adreno 506 GPU acceleration** (to move from software rendering ~2 FPS → hardware-accelerated UI; see `unixnu-vince` `0181-vince-adreno-506-bringup.patch`).
2. **Mount `App` Cryptex + Stock Apps** (currently only `Photos`, `App Store`, `Settings` appear because `App` cryptex `/System/Cryptexes/App` isn't mounted for `Safari` and removable stock apps aren't seeded into `/private/var/containers/Bundle/Application`).
3. **Wi-Fi (`WCNSS` / Pronto)** & **Audio** (see `unixnu-vince` `0119-vince-smd.patch` / `0120-vince-wlan-x1.patch`).
4. **Clean shutdown / HFS+ sync** (or HFS+ journaling) so `/dev/daisyvar0` persists `lsd` database across reboots cleanly (cutting boot from ~5 min → ~2 min!).

---

## 4. Key Files & Build Environment

### Local Output Artifacts
- `daisy-xnu-ios64.img` — **Latest**: ~2.45 GiB RAM (`0xB4000000`) + 1.5 GiB `/dev/daisyvar0` + 1689 MHz 8-core + WLED + Goodix touch + buttons.
- `daisy-xnu-ios63.img` — Hardware-verified: 2.20 GiB RAM + 1.5 GiB `/dev/daisyvar0` + 1689 MHz + WLED + Goodix touch + buttons, 5 min boot, Settings & Notification Center working with zero crashes.
- `daisy-xnu-ios44.img` — Source of the proven 3783-byte `daisy.dtb` used when splicing new builds.
- `daisy-userdata-ios16.img` — Already flashed to `userdata` (do NOT overwrite!).

### Linux / WSL Build Environment (`~/iosplayground/UniXNU`)
- **XNU working tree**: `~/iosplayground/UniXNU/out/daisy/ios-16.7.16-20H392/daisy/tree/.cache/xnu-work`
- **Dual trust cache**: `~/iosplayground/UniXNU/out/ipsw/20H392/daisy-20H392.trustcaches`
- **UEFI tree**: `~/iosplayground/uefi-daisy`
- **Reference ports**: `~/iosplayground/unixnu-vince`, `~/iosplayground/UniXNU-whyred`

### Quick Rebuild Commands (inside `~/iosplayground/UniXNU`)
```bash
./unixnu kernel
UNIXNU_UNIQUE_CHIP_ID=0x0000000000000625 ./unixnu payload \
  --uefi ~/iosplayground/uefi-daisy \
  --trust-cache ~/iosplayground/UniXNU/out/ipsw/20H392/daisy-20H392.trustcaches \
  --kernel-arg smp=1 \
  --kernel-arg armcpu-self-ipi=1 \
  --kernel-arg aks=1 \
  --kernel-arg daisymhz=800 \
  --kernel-arg daisyoc=1689 \
  --kernel-arg vincefb_fill=1 \
  --kernel-arg sweetfb_noconsole=1 \
  --kernel-arg sweetsample=SpringBoard,lsd \
  --kernel-arg daisy_permissive_sb=1 \
  --kernel-arg vm_compressor=2
./unixnu bootimg --uefi ~/iosplayground/uefi-daisy
# Then splice new SILICIUM_UEFI.fd.gz + 3783-byte ios44.dtb + new ramdisk
```
