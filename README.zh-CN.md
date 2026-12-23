# 凤尾鱼（Sailfish Native ARM64 for Android）

[English](README.md) | 简体中文

**凤尾鱼** 是一款能在**未 Root 的 ARM64 Android 手机**上以单个 APK 原生运行正版 **Sailfish OS 5.2.0.22（Finlayson）** 桌面系统的项目——**无需 Android Root、无需 QEMU 虚拟机、无需刷机或修改内核，全程保持 SELinux `Enforcing`**。

项目通过兼容层与 Termux glibc 2.44 运行时，在 Android 宿主 ARM64 内核上直接执行官方 Sailfish OS ARM64 ELF 二进制文件（Qt 5.6.3、Lipstick Wayland 合成器、Silica UI 框架、Gecko 115 浏览器及核心系统守护进程），并自研高帧率合成桥接与 Android 硬件适配层，在现代安卓旗舰与主流 ARM64 机型上提供原汁原味且流畅的旗鱼系统体验。

---

## 核心功能与特性

### 1. 免 Root 原生 ARM64 直接运行（无虚拟机）
- 直接在手机 ARM64 CPU 上执行官方 **Sailfish OS 5.2.0.22 AArch64** 原生二进制文件，彻底摆脱 QEMU TCG 指令翻译开销。
- APK 锁定 `minSdkVersion=28` / `targetSdkVersion=28`，支持在普通应用权限下直接加载运行内置与后续安装的 ARM64 旗鱼程序，无需解锁 Bootloader 或获取手机 Root 权限。
- 私有隔离运行完整的旗鱼基础服务栈：用户/设备双 D-Bus 总线、`dconf`、`timed`（时钟/闹钟）、`profiled`（情景模式）、`ambienced`（氛围引擎）、`ofonod`、`maliit-server`（原生键盘）以及原版 `Lipstick` 桌面合成器。

### 2. Adreno & Mali（天玑/MTK）GPU 硬件加速与 120 FPS 全屏直出合成
- **Turnip + PanVK 双驱动 Vulkan 硬件加速（含浏览器与 WebView 硬件 WebRender）与持久化着色器缓存**：内置 ANGLE（Wayland EGL）+ **Mesa Turnip（高通 Adreno `/dev/kgsl-3d0`）** + **PanVK-kbase（联发科天玑 / ARM Mali Bifrost & Valhall `/dev/mali0`，覆盖天玑 8100 Mali-G610 等主流 Mali GPU）**双 Vulkan 驱动；启动时按设备自动探测并通过带缓存的 `gpucheck` 像素回读自检，通过 `libangle-wayland.so` 共享 Wayland EGLDisplay 与 WebRender GLES 3 共享组路由，在支持机型上为 Lipstick 合成器、全部原生旗鱼/Harbour 应用、`maliit-server` 虚拟键盘以及 **旗鱼浏览器（`sailfish-browser`）和 `Sailfish.WebView`（Gecko 115 硬件 WebRender + WebGL）**全面开启 GPU 硬件加速（搭配持久化 `MESA_SHADER_CACHE_DIR` 消除首次滑动着色器卡顿）；仅在不支持 Vulkan 的芯片上无缝回退至 Mesa `llvmpipe`。
- **零拷贝 `AHardwareBuffer` 显示与流水线化 120 FPS 全屏直出**：自研纯 Bionic JNI 显示库 `libsfosdisplay.so`（无需 NDK），在 Android 端分配线性 `AHardwareBuffer` 并通过 `EGL_ANDROID_image_native_buffer`（`glEGLImageTargetTexture2DOES`）直接绑定为 GLES3 纹理，经 `SCM_RIGHTS` 将 `dma-buf` fd 共享给 `quick` 与 Lipstick（`libsfoscomp.so`），彻底省去 Android `GLThread`（`THREAD_PRIORITY_DISPLAY`）的单线程 Java `ByteBuffer.put` 与 `glTexSubImage2D` 上传开销；结合支持 stride 对齐的 4 线程工作窃取脏行拷贝（`DMA_BUF_IOCTL_SYNC`）、独立二进制 `AF_UNIX` `SOCK_DGRAM` 帧唤醒通道、`beforeSynchronizing` 并行流水线客户端帧回调、独立 `ApplicationBackground` 抓图、Wayland `wl_listener` 资源生命周期防护、自适应动态刷新率（`1`–`120/144` Hz）、双线程真实时钟动画驱动与 3 位数帧率浮窗，显著提升骁龙 8 Gen 2 与 8 Elite 的应用内满帧表现。
- **原版旗鱼视觉体验**：
  - 完整集成官方 `sailfish-fonts` 全套字体（`SailSansPro-Light/ExtraLight`、简体中文默认回退字体文泉驿正黑 `wqy-zenhei.ttc`、8 套 `Lohit-*` 印度语系字体、`Amiri`、`Umpush`、`DejaVu`、`Liberation`、`NotoEmoji`、`Symbola`），键盘语言列表无空白字形，并自动扫描挂载第三方应用自带图标字体（如 FontAwesome）；
  - 还原官方 Sailfish OS 默认桌面图标排列顺序（电话、消息、浏览器、相机、联系人、商店、图库、设置等），同时保留用户后续自定义排序与文件夹；
  - 针对现代高分辨率屏幕校准 DPI 缩放比例，界面布局清晰舒展；
  - 完整还原 `ambienced` 氛围系统，支持壁纸氛围切换以及全屏应用与主页实时卡片封面的透明氛围色继承；
  - 通过 Lipstick / Silica 原生 `dconf` 键（`/desktop/sailfish/silica/cutouts` 与 `rounded_corners`）自动同步安卓屏幕挖孔与圆角参数，配套独立「显示设置」快捷入口（长按应用图标即可进入）灵活控制全屏、避让区域与左右返回手势拦截比例，**在拦截区域内触发左右返回手势时自动转为回主页卡片页（Switcher）信号**，将当前应用顺滑收起至卡片视图。

### 3. 应用生态、商店与本地 RPM 安装
- **Jolla 账号与完整 `aarch64` 官方商店目录**：支持注册和登录 Jolla 账号，直连 Jolla 官方商店浏览完整 `aarch64` 应用目录（顶部精选横幅、新应用程序、最佳应用程序如 File Browser、MeeCast、CodeReader 等）并直接下载安装原生 `aarch64` 与 `noarch` 应用；通过 SSU 映射将真实宿主机型（保留于 `etc/hw-release` 与 `prettyModel`，设置 → 关于产品仍显示本机型号）映射至商店可识别的 `aarch64` 机型 `ginkgo`，同时在 `libsfosfs.so` 中补齐 `.init_array` 阶段 `/var/cache/ssu/`、`/etc/unique-id` 与 `rename`/`mkdir` 重定向，并在 PackageKit 中响应 `RepoSetData("store", "refresh-now")` 即时刷新商店索引。
- **内置社区仓库与系统应用**：内置 **旗鱼俱乐部仓库（`harbour-sailfishclub-repo`）** 及全套原版系统应用（设置、原生 Gecko 115 浏览器——支持手机/桌面模式切换与 FFmpeg 5.1 H.264/AAC HTML5 音视频解码、图库、相机、时钟、联系人、电话/消息界面、计算器 MeeCalc、教程、Silica 组件库等）。
- **全链路 RPM `Requires` / `Recommends` 依赖自动安装、流式大包解压（支持 >256 MB 至 2 GB RPM / 4 GB CPIO）与 `/opt` 挂载**：内置原生 `rpm` / `rpmdec`（支持直接按文件偏移流式解压，上限提升至 **2 GB RPM / 4 GB CPIO**，后台线程通过管道直出解包，无需将整个 RPM 或 CPIO 载入内存，也不产生额外 GB 级临时文件）与 PackageKit 兼容栈，全面打通 **Jolla 官方商店（`InstallPackages`）**、**系统内本地 `.rpm`（`InstallFiles` / 旗鱼俱乐部 / 文管 / `pkcon install-local` / `zypper`）** 与 **Android 桌面快捷入口「本地软件 → 安装本地 RPM」** 三条安装路径——完整支持 `/opt/` 目录解压、子树软链快速挂载及 POSIX/Qt/虚拟根目录重定向（如 405 MB `saildroid-runtime` 等超大运行库包）；桌面运行中直接热安装且自动加载 `apps`、`jolla`、全部已启用自定义社区源与 `store`，支持 RPM 版本号排序及 Tag `1049`（`Requires`）与 Tag `5046` / `<rpm:recommends>`（`Recommends`，如墨羽输入法自动拉取 146 MB 拼音与英文 Rime 词库）多层递归解析并统一下载沉淀至 `_shared-libs`；离线安装则持久化 `reqs.txt` 并在首次启动时对 ELF 与纯 QML（`noarch`）应用自动补齐缺失依赖与插件；同时支持安装纯组件/库 RPM 与私有子目录运行库软链。内置官方 Sailfish 5.2 **Python 3.11 + `pyotherside` + `python3-dbus` + `python3-gobject` + GLib typelibs**（支持 WunderFTP、Quick Share 等 Python/QML 应用与 D-Bus 守护进程自动激活），并完整支持应用内 `Qt.openUrlExternally()` / `xdg-open` 自动跳转旗鱼浏览器与 `invoker` 跨应用拉起。
- **完整简体中文、第三方输入法、WebView 与 Harbour 原生 C++ 应用**：内置全套简体中文系统翻译，结合 `libsfosfs.so` POSIX 路径重定向（支持 `SailfishApp::pathTo()` `<cache>/share/` 自动重映射与 `statx`）、Harbour `/usr/share/<app>/lib` 私有动态库自动链接（如 Organic Maps 离线地图）、浏览器与第三方 `Sailfish.WebView` 应用（如邮件、Scaler）全链路 GPU 硬件 WebRender 渲染与绝对/相对 QML 导入重定位，支持安装和启用墨羽输入法、搜鸟输入法等第三方中文输入法；不再强制要求 Android 设置安全锁屏密码，无密码设备可直接启动使用。

### 4. 免登录开发者模式、内置 SSH 与虚拟 Rootfs 环境
- **免登录开发者工具**：进入 **设置 → 系统 → 开发者工具**，无需登录 Jolla 账号即可直接开启开发者模式、远程 SSH 连接以及官方原生帧速率（FPS）实时浮窗。
- **内置 Dropbear SSH 服务**：集成静态 ARM64 Dropbear SSH 服务（`sfos-sshd`，默认端口 `2222`），可在开发者工具页直接自定义监听端口，并实时读取显示手机当前 WLAN IP 与 USB 地址。
- **虚拟 `/` 根目录、常用旗鱼 CLI 与内部 `root` / `devel-su`**：集成官方 5.2 动态 `busybox`、自研 `libsfosroot.so` / `sfos-sh` / `sfos-su` 及常用旗鱼命令行工具（`ssu`、`pkcon`/`pk`、`zypper`、`systemctl`、`mcetool`、`timedclient-qt5`、`dbus-send`、`curl`、`wget`、`dconf`、`rpm`、`sailfish-qml`、`journalctl`），呈现完整的 Sailfish OS 虚拟根目录视图（`/bin`、`/etc`、`/usr`、`/home/defaultuser`、`/root`、`/opt`、`/var`、`/tmp`、`/sdcard`），同时支持 `defaultuser` 登录后 `devel-su` / `su` 提权，以及直接使用 `root@` SSH 登录。

### 5. Android 硬件与系统能力桥接
- **网络与证书**：`HostNetwork` 实时同步 Android Wi-Fi / 蜂窝 / VPN 状态到 ConnMan，主机名解析委托 Android 当前网络并采用 Android 信任证书校验 HTTPS。
- **音频输出与系统铃声**：通过私有 PulseAudio FIFO 管线向 Android `AudioTrack` 输出 48 kHz 双声道 PCM16 音频，并内置官方 Sailfish OS 5.2 默认系统铃声（`jolla-ringtones`）、系统氛围音效（`jolla-ambient`）与标准 freedesktop 音效包。
- **全局第三方相机、手电筒、图库与文档索引**：基于 Android Camera2 实现前后摄取景、触摸对焦、补光灯/手电筒（`FlashTorch`）、JPEG 拍照及 720p H.264/AAC 录像（保存至 APK 私有存储），并全面开放给沙盒内所有第三方旗鱼/Harbour 相机与扫码应用（如 **CodeReader**、**SailAuth** 等），支持抢占式多应用切换、`QMediaVideoProbeControl`、`QCameraViewfinderSettingsControl`（v1/v2）、`QCameraFlashControl` 及多像素格式自动协商（`YUV420P`/`NV21`/`NV12`/`Y8`/`RGB32`）；内置按需 D-Bus 激活的 TinySPARQL 3.0 索引服务（`pictures`），同时为图库（`tracker:Pictures` / `tracker:Video`）与文档应用（`tracker:Documents`，实时监听 `Documents/`、`Downloads/` 与 `Downloads/QuickShare/`）提供查询支持，配合 Android `MediaPlayer` 视频硬解回放。
- **Android 原生蓝牙 / BLE / GATT / RFCOMM 桥接与电源**：自研 `HostBluetooth` 通过私有 Unix 套接字与 `SCM_RIGHTS` 文件描述符传递，将 Android 原生 `BluetoothLeAdvertiser`、`BluetoothGattServer`、`BluetoothLeScanner`、远端 GATT 客户端及经典蓝牙 RFCOMM 套接字完整桥接至旗鱼 `org.bluez` D-Bus 服务（支持 Quick Share 蓝牙/BLE 广播、GATT 服务与 RFCOMM 监听及已配对设备展示）；同时通过 MCE 同步宿主电量、充电状态、省电模式与屏幕亮度。
- **Android 原生 GPS 定位与 GeoClue 1 桥接**：自研 `HostLocation` 按需桥接 Android 原生 `LocationManager`（`GPS_PROVIDER`、`FUSED_PROVIDER`、`NETWORK_PROVIDER`）至旗鱼 `org.freedesktop.Geoclue.Master` D-Bus 服务（`geoclue.h` + 官方 `libqtposition_geoclue.so` + `/net/connman/technology/gps` + `/etc/location/location.conf`），为 Organic Maps 等 QtPositioning 应用提供实时位置、精度、航向与速度数据，应用退出或最小化时自动停用定位订阅以节省电量。

---

## 系统架构概览

| 层级 | 目录位置 | 核心组件 |
| --- | --- | --- |
| **Android 宿主层** | `android/native-probe/quick/java/` | `QuickActivity`、`QuickRuntime`、`DesktopFiles`、`HostNetwork`、`HostBluetooth`、`HostLocation`、`HostCamera`、`HostVideos`、`DisplaySettingsActivity` |
| **原生桥接与合成层** | `android/native-probe/quick/*.cpp`、`*.c` | `quick`（会话监督与 Wayland 合成器）、`libsfosdisplay.so`（Bionic `AHardwareBuffer` 零拷贝显示 JNI）、`libsfoscomp.so`、`libsfosshm.so`、`libsfosdata.so`、`libsfosfs.so`、`libsfosroot.so`、`libsfoscamera.so`、`libsfoscontacts.so`、`sfos-sshd`、`sfos-sh`、`sfos-su`、`sfos-cli`、`python3wrap`、`rpm`、`rpmdec`、`invoker`、`xdg-open` |
| **Sailfish 用户空间** | 由 Sailfish OS 5.2.0.22 ARM64 制备 | Termux glibc 2.44、Qt 5.6.3、Python 3.11 + PyOtherSide、Lipstick、Silica、Gecko 115、ANGLE + Turnip / PanVK Vulkan / Mesa llvmpipe、官方应用与字体 |
| **APK 构建工具链** | `android/build-probe.py`、`android/native_payload.py` | 直接调用 `javac` + `d8` + `aapt2` + `zipalign`（16 KiB 对齐）+ `apksigner` 打包，无需 Gradle 或 NDK |

---

## 编译指南

### 环境依赖

1. **Android APK 打包环境**（支持 Windows 与 Linux）：
   - **Python 3.9+**
   - **JDK 17+**（提供 `javac`、`java`、`keytool`）
   - **Android SDK**：需安装 **Platform 36**（`platforms/android-36/android.jar`）和 **Build Tools 36.0.0**（`build-tools/36.0.0`）
   - **ADB**（`platform-tools`），用于手机安装调试
   - **不需要**安装 Gradle 或 Android NDK

2. **原生套件制备与 ARM64 交叉编译环境**（Linux x86_64/ARM64 或 WSL）：
   - Python 依赖：`pip install rpmfile zstandard pyelftools Pillow`（要求 `Pillow >= 9.1`）
   - 交叉编译器：`aarch64-linux-gnu-gcc` 与 `aarch64-linux-gnu-g++`（也支持 `clang` 或 `zig cc` 指向 `aarch64-linux-gnu`）及 `binutils`
   - `qemu-user`（`qemu-aarch64`）：仅在 x86_64 构建机编译时需要，用于在构建期运行与 Qt 5.6.3 匹配的 `moc`
   - 基础镜像包：本地 Sailfish OS 5.2.0.22 ARM64 镜像压缩包（`sailfishos-vince-release-5.2.0.22-devel-20261030.zip`）

### 完整从零编译步骤

在仓库根目录依次执行：

```bash
# 1. 制备 Qt 5.6.3 头文件、编译工具及基础 ARM64 运行库
python3 android/native-probe/quick/prepare.py \
  /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip \
  android/.probe-build/desktop

# 2. 组装完整的 Sailfish 5.2 桌面会话与系统资源包
python3 android/native-probe/quick/session-kit.py --desktop \
  /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip \
  android/.probe-build/desktop

# 3. （可选，Adreno 手机强烈推荐）注入 ANGLE + Mesa Turnip Vulkan 硬件加速套件
python3 android/native-probe/quick/gpu-kit.py android/.probe-build/desktop

# 4. 交叉编译所有原生 ARM64 C/C++ 组件与动态库
bash android/native-probe/quick/build.sh android/.probe-build/desktop

# 5. 打包并签名 Release 版 APK
export ANDROID_HOME=/path/to/Android/Sdk
python3 android/build-probe.py --quick android/.probe-build/desktop --release
```

> **Windows PowerShell 快速重新打包**（已有制备并编译好的原生套件目录，如 `android/.probe-build/desk-26`）：
>
> ```powershell
> $env:ANDROID_HOME = "C:\Users\<用户名>\AppData\Local\Android\Sdk"
> python android/build-probe.py --quick android/.probe-build/desk-26 --release
> ```

### APK 输出命名规范与签名参数

`android/build-probe.py` 会自动读取 [`android/native-probe/quick/AndroidManifest.xml`](android/native-probe/quick/AndroidManifest.xml) 中的 `android:versionName`，并在 `android/.probe-build/` 下按统一格式输出完成 16 KiB 对齐与签名的 APK：

| 构建模式 | 命令行参数 | 输出文件名格式 | 当前版本示例（`0.9.3`） |
| --- | --- | --- | --- |
| **Release 发布版** | `--release` | `凤尾鱼_<版本号>_release.apk` | `凤尾鱼_0.9.3_release.apk` |
| **Debug 调试版** | *（默认）* | `凤尾鱼_<版本号>_debug.apk` | `凤尾鱼_0.9.3_debug.apk` |

- `--release` 模式会关闭 Java 调试符号（`javac -g:none`）、启用 `D8 --release` 优化，并在清单中写入 `android:debuggable="false"`。
- 如需使用自有正式签名密钥，可追加 `--keystore <密钥路径> --ks-pass <密码参数> --ks-alias <别名>`；默认复用 `android/.probe-build/debug.jks`，方便日常使用 `adb install -r` 保留数据覆盖安装。

### 安装与启动

```bash
adb install -r android/.probe-build/凤尾鱼_0.9.3_release.apk
adb shell am start -W -n org.sailfishos.nativedesktop/org.sailfishos.nativequick.QuickActivity
adb logcat -s SailfishQuick
```

---

## 使用说明

### 显示设置与手势操作
- 在安卓桌面长按 **凤尾鱼** 图标进入 **显示设置**，可切换全屏显示、图形化调节左右边缘中间区域系统返回手势拦截比例（默认中间 80%），或分别设置避开顶部状态栏/挖孔区与底部手势导航栏。
- 屏幕左右边缘向内滑动为旗鱼返回/切卡片手势；按 Android **Home** 键退至后台保持会话，按 **Back** 键唤出退出确认。

### 开发者模式与 SSH 连接
1. 在旗鱼系统内打开 **设置 → 系统 → 开发者工具**。
2. 开启 **开发者模式** 与 **远程连接**（无需登录 Jolla 账号），设置连接密码，也可按需修改 SSH 端口（默认 `2222`）。
3. 在电脑终端使用页面显示的手机 WLAN IP 连接：

```bash
# 以普通旗鱼用户登录（登录后可用 devel-su 或 su 提权）
ssh -p 2222 defaultuser@<手机WLAN_IP>

# 直接以旗鱼内部虚拟 root 登录
ssh -p 2222 root@<手机WLAN_IP>
```

> **说明**：此处的 `root` 与 `devel-su` 属于 Sailfish OS 沙箱内部的虚拟 `/` 根目录最高权限（容器内显示 `uid=0`），用于调试系统配置、安装软件和日常开发，**不会**破坏或获取 Android 宿主系统的内核 Root 权限。

---

## 延伸文档

- 原生桌面技术细节与真机测试手册：[`android/native-probe/quick/README.md`](android/native-probe/quick/README.md)
- 系统服务适配清单：[`android/native-probe/quick/SERVICES.md`](android/native-probe/quick/SERVICES.md)
- ARM64 原生路线设计与历史性能验证：[`android/NATIVE-0.6.md`](android/NATIVE-0.6.md)
- 旧版 ARM64 QEMU 虚拟机与 VirGL 方案说明：[`android/README.md`](android/README.md)
- 旧版 x86 LiveCD 图形构建说明：[`GRAPHICS.md`](GRAPHICS.md)

---

## 运行要求与注意事项

- **设备要求**：ARM64 架构 Android 手机，Android 9.0 及以上（`API 28+`，主要在 Android 14–15 真机实测），支持 OpenGL ES 3.0+。兼容 Adreno GPU 会自动开启 Turnip Vulkan 加速，其他 ARM64 机型自动以 Mesa `llvmpipe` 运行。
- **通信与紧急呼叫**：当前未接管 Android 基带，电话与短信界面仅做原生 UI 与历史展示，**拨打电话与紧急呼叫请始终使用 Android 系统自带电话应用**。
- **许可与合规**：请勿将编译产物 `.apk`、签名密钥或包含 Jolla 专有组件的镜像/软件包提交至公开仓库；对外分发前请自行核对 Sailfish OS / Jolla、Termux glibc、Mesa Turnip、ANGLE、Dropbear、BusyBox 及内置字体的开源与专有许可协议。
