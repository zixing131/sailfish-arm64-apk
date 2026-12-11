# ARM64 Sailfish on Android: 开发验证

当前 APK 只运行固定的 **ARM64 Alpine Linux 内核 + BusyBox 启动探针**，用来把 QEMU 的免 root 启动和 Sailfish 桌面适配分开。它不是 Sailfish 镜像，也不支持导入 ISO 或手机刷机包。原 x86 LiveCD 构建保持不变。

## 阶段 1：确认 Sailfish 包源

在仓库根目录执行：

```sh
python guest/check-sailfish-source.py
```

脚本校验固定版本的 Jolla AArch64 软件包索引，以及 systemd、Lipstick 桌面、Jolla 主屏幕、Qt Core、Qt Wayland EGL 和设置应用这六个 RPM 的 SHA-256，输出可保留的包清单。需要只查索引时可加 `--index-only`。

5.2.0.22 的上述六个 RPM 已验证。公开的 [Xperia 10 V 移植配方](https://github.com/sharks-dev/sailfish-on-zambezi/tree/0.0.2) 同样面向 AArch64，但其内核、Android 硬件适配和磁盘布局是手机专用的。RPM 存在不等于已经有依赖齐全的通用 QEMU 镜像；下一步需要做 `virt` 虚拟主板的通用根文件系统并验证桌面。APK 不含 Jolla RPM 或 Sailfish 镜像，后续分发前需要单独核对组件许可。

## 阶段 3：构建并测试免 root 启动探针

需要 Python 3.9+、JDK 17+、Android SDK Platform 36、Build Tools 36.0.0 和 ADB。脚本用 Android SDK 工具编译、对齐、签名 APK，不需要 NDK 或 Gradle。在仓库根目录设置 `ANDROID_HOME` 后执行：

```sh
python android/build-probe.py
```

也可传 `--sdk` 指定 SDK。若源站慢，可以指定内容相同的镜像站，下载仍按 SHA-256 校验：

```sh
python android/build-probe.py --termux-mirror https://mirror.iscas.ac.cn/termux/termux-main/ --alpine-mirror https://mirrors.ustc.edu.cn/alpine/
```

探针使用 [Termux 的 QEMU 11.1.4 ARM64 构建配方](https://github.com/termux/termux-packages/blob/1a8bab60b7c0b9ec9fcecefd9f7f5d452af85f36/packages/qemu-system-x86-64-headless/build.sh) 对应的二进制和固定依赖。设备不用安装 Termux。依赖保留原库名，按 16 KiB 对齐从安装后的 APK 读取；QEMU 本体由安装器解包。构建会检查 APK 签名、ZIP 对齐和原生文件的 ELF 装载段对齐。下载缓存、调试密钥和生成的 APK 都在 `android/.probe-build/`，仅供本地验证。上游滚动仓库可能下架固定版本；APK 分发前还需要处理 QEMU、依赖库和 Linux 探针的许可证及相应源码提供方式。

连接一加 13，按普通应用安装，不运行 `adb root`，不给应用超级用户权限，保持 SELinux 为 `Enforcing`：

```sh
adb devices -l
adb shell getenforce
adb install -r android/.probe-build/sailfish-arm64-probe.apk
adb shell am start -n org.sailfishos.vmprobe/.ProbeActivity
adb logcat -s SailfishVmProbe
```

点击 **Start ARM64 boot test**。等蓝色的 ARM64 Linux 测试画面出现，在画面内拖动一次。客体收到虚拟平板事件后，画面变绿，两秒后客体关机。等待 `PASS` 后可以再点启动测试。通过日志应包含非零应用 UID、安卓页大小，以及：

```text
SAILFISH_PROBE_ARCH=aarch64
SAILFISH_PROBE_DISPLAY=ready
Guest frame: 1280x800
SAILFISH_PROBE_DRAG=received
PASS: ARM64 boot, display, drag and shutdown
```

探针通过应用私有目录的 Unix socket 请求 QEMU 截图，并把单指拖动的起点和终点发给虚拟平板，不开放网络端口。它验证显示和输入链路，**不是实时桌面呈现**。

2026-12-11 在一加 13（PKX110，Android 15，4 KiB 页）连续两次通过。SELinux 是 `Enforcing`，ADB 是普通 shell，应用以 UID 10447 运行；从点启动到收到第一帧约 3.9–4.0 秒。该设备本身已 root，仍需用至少一台真正未 root 的 ARM64 手机复测；静态对齐检查不代替 16 KiB 真机验证。

阶段 2 接下来在 ARM64 Linux 构建环境用 Jolla RPM 组成通用根文件系统，先确认 QEMU `virt` 下由 Sailfish systemd 启动，再用相同类型的虚拟显卡验证 Lipstick 和设置应用。阶段 4 的镜像导入、实时显示和磁盘持久化尚未接入。
