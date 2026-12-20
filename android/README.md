# ARM64 Sailfish on Android: 开发验证

APK 内置 ARM64 QEMU。使用 `--image` 可生成内置桌面镜像、打开即启动的本地 APK。不指定时仍可单独测试探针或导入项目镜像 ZIP；不支持 ISO 或手机刷机包。

独立原生实验：`--vince` 只从特定刷机包提取运行库来测试 Android 应用内的 ARM64 加载，不会启动桌面或写入设备分区。见 [构建与真机结果](NATIVE-0.6.md#native-test)。

## 阶段 1：确认 Sailfish 包源

在仓库根目录执行：

```sh
python guest/check-sailfish-source.py
```

脚本校验固定版本的 Jolla AArch64 软件包索引，以及 systemd、Lipstick 桌面、Jolla 主屏幕、Qt Core、Qt Wayland EGL 和设置应用这六个 RPM 的 SHA-256，输出可保留的包清单。需要只查索引时可加 `--index-only`。

5.2.0.22 的上述六个 RPM 已验证。公开的 [Xperia 10 V 移植配方](https://github.com/sharks-dev/sailfish-on-zambezi/tree/0.0.2) 同样面向 AArch64，但其内核、Android 硬件适配和磁盘布局是手机专用的。请使用本项目 virt 桌面镜像，不要把本地含 Jolla 软件包的 APK、磁盘或签名密钥提交到公共仓库；分发前需要核对组件许可。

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

点击 **Start ARM64 boot test**。等蓝色的 ARM64 Linux 测试画面出现，在画面内拖动一次。探针会把这次拖动和一个合成的第二触点一起发送，客体确认两指同时移动、第一指先离开、另一指继续移动并离开后，画面变绿，两秒后客体关机。等待 `PASS` 后可以再点启动测试。通过日志应包含非零应用 UID、安卓页大小，以及：

```text
SAILFISH_PROBE_ARCH=aarch64
SAILFISH_PROBE_INPUT=touchscreen
SAILFISH_PROBE_DISPLAY=ready
Guest frame: 540x960
SAILFISH_PROBE_MULTITOUCH=passed
SAILFISH_PROBE_DRAG=received
PASS: ARM64 boot, display, drag and shutdown
```

探针通过应用私有目录的 Unix socket 请求 QEMU 截图。此测试检查 QMP 到 Linux 输入设备的多触点事件，不验证 Android 物理双指或具体 Sailfish 应用是否支持缩放。

竖屏触摸探针已在一加 13（PKX110，Android 15，4 KiB 页）验证。SELinux 为 `Enforcing`，ADB 是普通 shell，应用不申请 root。该设备本身已 root，仍需用至少一台真正未 root 的 ARM64 手机复测；静态对齐检查不代替 16 KiB 真机验证。

## 构建带镜像的 VirGL 版本

在 GitHub Actions 下载 **ARM64 VirGL** 的 `virgl-host` 和 `virgl-guest`，按 GitHub 显示的 SHA-256 核对下载文件，分别解压到 `android/.probe-build/virgl/host/` 和 `android/.probe-build/virgl/guest/`。将 **Android shared GPU buffers** 的 `android-gpu` 中的 `libsfos_gpu.so` 放进同一个 host 目录。构建只在本地读取镜像，Actions 不上传镜像或 APK。

```sh
python android/build-probe.py --virgl android/.probe-build/virgl --image android/.probe-build/sailfish-5.2.0.22-touch-arm64.zip
adb install -r android/.probe-build/sailfish-arm64.apk
adb shell am start -n org.sailfishos.vmprobe/.SailfishActivity
adb logcat -s SailfishVm
```

覆盖安装前先正常关机。首次启动流式校验并解压内置 ZIP，在私有存储生成可写系统盘。连续空白块保留为文件空洞，逻辑大小仍为 4 GiB；请预留足够空间。应用升级或重新打开时复用已有磁盘，不用内置镜像替换数据。清除应用数据或卸载仍会删除私有磁盘。省略 `--image` 时产物仍为 `sailfish-arm64-probe.apk`，无磁盘时可导入项目 ZIP。

VirGL 启用时 QEMU 11.1.4 使用 `virtio-gpu-gl-pci` 和 Android 原生 EGL/GLES，virglrenderer 在 QEMU 进程中翻译客体命令。已有 5.2.0.22 桌面磁盘通过临时挂载使用 Mesa 24.1.3。验收时检查 `SFOS_HOST_GL` 为手机 GPU、`SAILFISH_GL_RENDERER` 为 virgl、`SAILFISH_VIRGL_TRIANGLE=passed`、`SAILFISH_VIRGL_LIPSTICK=loaded` 并确认桌面可交互。若自检失败会保留原系统库；关机后也可在控制面板关闭 VirGL。

## 从本地完整 APK 并排构建测试版

若上游已下架固定版本的 Alpine 或 Termux 包，用已核对的本项目 0.5 完整 VirGL APK 作为离线构建输入。将 `BASE.apk` 和 `SHA256` 换成该 APK 的路径和可信的整包摘要。构建器校验签名和摘要，只复用清单内的原生库、内核、启动文件与初始镜像，追加当前的 `stage2-init.sh`，重新编译 Java、生成清单并签名。**不会重新编译 QEMU、Mesa 或生成新的系统盘**；修改内核、VirGL 组件或其他原生库时请使用上面的常规构建。

```sh
python android/build-probe.py --test-from BASE.apk SHA256
adb install -r android/.probe-build/sailfish-vm-test.apk
adb shell am start -W -n org.sailfishos.vmtest/org.sailfishos.vmprobe.SailfishActivity
```

测试版名为 Sailfish VM Test，包名 `org.sailfishos.vmtest`。它不会读取 `org.sailfishos.vmprobe` 的私有数据，首次运行会额外展开一份可写磁盘。同一测试版更新前仍需在控制面板正常关机。不要将 APK、镜像或本地签名文件提交到仓库。

若已用 [客体制镜步骤](../guest/README.md) 生成带应用的匹配镜像，使用同一套运行库和新镜像构建 **Sailfish VM Apps**。包名 `org.sailfishos.vmapps`，避免复用测试版已经初始化的旧磁盘：

```sh
python android/build-probe.py --test-from BASE.apk SHA256 --image sailfish-apps-arm64.zip
adb install -r android/.probe-build/sailfish-vm-apps.apk
adb shell am start -W -n org.sailfishos.vmapps/org.sailfishos.vmprobe.SailfishActivity
```

## 使用说明

APK 0.5 需要 ARM64、Android 11+ 和 OpenGL ES 3.0。默认全屏，按 Android 返回键或做返回手势打开控制面板，再按一次收起。启动期间也可点提示条。需要退出虚拟机时请点「关机」等待正常关机。客体显示以 540 像素宽度按手机比例选择高度，保持画面与触控等比。

- CPU：4 个 TCG 虚拟 CPU 并行运行，停用虚拟 SVE/SME 扩展以避免客体选择开销较大的宽向量模拟路径。这不是 KVM。
- 显示：硬件通道将 VirGL 纹理在 GPU 内拷贝一次到 AHardwareBuffer，Android 通过 EGLImage 直接采样同一缓冲。私有 socket 只传句柄和槽位，复用前等待渲染与采样完成。检查 `SFOS_AHB_PUBLISHED` 和 `SFOS_AHB_DISPLAYED`，确认无后续 `SFOS_AHB_FALLBACK`。硬件通道未就绪或不可用时保留 Display1 共享内存回读路径，不使用 VNC。
- 缓冲同步：Android 端绘制后插入 EGL 栅栏并提交命令，接收线程确认采样完成才交还旧缓冲。出现 `SFOS_AHB_RELEASE=egl-fence` 表示启用了该路径。创建失败时保留 `glFinish`；等待失败则断开共享通道，不交还未确认完成的槽。QEMU 生产端仍使用 `glFinish`。切后台时会清理尚未交还的栅栏。
- 显示更新：新版在 QEMU 存活期间等待首个 VirGL 输出，不再于 30 秒后放弃连接。Display1 的 `Update` 和 `UpdateMap` 在同一帧内合并矩形，只上传覆盖变化的区域；换缓冲、重建纹理或恢复界面时全量上传。此优化不会消除 VirGL 回退时 QEMU 端的 `glReadPixels`。
- 触摸：最多跟踪 10 个触点，将同一动作的各触点打包成一条 QMP 输入命令，支持分别抬起与取消。切到后台时释放所有触点。
- 网络：VirtIO 网卡经 QEMU user NAT 出站，不设置入站端口转发。启动时读取 Android 当前网络的 IPv4 DNS；启用私人 DNS 时不复制其底层 DNS 地址。仅 IPv6、私人 DNS、运行时切换网络的解析不保证可用。
- 声音：VirtIO 声卡输出经 D-Bus 传递给 Android AudioTrack（48 kHz、双声道、PCM16）。不接入麦克风。网卡和声卡模块随 APK 启动时加载，适配本项目固定的 Alpine 6.18.67-0-virt 内核。
- 后台：打开桌面后按 Home 可返回 Android，重新进入应用会连接原来的虚拟机。允许通知后也可从通知返回。前台服务不能防止系统内存回收、厂商省电限制或强行停止；请用 **关机** 并等待「客体已正常关机」，不要直接结束进程。

一加 13 验证记录：共享内存显示 540×960、横滑进入主屏、Home 后返回同一 QEMU 进程。临时测试镜像启动配置中，客体 HTTPS 测试返回 200、PulseAudio 测试流抵达 AudioTrack；常规启动不自动访问测试站点或播放测试音。设置及 Lipstick 曾发生无响应或崩溃，此版本没有针对这些客体问题做修复。
