# ARM64 Sailfish on Android: 开发验证

APK 内置 ARM64 QEMU，可以导入本地构建的 Sailfish 镜像；APK 本身不包含 Sailfish 软件包，也不支持导入 ISO 或手机刷机包。仍可运行固定的 ARM64 Alpine + BusyBox 探针来单独检查安卓运行环境。原 x86 LiveCD 构建保持不变。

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

## 构建 VirGL 版本

在 GitHub Actions 的 **ARM64 VirGL** 构建中下载两个产物，按压缩包 SHA-256 核对来源后，将 `virgl-host` 解压到 `android/.probe-build/virgl/host/`，将 `virgl-guest` 解压到 `android/.probe-build/virgl/guest/`。使用同一签名密钥覆盖安装前，先让虚拟机正常关机。

```sh
python android/build-probe.py --virgl android/.probe-build/virgl
adb install -r android/.probe-build/sailfish-arm64-probe.apk
adb logcat -s SailfishVm
```

VirGL 选项启用时独立的 QEMU 11.1.4 运行 `virtio-gpu-gl-pci` 和 Android 原生 EGL/GLES，virglrenderer 在同一个 QEMU 进程内翻译客体渲染命令。最终的 GL 纹理通过 GLES 回读和 Display1 共享帧缓冲显示，不是零拷贝。已有 5.2.0.22 磁盘通过启动时临时挂载使用 Mesa 24.1.3，无需覆盖原系统库。

验收需同时检查 `SFOS_HOST_GL` 为手机 GPU、`SAILFISH_GL_RENDERER` 为 virgl、`SAILFISH_VIRGL_TRIANGLE=passed`、`SAILFISH_VIRGL_LIPSTICK=loaded` 和 `SFOS_VIRGL_SCANOUT`，并实际看到可交互桌面。单独的安卓 GLES 或 ScanoutMap 日志不能证明客体加速。若自检失败出现 `SAILFISH_VIRGL_FALLBACK`，保留原系统库；若启动或显示失败，正常关机后取消勾选 VirGL 再启动原软件后端。

## 阶段 4：导入 Sailfish 镜像

先按 [制镜说明](../guest/README.md) 生成桌面镜像包。安装 APK 后打开 **Sailfish VM**，点击 **导入镜像** 并选择 ZIP。导入校验只验证包内文件的完整性和格式，不认证镜像作者；只导入可核实来源的镜像。需要约 4 GiB 额外的内部空间存放解压后的私有磁盘。导入不会覆盖已有磁盘；卸载应用或清除应用数据会删除该磁盘。

点击 **启动** 后横滑解锁，从旗鱼画面底边上拖打开应用列表。Android 屏幕物理边缘保留给系统手势。APK 0.4 需要 ARM64、Android 11+ 和 OpenGL ES 3.0。原来的桌面磁盘可以继续使用，不需要重新导入。

- 显示：QEMU Display1 点对点 D-Bus 的 ScanoutMap/UpdateMap 共享帧缓冲由 Android OpenGL ES 上传、换色和缩放。无共享句柄时接收 D-Bus 像素更新，不使用 VNC。默认构建内部是 Mesa 软件绘制，另可构建下述 VirGL 版本。两者都由 QEMU TCG 模拟 CPU，不使用 KVM 或 GPU 直通。启动和重负载页面仍可能很慢。
- 触摸：最多跟踪 10 个触点，将同一动作的各触点打包成一条 QMP 输入命令，支持分别抬起与取消。切到后台时释放所有触点。
- 网络：VirtIO 网卡经 QEMU user NAT 出站，不设置入站端口转发。启动时读取 Android 当前网络的 IPv4 DNS；启用私人 DNS 时不复制其底层 DNS 地址。仅 IPv6、私人 DNS、运行时切换网络的解析不保证可用。
- 声音：VirtIO 声卡输出经 D-Bus 传递给 Android AudioTrack（48 kHz、双声道、PCM16）。不接入麦克风。网卡和声卡模块随 APK 启动时加载，适配本项目固定的 Alpine 6.18.67-0-virt 内核。
- 后台：打开桌面后按 Home 可返回 Android，重新进入应用会连接原来的虚拟机。允许通知后也可从通知返回。前台服务不能防止系统内存回收、厂商省电限制或强行停止；请用 **关机** 并等待「客体已正常关机」，不要直接结束进程。

一加 13 验证记录：共享内存显示 540×960、横滑进入主屏、Home 后返回同一 QEMU 进程。临时测试镜像启动配置中，客体 HTTPS 测试返回 200、PulseAudio 测试流抵达 AudioTrack；常规启动不自动访问测试站点或播放测试音。设置及 Lipstick 曾发生无响应或崩溃，此版本没有针对这些客体问题做修复。
