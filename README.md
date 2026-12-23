# Sailfish Native ARM64 for Android (凤尾鱼)

English | [简体中文](README.zh-CN.md)

**凤尾鱼 (Sailfish Native ARM64)** runs genuine **Sailfish OS 5.2.0.22 (Finlayson)** ARM64 natively inside a standard Android APK — **no Android root required, no QEMU virtualization, no kernel patching, and SELinux remains `Enforcing`**.

By launching the official Sailfish OS ARM64 ELF binaries (Qt 5.6.3, Lipstick Wayland compositor, Silica UI framework, Gecko 115 browser, and core system daemons) directly on the Android ARM64 kernel through a compatible glibc 2.44 userspace and custom Wayland/D-Bus/hardware bridges, this project delivers a fast, authentic Sailfish OS experience on modern ARM64 Android phones.

---

## Key Features

### 1. True Native ARM64 Execution (Unrooted)
- Executes real **Sailfish OS 5.2.0.22 AArch64** ELF binaries directly on the host ARM64 CPU via Termux glibc 2.44 dynamic loader — zero CPU emulation overhead.
- Targets `minSdkVersion=28` / `targetSdkVersion=28` so bundled and user-installed ARM64 Sailfish apps can be executed from the app's private data directory without requiring Android root.
- Runs isolated private D-Bus (user & system/device buses), `dconf`, `timed`, `profiled`, `ambienced`, `ofonod`, `maliit-server`, and `Lipstick`.

### 2. High-FPS Rendering & Adreno / Mali (MediaTek) GPU Acceleration
- **Dual-Driver Hardware GPU Acceleration (Turnip + PanVK) — Including Browser & WebView Hardware WebRender**: Bundles ANGLE (Wayland EGL) alongside **Mesa Turnip** (Qualcomm Adreno `/dev/kgsl-3d0`) and **PanVK-kbase** (MediaTek Dimensity / ARM Mali Bifrost & Valhall `/dev/mali0`, including Dimensity 8100 Mali-G610) with an automatic cached runtime pixel-readback probe (`gpucheck`) and persistent Vulkan shader cache (`MESA_SHADER_CACHE_DIR`). Enables full hardware Vulkan rendering for Lipstick, all native Sailfish/Harbour apps, the `maliit-server` virtual keyboard, AND **Sailfish Browser (`sailfish-browser`) / `Sailfish.WebView` (Gecko 115 Hardware WebRender + WebGL)** via shared ANGLE Wayland EGL display & WebRender GLES 3 share-group routing (`libangle-wayland.so`), falling back cleanly to Mesa `llvmpipe` only on unsupported GPUs.
- **Zero-Copy `AHardwareBuffer` Display & 120 FPS Pipelined Direct Scanout**: Custom `libsfosdisplay.so` (pure Bionic JNI, zero NDK required) allocates linear GPU-sampleable Android `AHardwareBuffer`s bound via `EGL_ANDROID_image_native_buffer` (`glEGLImageTargetTexture2DOES`) and shares their `dma-buf` fds directly with `quick` and Lipstick (`libsfoscomp.so`), completely eliminating Java `ByteBuffer.put` PBO copies and `glTexSubImage2D` uploads on Android's `GLThread` (`THREAD_PRIORITY_DISPLAY`). Combined with stride-aware 4-thread work-stealing dirty-row copies (`DMA_BUF_IOCTL_SYNC`), dedicated binary `AF_UNIX` `SOCK_DGRAM` frame wakeups, `beforeSynchronizing`-pipelined client `wl_surface_frame` callbacks, isolated `ApplicationBackground` grabbing, Wayland `wl_listener` resource-lifecycle protection, adaptive VRR (`1`–`120/144` Hz), consistent real wall-clock animation timing across both GUI & `QSGRenderThread`, and an authentic 3-digit (`1`–`999`) Sailfish FPS overlay — maximizing 120 FPS headroom on Snapdragon 8 Gen 2 and 8 Elite.
- **Authentic Sailfish Visuals**:
  - Full official `sailfish-fonts` stack (`SailSansPro-Light/ExtraLight`, `WenQuanYi Zen Hei` for Simplified Chinese, all 8 `Lohit-*` Indic scripts, `Amiri`, `Umpush`, `DejaVu`, `Liberation`, `NotoEmoji`, `Symbola`) plus automatic discovery of app-bundled icon fonts (such as FontAwesome).
  - Official Sailfish OS default App Grid ordering (Phone, Messages, Browser, Camera, People, Store, Gallery, Settings, …) seeded into `applications.menu` while preserving subsequent user customizations.
  - High-DPI scaling calibrated for modern high-resolution screens.
  - Complete `ambienced` ambience engine with proper alpha inheritance across fullscreen apps and live home covers.
  - Native Lipstick / Silica cutout and rounded-corner adaptation via `/desktop/sailfish/silica/cutouts` and `rounded_corners` dconf keys, plus a dedicated **Display Settings** launcher shortcut (long-press the app icon) with configurable left/right back-gesture interception that **routes intercepted back swipes directly to Lipstick's Home Covers card switcher (`goToSwitcher`)**.

### 3. App Ecosystem, Stores & Local RPM Support
- **Jolla Account & Full `aarch64` Jolla Store Catalog**: Supports registering and signing in with a Jolla account, browsing the complete `aarch64` Jolla Store catalog (featured banners, New Apps, Top Apps such as File Browser, MeeCast, CodeReader, etc.), and downloading/installing compiled `aarch64` & `noarch` apps directly. SSU board-mapping maps the real Android host model (`etc/hw-release` & `prettyModel`, preserved in Settings → About product) to Sailfish's recognized `aarch64` model `ginkgo` while keeping early `.init_array` `/var/cache/ssu/` & `/etc/unique-id` redirection in `libsfosfs.so` and immediate `store` index refresh on `RepoSetData("refresh-now")`.
- **Built-in Sailfish Club Repository**: Pre-integrated **Sailfish Club Repo (`harbour-sailfishclub-repo`)** alongside core native Sailfish apps (Settings, Sailfish Browser / Gecko 115 with mobile/desktop UA toggle and FFmpeg 5.1 H.264/AAC HTML5 video support, Gallery, Camera, Clock, People/Contacts, Phone/Messages UI, MeeCalc, Tutorial, Silica Component Gallery).
- **Unified RPM `Requires` & `Recommends` Resolution, Streaming Large-RPM (>256 MB) Unpack & `/opt` Support**: Built-in `rpm` / `rpmdec` (supporting direct file-offset streaming up to **2 GiB RPM / 4 GiB CPIO** via background pipe extraction without loading large RPMs or CPIOs into RAM or duplicating multi-GB temp files) and PackageKit stack unify transitive RPM `Requires` (Tag `1049`) and `Recommends` (Tag `5046` / `<rpm:recommends>`, e.g., automatically pulling Moyu IME's 146 MiB Pinyin & English Rime data packs) across **Jolla Store (`InstallPackages`)**, **in-Sailfish local `.rpm` installs (`InstallFiles` via Sailfish Club / FileManager / `pkcon install-local` / `zypper`)**, and the **Android launcher "Local Software → Install Local RPM"** shortcut — including full `/opt/` extraction, fast subtree-symlink binding, and POSIX/Qt/virtual-rootfs `/opt/` redirection (verified on 405 MiB / 1.01 GiB `saildroid-runtime`). Dependencies are resolved across `apps`, `jolla`, all enabled custom community repos, and `store`, then shared in `_shared-libs` (`pkgs.tsv`) across restarts without duplicate downloads. Also bundles official Sailfish 5.2 **Python 3.11 + `pyotherside` + `python3-dbus` + `python3-gobject` + GLib typelibs** with automatic D-Bus service activation (supporting WunderFTP, Quick Share, Moyu Rime, etc.), plus seamless in-app `Qt.openUrlExternally()` / `xdg-open` handoff to Sailfish Browser and `invoker` cross-app launching.
- **Localization, Third-Party IMEs, WebView & Harbour C++ Apps**: Full Simplified Chinese system translations, POSIX path redirection (`libsfosfs.so`, including `SailfishApp::pathTo()` `<cache>/share/` remapping and `statx`), automatic Harbour `/usr/share/<app>/lib` private `.so` binding (e.g., Organic Maps), hardware-accelerated Gecko 115 WebRender for Sailfish Browser and third-party `Sailfish.WebView` apps (e.g., Email, Scaler), and relative/absolute `file:///usr/` QML import relocation enabling third-party keyboards (e.g., Moyu IME, Souniao Chinese IME). No longer requires an Android lockscreen password/PIN to launch.

### 4. Built-in SSH, Developer Tools & Virtual Sailfish Rootfs
- **Login-Free Developer Mode**: Open **Settings → System → Developer tools** without needing a Jolla account to toggle Developer Mode, SSH remote access, and the official Silica FPS overlay.
- **Built-in Dropbear SSH Server**: Static ARM64 Dropbear SSH server (`sfos-sshd`, default port `2222`) with customizable port directly inside Developer Tools and live Android WLAN IP / USB address reporting.
- **Virtual `/` Rootfs, Sailfish CLI Tools & Internal `root` / `devel-su`**: Ships an official Sailfish 5.2 dynamic `busybox` shell environment (`sfos-sh`, `sfos-su`, `libsfosroot.so`) plus common Sailfish CLI tools (`ssu`, `pkcon`/`pk`, `zypper`, `systemctl`, `mcetool`, `timedclient-qt5`, `dbus-send`, `curl`, `wget`, `dconf`, `rpm`, `sailfish-qml`, `journalctl`) presenting a complete virtual Sailfish `/` hierarchy (`/bin`, `/etc`, `/usr`, `/home/defaultuser`, `/root`, `/opt`, `/var`, `/tmp`, `/sdcard`). Supports both `defaultuser` + `devel-su`/`su` escalation and direct `root@` SSH login inside the Sailfish sandbox.

### 5. Android Hardware & System Bridges
- **Networking**: `HostNetwork` monitors Android Wi-Fi/cellular/VPN state for ConnMan, forwards DNS resolution through Android's active network, and uses Android's trusted CA certificates for TLS validation.
- **Audio & System Sounds**: Private PulseAudio FIFO bridge streaming 48 kHz stereo PCM16 directly to Android `AudioTrack`, bundled with official Sailfish OS 5.2 default ringtones (`jolla-ringtones`), ambient UI sounds (`jolla-ambient`), and freedesktop sound themes.
- **Universal Camera, Torch, Gallery & Documents Indexing**: Preemptive Android Camera2 bridge supporting front/rear preview, tap-to-focus, flash/torch (`FlashTorch`), JPEG capture, and up to 720p H.264/AAC recording into APK-private storage for both `jolla-camera` and third-party Sailfish/Harbour apps (such as **CodeReader** and **SailAuth**), complete with `QMediaVideoProbeControl`, `QCameraViewfinderSettingsControl` (v1 & v2), `QCameraFlashControl`, and automatic pixel-format negotiation (`YUV420P`/`NV21`/`NV12`/`Y8`/`RGB32`); plus on-demand D-Bus-activated TinySPARQL 3.0 indexer (`pictures`) serving both Gallery (`tracker:Pictures` / `tracker:Video`) and Documents (`tracker:Documents` across `Documents/`, `Downloads/`, and `Downloads/QuickShare/`), and Android `MediaPlayer` video playback.
- **Native Android Bluetooth / BLE / GATT / RFCOMM Bridge & Power**: `HostBluetooth` bridges Android's native `BluetoothLeAdvertiser`, `BluetoothGattServer`, `BluetoothLeScanner`, `BluetoothDevice.connectGatt`, and Classic RFCOMM sockets (`SCM_RIGHTS` fd passing) into Sailfish's `org.bluez` D-Bus hierarchy (supporting Quick Share BLE advertising/GATT/RFCOMM and paired device display), while MCE synchronizes Android battery level/charging/power-save state and screen brightness.
- **Native Android GPS & GeoClue 1 Location Bridge**: `HostLocation` bridges Android `LocationManager` (`GPS_PROVIDER`, `FUSED_PROVIDER`, `NETWORK_PROVIDER`) on demand into Sailfish OS's `org.freedesktop.Geoclue.Master` D-Bus service (`geoclue.h` + official `libqtposition_geoclue.so` + `/net/connman/technology/gps` + `/etc/location/location.conf`), delivering live position, accuracy, heading, and speed fixes to Organic Maps and QtPositioning apps while automatically stopping tracking when idle.

---

## Architecture Overview

| Layer | Location | Key Components |
| --- | --- | --- |
| **Android Host App** | `android/native-probe/quick/java/` | `QuickActivity`, `QuickRuntime`, `DesktopFiles`, `HostNetwork`, `HostBluetooth`, `HostLocation`, `HostCamera`, `HostVideos`, `DisplaySettingsActivity` |
| **Native Bridge & Compositor** | `android/native-probe/quick/*.cpp`, `*.c` | `quick` (session supervisor & Wayland compositor), `libsfosdisplay.so` (Bionic `AHardwareBuffer` zero-copy display JNI), `libsfoscomp.so`, `libsfosshm.so`, `libsfosdata.so`, `libsfosfs.so`, `libsfosroot.so`, `libsfoscamera.so`, `libsfoscontacts.so`, `sfos-sshd`, `sfos-sh`, `sfos-su`, `sfos-cli`, `python3wrap`, `rpm`, `rpmdec`, `invoker`, `xdg-open` |
| **Sailfish OS Userspace** | Prepared from Sailfish OS 5.2.0.22 ARM64 | Termux glibc 2.44, Qt 5.6.3, Python 3.11 + PyOtherSide, Lipstick, Silica, Gecko 115, ANGLE + Turnip / PanVK Vulkan / Mesa llvmpipe, official Sailfish apps & fonts |
| **APK Builder** | `android/build-probe.py`, `android/native_payload.py` | Direct `javac` + `d8` + `aapt2` + `zipalign` (16 KiB aligned) + `apksigner` pipeline (no Gradle or NDK required) |

---

## Build Guide

### Prerequisites

1. **Android Packaging Tools** (Windows or Linux):
   - **Python 3.9+**
   - **JDK 17+** (`javac`, `java`, `keytool`)
   - **Android SDK** with **Platform 36** (`platforms/android-36/android.jar`) and **Build Tools 36.0.0** (`build-tools/36.0.0`)
   - **ADB** (`platform-tools`) for installing on a phone
   - No Gradle or Android NDK is needed.

2. **Native Kit Preparation & ARM64 Cross-Compilation** (Linux x86_64/ARM64 or WSL):
   - Python packages: `pip install rpmfile zstandard pyelftools Pillow` (`Pillow >= 9.1`)
   - Cross-compiler: `aarch64-linux-gnu-gcc` & `aarch64-linux-gnu-g++` (or `clang` / `zig cc` targeting `aarch64-linux-gnu`) + `binutils`
   - `qemu-user` (`qemu-aarch64`) when compiling on x86_64 hosts (used only at build time to run the matching Qt 5.6.3 `moc`)
   - Base Sailfish OS 5.2.0.22 ARM64 image archive (`sailfishos-vince-release-5.2.0.22-devel-20261030.zip`)

### Full Build From Scratch

Run from the repository root:

```bash
# 1. Prepare Qt 5.6.3 headers, tools, and base ARM64 libraries
python3 android/native-probe/quick/prepare.py \
  /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip \
  android/.probe-build/desktop

# 2. Assemble the full Sailfish 5.2 desktop session & system assets
python3 android/native-probe/quick/session-kit.py --desktop \
  /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip \
  android/.probe-build/desktop

# 3. (Optional, recommended for Adreno GPUs) Add ANGLE + Mesa Turnip Vulkan GPU kit
python3 android/native-probe/quick/gpu-kit.py android/.probe-build/desktop

# 4. Cross-compile native ARM64 C/C++ binaries and libraries
bash android/native-probe/quick/build.sh android/.probe-build/desktop

# 5. Package & sign the Release APK
export ANDROID_HOME=/path/to/Android/Sdk
python3 android/build-probe.py --quick android/.probe-build/desktop --release
```

> **Windows PowerShell quick repack** (when the prepared native kit directory, e.g. `android/.probe-build/desk-26`, is already present):
>
> ```powershell
> $env:ANDROID_HOME = "C:\Users\<user>\AppData\Local\Android\Sdk"
> python android/build-probe.py --quick android/.probe-build/desk-26 --release
> ```

### APK Naming Convention & Signing Options

`android/build-probe.py` automatically reads `android:versionName` from [`android/native-probe/quick/AndroidManifest.xml`](android/native-probe/quick/AndroidManifest.xml) and outputs signed, 16 KiB-aligned APKs into `android/.probe-build/` using a unified naming format:

| Build Mode | Command Flag | Output Filename Format | Example (`0.9.3`) |
| --- | --- | --- | --- |
| **Release** | `--release` | `凤尾鱼_<version>_release.apk` | `凤尾鱼_0.9.3_release.apk` |
| **Debug** | *(default)* | `凤尾鱼_<version>_debug.apk` | `凤尾鱼_0.9.3_debug.apk` |

- `--release` compiles Java with `-g:none`, runs D8 with `--release`, and sets `android:debuggable="false"`.
- Custom signing keystore is supported via `--keystore <path> --ks-pass <pass> --ks-alias <alias>`. Without `--keystore`, the script reuses `android/.probe-build/debug.jks` so incremental upgrades can install in place with `adb install -r`.

### Install & Launch

```bash
adb install -r android/.probe-build/凤尾鱼_0.9.3_release.apk
adb shell am start -W -n org.sailfishos.nativedesktop/org.sailfishos.nativequick.QuickActivity
adb logcat -s SailfishQuick
```

---

## Usage Tips

### Display & Cutout Settings
- Long-press the **凤尾鱼** icon on your Android home screen and open **Display Settings** (`显示设置`) to toggle fullscreen mode, configure left/right edge back-gesture interception ratio graphically (default middle 80%), or independently avoid the top status bar/camera cutout and bottom navigation bar.
- Swipe inward from the side edges for Sailfish gestures; use Android **Home** to background the session cleanly, and **Back** to access the exit prompt.

### Developer Mode & SSH Access
1. Inside Sailfish OS, open **Settings → System → Developer tools** (`设置 → 系统 → 开发者工具`).
2. Enable **Developer mode** and **Remote connection** (no Jolla account required), set a password, and optionally edit the SSH port (default `2222`).
3. Connect from your PC using the WLAN IP shown on the same page:

```bash
# Standard Sailfish user (with devel-su / su escalation)
ssh -p 2222 defaultuser@<PHONE_WLAN_IP>

# Direct virtual root login inside the Sailfish sandbox
ssh -p 2222 root@<PHONE_WLAN_IP>
```

> **Note:** `root` and `devel-su` provide full root permissions inside the virtual Sailfish OS `/` environment (`uid=0` inside the sandbox) for system customization, package management, and debugging. They do **not** root your Android phone or bypass Android kernel/SELinux protections.

---

## Related Documentation

- Detailed native desktop technical notes & device tests: [`android/native-probe/quick/README.md`](android/native-probe/quick/README.md)
- Service inventory & implementation status: [`android/native-probe/quick/SERVICES.md`](android/native-probe/quick/SERVICES.md)
- Native ARM64 architecture plan & benchmark history: [`android/NATIVE-0.6.md`](android/NATIVE-0.6.md)
- Legacy ARM64 QEMU VM mode & VirGL notes: [`android/README.md`](android/README.md)
- Legacy x86 LiveCD graphics notes: [`GRAPHICS.md`](GRAPHICS.md)

---

## Requirements & Disclaimers

- **Device Requirements**: ARM64 Android phone, Android 9.0+ (`API 28+`, tested primarily on Android 14–15), OpenGL ES 3.0+. Turnip Vulkan acceleration is automatically enabled on compatible Adreno GPUs; other ARM64 devices automatically run with Mesa `llvmpipe`.
- **Telephony**: Native Android cellular modem, voice calls, SMS, and emergency calls are **not** bridged. Always use the Android Phone app for calls and emergency services.
- **Licensing & Redistribution**: Do **not** commit compiled `.apk` files, private signing keystores, or proprietary Sailfish OS system images/RPM archives to public repositories. Review upstream licenses (Sailfish OS / Jolla, Termux glibc, Mesa Turnip, ANGLE, Dropbear, BusyBox, and bundled fonts) before distributing binaries.
