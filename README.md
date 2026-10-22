# ios16-rosemary

**Apple iOS 16 (XNU + iPhone Userland) Port for Xiaomi Redmi Note 10S (`rosemary` / `secret`, MediaTek Helio G95 / MT6785).**

This repository contains the standalone bootchain, custom device tree (ADT) generator, peripheral input driver, kernel patches, and build pipeline for running iOS 16 (iPhone X / D22AP userland with xnu-8796) on the MediaTek MT6785 platform.

---

## Device Specifications

| Component | Specification |
|---|---|
| **Device Model** | Xiaomi Redmi Note 10S (`rosemary` / `secret`) |
| **Chipset / SoC** | MediaTek Helio G95 (MT6785 / MT6785V/CD), 12nm FinFET |
| **CPU Architecture** | Octa-core ARMv8.2-A (64-bit):<br>• 2× ARM Cortex-A76 @ 2.05 GHz (Performance)<br>• 6× ARM Cortex-A55 @ 2.00 GHz (Efficiency) |
| **Memory (RAM)** | 6 GB / 8 GB LPDDR4X (mapped at `0x40000000`–`0x1C0000000`) |
| **Storage** | 64 GB / 128 GB UFS 2.2 (`mediatek,mt8183-ufshci` compatible host at `0x11270000`) |
| **Display Panel** | 6.43" AMOLED, 1080 × 2400 resolution (~409 ppi), 60 Hz<br>Hardware scanout FB: `0x7bd20000`, row stride 4352 bytes ($1088 \times 4$) |
| **Touch Controller** | FocalTech FT5452 (I2C0 at 7-bit slave address `0x38`) / Goodix GT9885 fallback |
| **Power Management** | MediaTek MT6359 (Main PMIC via PWRAP `0x1000d000`) + MT6360 (Sub-PMIC/LDO via I2C5 `0x11016000`) |
| **Keypad / Buttons** | MediaTek AP Keypad (`KPD` at `0x10010000`) + MT6359 lines |
| **Boot Hierarchy** | Little Kernel (LK / ABL replacement) → ARM Trusted Firmware (BL31) → Rosemary Linux Shim → XNU Kernel → launchd |

---

## Current Status

### ✅ What is Working
- **Full Bootchain**: Fastboot → LK → Custom Linux Shim → XNU Kernel (`kernel.development.sweet`) → `launchd` → `backboardd` → `SpringBoard`.
- **Display Output**: Native 1080×2400 scanout via `SweetFramebuffer` (`sweet-fbcon` at physical `0x7bd20000`, 4352-byte stride). Renders the iOS 16 Lock Screen (clock, date, grabber, camera button).
- **Root Filesystem**: iOS 16 rootfs running read-write on UFS LUN 2 (`userdata` partition) with synthetic mount points and dev nodes.
- **Hardware Volume Down Button**: Key 0 on AP Keypad (`KP_MEM1` bit 0, active-low) maps to `sys_sweet_hid_key(2, down)` (`kHIDUsage_Csmr_VolumeDecrement`). Verified 100% functional on device.
- **Kernel Input Injection**: Direct assembly calling convention for `sweet_hid_key` (keys 0–3) and `sweet_hid_touch` (multi-touch events).
- **Automated Boot Unlock**: Post-boot sequence dispatches synthetic wake taps and bottom swipe-up gestures to transition the lock screen.
- **Security & Sandboxing**: SWEET AMFI XML entitlement bypass, permissive sandbox enforcement, and AppleKeyStore unlocked state.

---

### ⚠️ In Progress / Known Issues
- **Physical Touchscreen Input**: I2C0 communication, pinmuxing (GPIO 1 IRQ, GPIO 2 Reset), and MT6360 LDO2 (2.8V VTP) power rail configuration are implemented; live digitizer coordinate decoding is under calibration.
- **Volume Up & Power Buttons**: Event reporting and edge latching need isolation so boot reset/DFU holds are not triggered.
- **Red Diagnostic Top Banner (`rdar:45025538`)**: UIKit shows a fallback assertion bar on 1080×2400 (360×800 pt) because status bar provider classes only exist natively for official Apple screen resolutions.

---

## Repository Structure

```
├── .github/workflows/
│   └── xnu.yml              # GitHub Actions CI workflow to build XNU kernel
├── build.sh                 # Single-command build script (driver + ADT + payload + shim + boot.img)
├── flash.sh                 # Fastboot flash script (boot_a + misc + reboot)
├── dtb/
│   └── rosemary.dtb         # Helio G95 / MT6785 device tree blob
├── keys/
│   └── avb-test.pem         # AVB test signing key
├── misc/
│   └── misc-bcab-rearm-a.img# BCAB re-arm partition payload
├── shim/                    # ABL/LK stage bootloader shim
│   ├── build.sh             # Shim compile script
│   ├── loader.c             # iBoot-style payload unpacker and XNU loader
│   ├── ufs.c                # Early UFS host controller driver
│   └── board/rosemary.h     # Rosemary physical MMIO mapping table
├── tools/                   # Build and packaging utilities
│   ├── rosemary_input.c     # Standalone bare-metal input driver (buttons, touch, power)
│   ├── rosemary_input.ld    # Linker script for driver injection
│   ├── mkadt.py             # Apple Device Tree (ADT) synthesizer
│   ├── mkboard.py           # Board memory and controller definitions
│   ├── mkpayload.py         # Kernel payload assembler
│   ├── mkbootv2.py          # Android boot image (header v2) packager
│   ├── avbtool.py           # Android Verified Boot footer tool
│   └── mkiosroot_macos.py   # IPSW extractor and iOS root filesystem builder
└── xnu/
    ├── build_xnu_local.sh   # Local XNU build helper for macOS
    ├── out-ab2/             # Precompiled XNU kernel binary
    └── patches/             # Applied kernel patches
```

---

## Complete Step-by-Step Build & Installation Guide

This guide provides the complete, end-to-end instructions for building every component of the iOS 16 stack for the Redmi Note 10S (`rosemary`), following the DiPa Studio bring-up methodology.

---

### Step 1: Prerequisites & Host Environment

You can build the userland and boot images on either **macOS** or **Linux (Ubuntu/Debian)**. The XNU kernel can be compiled locally on macOS or built automatically using GitHub Actions.

#### Host Packages (macOS)
```bash
brew install llvm lld python3 android-platform-tools
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
```

#### Host Packages (Linux - Ubuntu 20.04 / 22.04 / 24.04)
```bash
sudo apt update
sudo apt install -y build-essential clang lld llvm gcc-aarch64-linux-gnu \
    python3 python3-pip rsync git apfs-fuse hfsprogs p7zip-full android-tools-fastboot
```

#### Required Firmware & Source Files
1. **Apple Official Restore IPSW**:
   - Device: iPhone X (Global/GSM - `iPhone10,3` / `iPhone10,6`)
   - iOS Version: **16.7.16** (Build `20H392`)
   - Download Link: [Apple CDN iPhone10,3_16.7.16_20H392_Restore.ipsw](https://updates.cdn-apple.com/2024FallFCS/fullrestores/062-81109/B765AE50-7170-4E82-9BEA-83B46DCD5F6D/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw)
2. **This Repository**:
   ```bash
   git clone git@github.com:kprabhat248/ios16-rosemary.git
   cd ios16-rosemary
   ```

---

### Step 2: Building the Patched XNU Kernel

The XNU kernel (`xnu-8796.141.3` / macOS 13.5 era) requires 81 custom patches to run on standard ARMv8.2-A non-PAC hardware, bypass AMFI code signing, enable permissive sandboxing, register the MT6785 UFS 2.2 storage controller, and drive the native 1080×2400 display scanout.

#### Option A: GitHub Actions CI Runner (Easiest & Recommended)
The repository includes a ready-to-run GitHub Actions workflow in [`.github/workflows/xnu.yml`](.github/workflows/xnu.yml).

1. **Enable GitHub Actions**:
   - Go to your repository on GitHub.
   - Click **Settings** → **Actions** → **General** → Select **Allow all actions and reusable workflows** → Click **Save**.
2. **Trigger the Workflow**:
   - Click the **Actions** tab at the top of your repository.
   - In the left sidebar, click **XNU Kernel Build**.
   - Click the **Run workflow** dropdown on the right, select branch `main`, and click **Run workflow**.
   *(Note: The workflow will also trigger automatically on any commit that touches `xnu/patches/`)*.
3. **What the Runner Executes**:
   - Allocates a `macos-14` (Apple Silicon M1) virtual machine.
   - Configures `Xcode_15.4.app`.
   - Clones Apple's Darwin XNU source tree via `blacktop/darwin-xnu-build` (`xnu-8796.141.3`).
   - Installs the Apple Kernel Debug Kit (`KDK_13.5_22G74.kdk`).
   - Sequentially applies the 81 patches from `xnu/patches/`.
   - Compiles the Mach-O kernel binary: `kernel.development.sweet`.
   - Strips unneeded debug symbols and uploads the build artifact.
4. **Deploy the Built Kernel**:
   - Once the job finishes (typically 4–6 minutes), click into the workflow run.
   - Under **Artifacts**, download `xnu-kernel.zip`.
   - Extract the ZIP file and copy `kernel.development.sweet` into `xnu/out-ab2/`:
     ```bash
     mkdir -p xnu/out-ab2
     cp /path/to/downloaded/kernel.development.sweet xnu/out-ab2/kernel.development.sweet
     ```

#### Option B: Local Compilation on macOS
If you have a Mac running macOS Ventura or Sonoma with Xcode 15 and the Kernel Debug Kit:
```bash
sudo xcode-select -s /Applications/Xcode_15.4.app
./xnu/build_xnu_local.sh
```
The script will build the kernel and automatically output `xnu/out-ab2/kernel.development.sweet`.

---

### Step 3: Preparing the iOS 16 Root Filesystem (`userdata`)

The iOS userland components (`launchd`, `SpringBoard`, `backboardd`, system libraries, and dyld shared cache) are extracted from the iPhone X IPSW and packaged into an HFS+ filesystem image for the device's `userdata` partition.

#### Method A: Generating Rootfs on macOS
Use the automated builder script [`tools/mkiosroot_macos.py`](tools/mkiosroot_macos.py):
```bash
sudo python3 tools/mkiosroot_macos.py \
    /path/to/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw \
    out/ios-root-rosemary.img 16
```
This script:
1. Reads `BuildManifest.plist` from the IPSW to locate the OS root DMG, `Cryptex1,SystemOS.dmg`, and `Cryptex1,AppOS.dmg`.
2. Creates a 16 GB raw disk formatted as Case-sensitive Journaled HFS+ (`iOSRoot`).
3. Attaches and copies the OS root filesystem via `rsync -aH --numeric-ids`.
4. Merges the SystemOS and AppOS cryptexes into `/private/preboot/Cryptexes/`.
5. Hard-links the dyld shared cache to `/System/Library/Caches/com.apple.dyld/` for ignition level 1 early linking.
6. Initializes `/private/var/db/diagnostics` migration markers and the AppleKeyStore plain-plist keybag (`/private/var/keybags/systembag.kb`).

#### Method B: Generating Rootfs on Linux
If you are on Ubuntu or Debian, use [`tools/mkiosroot.sh`](tools/mkiosroot.sh):
1. Extract the DMGs from the IPSW:
   ```bash
   mkdir -p /tmp/ipsw_extract
   7z x /path/to/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw -o/tmp/ipsw_extract
   ```
2. Locate the DMGs:
   - OS Root DMG: The largest `.dmg` file in the root of `/tmp/ipsw_extract` (typically ~5.5 GB).
   - SystemOS DMG: `/tmp/ipsw_extract/Cryptexes/OS/Cryptex1,SystemOS.dmg`
   - AppOS DMG: `/tmp/ipsw_extract/Cryptexes/App/Cryptex1,AppOS.dmg`
3. Run the packaging script:
   ```bash
   sudo ./tools/mkiosroot.sh \
       /tmp/ipsw_extract/<largest_os>.dmg \
       /tmp/ipsw_extract/Cryptexes/OS/Cryptex1,SystemOS.dmg \
       /tmp/ipsw_extract/Cryptexes/App/Cryptex1,AppOS.dmg \
       out/ios-root-rosemary.img 16G
   ```

---

### Step 4: Compiling the Bootloader Shim & Boot Image

With `xnu/out-ab2/kernel.development.sweet` in place, compile the entire bootchain in a single step:

```bash
./build.sh
```

#### Detailed Breakdown of the Build Steps:
1. **Bare-Metal Input Driver**:
   Compiles `tools/rosemary_input.c` as a freestanding AArch64 binary using `-ffixed-x18` (preserving Apple's thread pointer register):
   ```bash
   clang -target aarch64-none-elf -march=armv8.2-a -ffixed-x18 -fno-stack-protector -fno-common -fPIC -O2 -c tools/rosemary_input.c -o out/rosemary_input.o
   ld.lld -T tools/rosemary_input.ld out/rosemary_input.o -o out/rosemary_input.elf
   llvm-objcopy -O binary out/rosemary_input.elf out/rosemary_input.bin
   ```
2. **Device Tree (ADT) Synthesis**:
   Synthesizes the Apple Device Tree targeting Rosemary hardware (MT6785 GICv3 interrupt controller, native 1080×2400 panel scanout at `0x7bd20000`, 4352-byte stride):
   ```bash
   python3 tools/mkadt.py --board rosemary --native out/rosemary-ios.adt
   ```
3. **Kernel Payload Assembly**:
   Packs the XNU kernel Mach-O, custom ADT, and input driver injection into a single Mach-O payload:
   ```bash
   python3 tools/mkpayload.py \
       --board rosemary \
       --kernel xnu/out-ab2/kernel.development.sweet \
       --adt out/rosemary-ios.adt \
       --inject _sweet_keys_init=out/rosemary_input.bin \
       --cmdline "sweetfb_native=1 serial=3 -v keepsyms=1 wdt=-1 rd=ufsroot0" \
       out/payload-rosemary-ios.bin
   ```
4. **Bootloader Shim**:
   Compiles the early LK/ABL Linux shim loader in `shim/` that switches CPU modes, clears cache lines, configures MMU page tables, and jumps into the XNU payload.
5. **Android Boot Image Packaging**:
   Combines the shim kernel, payload ramdisk, and `dtb/rosemary.dtb` into an Android header version 2 boot image (`out/boot-unsigned.img`).
6. **AVB 2.0 Cryptographic Signing**:
   Signs the image with the AVB test key into `out/boot-rosemary.img`:
   ```bash
   python3 tools/avbtool.py add_hash_footer \
       --image out/boot-unsigned.img \
       --partition_name boot \
       --partition_size 67108864 \
       --key keys/avb-test.pem \
       --algorithm SHA256_RSA2048 \
       --output out/boot-rosemary.img
   ```

---

### Step 5: Device Backup & Fastboot Preparation

> [!IMPORTANT]
> Always create a backup of your device-specific calibration partitions before modifying partitions.

#### 1. Backup Calibration Partitions
MediaTek Helio G95 stores unique radio calibration, IMEI, Wi-Fi MAC addresses, and baseband configurations in partitions that cannot be recovered from generic factory images. Back up the following partitions using SP Flash Tool or custom recovery (TWRP/OrangeFox):
- `nvram`
- `nvdata`
- `proinfo`
- `protect1` & `protect2`
- `persist`

#### 2. Boot into Fastboot Mode
1. Power off the Redmi Note 10S.
2. Hold **Volume Down + Power** until the orange **FASTBOOT** bunny/logo appears.
3. Connect the phone to your host machine via a USB-C cable.
4. Verify the fastboot connection:
   ```bash
   fastboot devices
   ```

---

### Step 6: Flashing & Booting iOS 16

#### 1. Set Active Slot to A
To protect your existing Android installation, **always keep Slot B untouched as a recovery fallback**:
```bash
fastboot --set-active=a
```

#### 2. Flash the iOS Rootfs Image
Flash the prepared 16 GB rootfs image to the device's internal storage (`userdata` partition on UFS LUN 2):
```bash
fastboot flash userdata out/ios-root-rosemary.img
```
*(Fastboot will automatically split and send the image in sparse chunks).*

#### 3. Flash the Boot Image & Re-Arm Slot A
Run the included flashing helper:
```bash
./flash.sh
```
Or execute the fastboot commands manually:
```bash
fastboot flash boot_a out/boot-rosemary.img
fastboot flash misc misc/misc-bcab-rearm-a.img
fastboot reboot
```

---

### Step 7: Boot Sequence & Lock Screen Verification

Once `fastboot reboot` is issued, the boot progression occurs as follows:

| Timeline | Phase | Visual State | Description |
|---|---|---|---|
| **0s – 3s** | Little Kernel (LK) | Redmi splash screen | MediaTek bootloader initializes DRAM and verifies AVB header. |
| **3s – 5s** | Rosemary Shim | Screen blinks dark | Shim loader unpacks XNU kernel, ADT, and input driver into RAM. |
| **5s – 12s** | XNU Kernel Init | Bright Apple Logo | `SweetFramebuffer` initializes scanout buffer at physical `0x7bd20000`. Kernel mounts root filesystem (`rd=ufsroot0`) from UFS LUN 2. |
| **12s – 20s** | Userland Launch | Apple Logo | `launchd` (PID 1) spawns `backboardd`, `SpringBoard`, and system daemons. |
| **20s – 30s** | Lock Screen | **iOS 16 Lock Screen** | Display transitions to the full iOS 16 Lock Screen with clock, date, camera icon, and home grabber. |

#### Hardware Interaction on Device:
- **Volume Down Button**: Pressing the physical Volume Down button (`KP_MEM1` bit 0) sends hardware HID events (`kHIDUsage_Csmr_VolumeDecrement`) directly to iOS `backboardd`.
- **Automated Wake & Unlock**: The input driver dispatches synthetic wake taps and swipe gestures to transition SpringBoard.

---

### Step 8: Reverting Back to Android

If you ever wish to return to your stock or custom Android ROM:
1. Put the phone into Fastboot mode (Hold Volume Down + Power).
2. Switch back to Slot B:
   ```bash
   fastboot --set-active=b
   fastboot reboot
   ```
3. To restore Slot A back to Android, flash your stock ROM's `boot.img` and format `userdata`:
   ```bash
   fastboot flash boot_a stock_boot.img
   fastboot erase userdata
   fastboot reboot
   ```

