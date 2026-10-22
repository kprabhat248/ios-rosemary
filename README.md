# ios-rosemary

**iOS 16 (XNU + iPhone userland) port target: Xiaomi Redmi Note 10S (`rosemary` / `secret`, MediaTek Helio G95 / MT6785).**

This repository contains the bootchain, kernel patches, custom device tree (ADT), and peripheral input drivers for running an Apple iOS 16 (iPhone X / D22AP userland + xnu-8796) on the MediaTek MT6785 architecture, ported from [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet) (Snapdragon 732G).

---

## Device Specifications

| Component | Specification |
|---|---|
| **Device Model** | Xiaomi Redmi Note 10S (`rosemary` / `secret`) |
| **Chipset / SoC** | MediaTek Helio G95 (MT6785 / MT6785V/CD), 12nm FinFET |
| **CPU Architecture** | Octa-core ARMv8.2-A (64-bit):<br>• 2× ARM Cortex-A76 @ 2.05 GHz (Performance)<br>• 6× ARM Cortex-A55 @ 2.00 GHz (Efficiency) |
| **GPU** | ARM Mali-G76 MC4 (4 Execution Engines @ 900 MHz, Bifrost v7 architecture) |
| **Memory (RAM)** | 6 GB / 8 GB LPDDR4X (single contiguous DRAM bank at `0x40000000`–`0x1C0000000`) |
| **Storage** | 64 GB / 128 GB UFS 2.2 (`mediatek,mt8183-ufshci` compatible host at `0x11270000`) |
| **Display Panel** | 6.43" AMOLED, 1080 × 2400 resolution (~409 ppi), 60 Hz<br>Hardware scanout FB: `0x7bd20000`, row stride 4352 bytes ($1088 \times 4$) |
| **Touch Controller** | FocalTech FT5452 (I2C0 at 7-bit slave address `0x38`) / Goodix GT9885 fallback |
| **Power Management** | MediaTek MT6359 (Main PMIC via PWRAP `0x1000d000`) + MT6360 (Sub-PMIC/LDO via I2C5 `0x11016000`) |
| **Keypad / Buttons** | MediaTek AP Keypad (`KPD` at `0x10010000`) + MT6359 `TOPSTATUS` (`0x2a`) |
| **Boot Hierarchy** | Little Kernel (LK / ABL replacement) → ARM Trusted Firmware (BL31) → Rosemary Linux Shim → XNU Kernel → launchd |

---

## Current Status

### ✅ What is Working
- **Full Bootchain**: Fastboot → LK → Custom Linux Shim (`shim-boot-0046n`) → XNU Kernel (`kernel.development.sweet`) → `launchd` → `backboardd` → `SpringBoard`.
- **Display Output**: Native 1080×2400 panel scanout using `SweetFramebuffer` (`sweet-fbcon` at physical `0x7bd20000`, 4352-byte stride). Renders lock screen with clock, date, home grabber, and camera icon.
- **Root Filesystem**: iOS 16 rootfs running read-write on UFS LUN 2 (`userdata` partition) with synthetic mount points and dev nodes.
- **Hardware Volume Down Button**: Key 0 on AP Keypad (`kpd[0x04 / 4]` bit 0, active-low) maps to `sys_sweet_hid_key(2, down)` (`kHIDUsage_Csmr_VolumeDecrement`). Verified 100% functional on device.
- **Kernel Input Injection**: Direct assembly calling convention for `sweet_hid_key` (keys 0–3) and `sweet_hid_touch` (multi-touch events).
- **Automated Boot Unlock**: Post-boot sequence dispatches synthetic wake taps and bottom swipe-up gestures to transition the lock screen.
- **Security & Sandboxing**: SWEET AMFI XML entitlement bypass, permissive sandbox enforcement, and AppleKeyStore unlocked state.

---

### ⚠️ What is In Progress / Partially Working
- **Physical Touchscreen Input**: I2C0 communication, pinmuxing (GPIO 1 IRQ, GPIO 2 Reset), and MT6360 LDO2 (2.8V VTP) power rail configuration are implemented; live digitizer coordinate reporting is under calibration.
- **Volume Up & Power Buttons**: Power button (`PWRKEY`) and Volume Up button (`HOMEKEY`) lines require edge-triggered interrupt / polled latching without holding DFU states during boot.
- **Red Diagnostic Top Banner (`rdar:45025538`)**: UIKit shows a fallback assertion bar on 1080×2400 (360×800 pt) because status bar provider classes only exist natively for official Apple screen resolutions.

---

### ❌ What is Not Working (Future Roadmap)

#### Phase 1: Input & System Polish
- [ ] Physical touchscreen touch interaction (FocalTech FT5452 event decoding and gesture handling).
- [ ] Independent hardware Power button (screen lock/wake) and Volume Up button.
- [ ] Silence the red `rdar:45025538` diagnostic status bar banner via UIKit preferences or visual provider fallback.

#### Phase 2: Graphics Acceleration
- [ ] Hardware 2D/3D GPU acceleration: ARM Mali-G76 MC4 Bifrost driver port.
- [ ] Metal translation layer via `air2nir` (AIR compute/vertex/fragment shaders → NIR intermediate representation → Bifrost ISA).
- [ ] Panfrost / PanVK userland integration for QuartzCore / RenderServer compositing.

#### Phase 3: Hardware Peripherals
- [ ] Battery monitoring & charging status (MT6359 fuel gauge / MT6360 charger driver).
- [ ] Audio playback & recording via MediaTek Audio Front End (AFE).
- [ ] Wi-Fi and Bluetooth subsystems (MT6631 combo chip).
- [ ] Cellular baseband & telephony (MediaTek MT6177 RF transceiver).
- [ ] Camera subsystem (MediaTek Imagiq ISP + camera sensors).

---

## Repository Layout

| Directory / File | Description |
|---|---|
| `upstream-sweet/` | Upstream XNU source tree, patches, and build tools (`mkadt.py`, `mkpayload.py`, `mkbootv2.py`). |
| `upstream-sweet/tools/rosemary_input.c` | Standalone bare-metal input subsystem driver injected into XNU for buttons, touch, and PMIC control. |
| `kernel-rosemary/` | MediaTek Linux 4.19 kernel source tree reference for hardware ground truth. |
| `research/` | Device dumps, bootloader logs, partition maps, decompiled device trees (DTBOs), and keys. |
| `docs/` | Architecture specs, hardware reverse-engineering logs, and port inventory. |

---

## Safety & Flashing Rules

1. **Active Fastboot Slot**: Always flash to slot **A** (`boot_a`). Slot **B** is reserved for Android recovery.
2. **Fastboot Flash**:
   ```bash
   fastboot flash boot_a boot-a-ios-diag.img
   fastboot flash misc misc-bcab-rearm-a.img
   fastboot reboot
   ```
3. **No git commits**: Do not push or commit local working changes until hardware behavior is tested and verified on physical device.
