# Sailfish Native 0.6：Android 上的 ARM64 原生运行计划

**状态：一加 13 上已用独立原生 APK 启动原版 Lipstick 和设置，五轮交互验收通过。** [原生桌面构建方法](native-probe/quick/README.md)。手机不运行 QEMU；Qt 场景图仍由 Mesa 软件绘制，Android GLES 显示，并不代表原生 GPU、音频、网络或长时间流畅度已通过。原有虚拟机继续独立可用。

最终验收要求完整旗鱼系统的应用、系统服务和硬件功能可正常使用，日常操作流畅且持续稳定。逐项记录真机证据和未通过项。能够显示主屏、加载库、列出设备、连接测试服务都不能代替完整功能测试。原始镜像包含机型专用配置；Android 仍拥有物理设备，原生会话需通过正式接口使用设备。

## 整体验收范围

- 完整系统：以锁定版本的应用入口和服务清单为准，逐项记录安装、启动、真实操作、数据保存、恢复和退出；对替代实现说明行为差异。原生会话目前不是完整的 systemd 引导，不能标注为完整系统。
- 网络：从实际应用验证 Wi-Fi、蜂窝网络及切换、断网重连、IPv4/IPv6、系统 DNS、VPN 和 HTTPS 证书校验，不能仅通过宿主连通判定。
- 相机：前后台权限与占用、前后摄预览、旋转和对焦，拍照、录像、音画同步、保存与图库回放；权限拒绝、系统隐私开关和异常中断要能恢复。
- 蓝牙：从旗鱼设置验证适配器、扫描、经用户确认的配对、连接、断线重连、BLE、音频和输入外设，拒绝权限时不能崩溃。
- 声音：媒体、提示、音量和音频焦点，扬声器、有线和蓝牙路由，前台授权的麦克风、录音与通话。静音帧计数不是可听验收。
- 其他：完整覆盖触控与键盘、存储、通知、时间、电池、位置、传感器、NFC、电话和短信等可用功能。用专用测试数据，涉及真实账号、外设、费用或隐私的项目须有对应的测试条件。
- 性能：所有实际功能同时满足 M5 的稳定性和交互指标，并报告卡顿尾部与热降频。未测项不算通过。每个阶段通过测试后提交并推送，保留可复测的本地安装包。

## Native test

使用 `android/README.md` 中的 SDK、JDK 和 `ANDROID_HOME`。输入为 [Vince CI 17595322389](https://gitlab.com/Sailfish-On-Vince/vince-ci/-/jobs/17595322389) 的本地 5.2.0.22 ZIP，构建器核对整包 SHA-256，直接读取 `tar.bz2`，不执行安装脚本、不打包 `hybris-boot.img`。以下命令在仓库根目录运行，将最后的 ZIP 路径替换为本地位置：

```sh
python android/build-probe.py --vince sailfishos-vince-release-5.2.0.22-devel-20261030.zip
adb install -r android/.probe-build/sailfish-native-test.apk
adb shell am start -W -n org.sailfishos.nativeprobe/.NativeActivity
adb logcat -d -s SailfishNative
```

在 Android 上测试兼容运行库：

```sh
python android/build-probe.py --vince sailfishos-vince-release-5.2.0.22-devel-20261030.zip --termux-glibc
adb install -r android/.probe-build/sailfish-native-glibc.apk
adb shell am start -W -n org.sailfishos.nativeprobe/.NativeActivity
adb logcat -d -s SailfishNative
```

两个测试使用相同包名 `org.sailfishos.nativeprobe`，互相覆盖但独立于虚拟机，无网络权限。构建机下载并校验固定的 Termux glibc 2.44 ARM64 包。只将加载器、`libc.so.6` 和 `libm.so.6` 一同切换到该版本，另外 32 个 ELF 均来自 Vince。Android 安装器提供只读 ELF 文件；测试在临时私有目录建立原库名链接，由所选的动态加载器启动独立进程。启动后自动测试，点按钮可重试。只有输出 `SFOS_NATIVE_OK` 且退出码为零才通过。即使通过，也仅验证 Python、线程、文件、Unix socket、Qt 库加载和解压校验，不等于创建了 QML 引擎或渲染了桌面。阶段时间包含 Android 启动子进程和等待退出的开销，不是帧率或动态库的净耗时。

2026-12-20，一加 13 PKX110，Android 15，Linux 6.6.66，4 KiB 页，SELinux Enforcing，普通应用 UID 10451。使用 Vince 原版运行库的三次冷启动：`ld.so --version` 返回 glibc 2.41，Python ELF 的 `--verify` 通过；对 Python 和 `libQt5Qml.so.5` 分别执行 `--list` 均退出 159。退出状态与 SIGSYS 相符，日志未证实具体系统调用。APK 内 35 个 ARM64 ELF 的直接依赖名静态检查齐全，不能据此推断动态加载一定成功。未进入性能测试或图形会话。

使用 Termux 运行库，三次冷启动均输出 `SFOS_NATIVE_OK`，进程映射包含预期的加载器、Python 3.11.17 和 Qt 5.6.3 库，没有 QEMU。加载 QML 库并读取 Qt 版本分别耗时 5.49、3.66、3.79 毫秒；解压并核对 32 MiB 的 CRC32 一致，均为 `c1d46223`。这些数据不能用于推算帧率或桌面启动时间。

Ubuntu x86_64 对照：使用 QEMU 用户模式 10.2.1 和同一 APK 的 ELF，动态加载器的两次 `--list` 均通过。镜像 Python 3.11.17 可以导入线程、socket、zlib 和 ctypes；加载 `libQt5Qml.so.5` 后调用 `qVersion()` 返回 5.6.3。此对照使用了指令翻译，不能当成 Android 原生运行的证据。下一步保持两套 C 库分进程，先测 Qt Quick 单窗口，再接 Wayland 与 Lipstick。已核对 Jolla 5.3.0.27 `jolla/aarch64` 索引也提供 glibc 2.41、Qt 5.6.3 和 Lipstick；不要混用两个发行版的包。当前构建仍锁定 5.2.0.22。

## 1. 基线与问题

基线提交：`17057b3`（Android 0.5），`93234a8`（补齐桌面镜像打包与测试）。参考设备：一加 13 PKX110，Android 15，ARM64，Adreno 830。客体：Sailfish OS 5.2.0.22。

| 项目 | 0.5 现状 | 0.6 要验证的变化 |
|---|---|---|
| CPU | QEMU TCG 用 4 个虚拟 CPU 执行客体指令，测试机未发现 `/dev/kvm` | 直接执行 ARM64 ELF，复用宿主内核，不启动第二个 Linux 内核 |
| 图形 | Mesa VirGL → virtio-gpu → virglrenderer → Android EGL/GLES | 让原生 Qt/Wayland 会话向 Android Surface 提交画面，测量能否去掉 VirGL 转译 |
| 帧缓冲 | GPU 内部仍有一次 Blit；通过 AHardwareBuffer 共享，EGLImage 采样。兼容路径仍会回读 | 先复用现有共享缓冲协议；再验证直接渲染到共享缓冲和异步同步栅栏 |
| 输入和音频 | Android 触摸经 QMP 传给虚拟触摸屏；PCM 经 D-Bus 送到 AudioTrack | 向原生桌面转发触点，保留 Android 音频输出，减少中间环节 |
| 存储 | 内置 ZIP 首次展开为私有可写 ext4 磁盘 | 从同一份干净制镜输入生成独立的原生根目录，保留权限、链接和必要的扩展属性 |

0.5 观测值：首次展开约 8.4 秒；一次 540×1172 的 VirGL 启动在客体时间约 80.3 秒报告 `SAILFISH_DESKTOP_READY`。两项来自不同试验，不能相加当作冷启动成绩。该标记也不等于首个可交互画面。旧版 540×960 的约 75 秒结果不能直接用于判断 CPU 优化效果。

## 2. 架构决策

**把原生执行和硬件适配分成两个独立问题。** 前者决定能否去掉 CPU 翻译；后者决定图形、输入和音频如何与 Android 共存。加载硬件抽象层（HAL）库本身不会消除 TCG。

1. **Android 继续管理实体硬件。** APK 保留全屏界面、前台服务、输入、音频和退出控制。优先使用 Android 已提供的 Surface、EGL、AHardwareBuffer、AudioTrack 和网络接口，不接管系统显示、输入设备或音频服务。
2. **旗鱼保留自己的 glibc 用户空间。** Android 使用 Bionic。不要在同一进程里直接混装两套 C 运行库。先用独立进程验证动态加载器、依赖库、线程和进程间通信，再启动 Qt 与 Lipstick（旗鱼桌面合成器）。
3. **按需适配，不预设 libhybris 必须可用。** 优先验证独立 Android 图形服务与 Wayland 客户端之间的桥接。只有明确缺少某个接口时，才评估 libhybris 对该机型 Android 15 的 EGL、Gralloc 或厂商接口是否兼容。它不会自动解决 Binder 服务、链接器命名空间、设备权限或缓冲区同步问题。
4. **保留两个后端。** 原生实验版单独选择，0.5 虚拟机保持默认。原生运行失败时给出失败阶段和原因，由用户选择返回虚拟机。两个后端不得同时写同一份用户数据。

### 权限决策点

先测普通应用权限下的最小原生进程。不能将 ADB shell 中运行成功当成 APK 中也能运行。也不能假设能从应用可写目录直接执行解压后的 ELF。

完整系统会话还涉及挂载、进程隔离、用户身份、cgroup 和 systemd。若普通应用无法提供这些能力，记录具体限制，再决定是保持免 Root 的精简会话，还是单独开发需要 Root 的容器实验版。**Root 路线尚未确认，不作为 0.5 升级条件。** 保持 SELinux Enforcing，不改系统分区、内核或全局安全策略。

## 3. 实施顺序与验收

### M0：固定对照条件

- [ ] 用同一台手机、同一版旗鱼软件包、相同分辨率和电源模式建立 0.5 对照组。记录温度、后台负载和显示刷新率。
- [ ] 分别记录首次展开、启动请求、首帧、首次可响应滑动、设置页可操作、正常关机时间。所有对比时间使用 Android 端同一单调时钟。
- [ ] 区分 `SAILFISH_GL_RENDERER`、`SAILFISH_VIRGL_LIPSTICK` 和 `SFOS_AHB_DISPLAYED`；记录是否发生回退。SurfaceFlinger 提交次数不能代替客体有效帧数。

**通过条件：** 保存可复测的基线表和操作步骤，至少 5 次独立启动。首次展开单列，不计入后续启动中位数。

### M1：原生 ARM64 最小验证（优先执行）

- [ ] 从 `guest/build-stage2-rootfs.sh` 的输出挑选最小 glibc 程序及依赖，核对 ELF 架构、解释器、符号版本、页大小和宿主内核接口。使用独立测试数据，不使用手机上的可写系统盘。
- [ ] 从 APK 发起测试，区分应用进程、ADB shell 和可能的特权辅助进程。记录执行身份与错误；验证文件读写、线程、计时器、Unix socket 和干净退出。
- [ ] 用同一份测试程序对比 TCG 与原生执行：整数计算、内存复制、解压和 Qt/QML 初始化分别计时。核对输出摘要一致，避免把错误或少做工作当成提速。
- [ ] 核对测试进程实际加载的解释器与库，确认没有使用 QEMU 系统模拟或用户态指令翻译。仅看到 `aarch64` 不算证明。

**通过条件：** APK 能重复启动和停止测试程序，产出执行证据、性能数据和权限矩阵。若只在 ADB 或特权上下文可行，在此暂停完整容器开发，先做权限路线决策。

### M2：最小图形会话

[构建命令与测试方法](native-probe/quick/README.md)。APK `org.sailfishos.nativequick` 从已安装的只读库目录启动原生 ARM64 子进程。旗鱼 `QQmlEngine` 负责布局和输入，Android GLES 3 负责矩形和圆角绘制。在同一应用的私有 Wayland socket 上，第二个进程用 Qt Wayland 的 `QBackingStore` 软件绘制静态信息栏，Qt 合成器接收，Android 将它作为纹理合成。没有使用 Android 虚拟机项目的 QMP、VirGL、AHardwareBuffer 或帧回读；此路径不支持任意 Qt 场景或 EGL 客户端。保留了原有 GPU 缓冲代码供虚拟机独立使用。

- [x] 先运行一个 Qt Quick 测试窗口，验证 Android Surface 上的颜色、方向、缩放、触摸坐标和窗口重建。再验证 Wayland 客户端和合成器各自实际使用的渲染器。

一加 13 上，组合测试从 22:16:27 到 22:26:32 记录到 36,601 次绘制回调；最后一组 600 个间隔的 P95 为 17.64 ms，不能当成桌面帧率。十次 Home 返回后逐次检查界面配色与客户端图层，子进程未变，拖动 (880,1580) 后圆心在缩放图上约 (311,559)。GL 占用为 920 KiB，EGL 从 85,008 降到 72,384 KiB；未发现持续增长。图元动画不做像素回读和整屏 GPU 拷贝，Wayland 静态层提交时上传 80,640 字节。未做逐帧撕裂检测或通用 EGL 客户端对比。
- [ ] 复用 `android/native/sfos_gpu.c`、`GpuFrames.java` 和 `GuestScreen.java` 已有的共享缓冲处理。明确生产者、消费者、缓冲槽、释放时机和进程退出清理。
- [ ] 在正确性通过后，比较当前 GPU Blit、直接渲染到共享缓冲两种方案。验证可否用显式同步栅栏替代两端 `glFinish()`；缺少支持时保留已验证的同步路径。

**通过条件：** 连续动画 10 分钟，切后台再返回 10 次，无黑屏、反色、上下颠倒、撕裂或缓冲持续增长；分别报告 CPU 回读次数、GPU 拷贝次数和帧时间。软件回退不能计为原生 GPU 成功。

### M3：启动 Lipstick 与系统设置

- [x] 列出 D-Bus、用户会话、Wayland、MCE 显示管理和设置应用的最少依赖。区分必须运行的服务、由 Android 提供的功能和可以暂不启动的手机专属服务。
- [ ] 比较精简会话与隔离的完整 systemd 会话。桌面验证按锁屏、解锁、应用列表、打开设置、返回桌面的顺序执行。
- [ ] 检查 Lipstick 和设置应用各自实际加载的图形库，记录首次 QML 编译与再次打开耗时。对既有 `ohmd` 启动失败、设置无响应和 Lipstick 退出单独归因。

**通过条件：** 上述操作连续完成 5 轮；修改一项测试设置，正常退出后再次启动能读回；不影响 Android 桌面、系统时间或其他应用。

一加 13（PKX110，Android 15）使用 5.2.0.22 应用私有会话。系统图形进程、用户与设备总线、dconf、Lipstick、设置均是独立 ARM64 进程。原来的虚拟机启动完整 systemd，原生版不运行 systemd 或设备硬件守护进程；宿主提供锁屏状态、显示开关、触摸和时区，蜂窝设备不接入。Android 不需要提权。选择设置 → 手势 → 关闭提示后，重启读回 `/desktop/sailfish/silica/hints_enabled=false`。`test-device.py` 五次各自启动、解锁、打开列表、启动设置、右边缘滑回、退出均通过；保存的 25 张截图和设备日志仅作本地验证。此测试有固定等待，不是性能对比。

### M4：输入、音频、网络与生命周期

- [ ] 复用 `TouchSlots.java` 的触点身份和取消逻辑，将输入送到原生会话而非 QMP。验证双指交叉、先抬第一指、切后台时释放全部触点。
- [ ] 复用 `GuestAudio.java` 的 AudioTrack 输出，测试真实可听音频、音频焦点、后台暂停和恢复。验证宿主网络切换、DNS 和 HTTPS。
- [ ] 由 `VmService.java` 协调后端启动、就绪、失败和停止。验证连续启停、后台恢复及异常退出，检查遗留进程、文件描述符和缓冲区。

**通过条件：** 启停 10 次，无重复会话、残留挂载或孤立进程；原生版出错后，0.5 仍可独立启动并读取原数据。

一加 13 阶段结果：使用 10 个触摸槽，双指交叉、先抬第一指、第二指继续移动的 Wayland 端位图为 `1,3,3,2,2,0`。原生 Qt 使用 Android 的当前网络解析域名，HTTPS 访问公开的 Jolla 软件源并校验服务器证书与索引摘要。只有 Wi-Fi 在线，尚未验证跨网络切换。PulseAudio → PCM 管道 → Android AudioTrack 静音自检播放头推进 23,040 帧，未作可听或录音验收。发现并修正重复 Activity 创建两个会话的问题；随后 10 次 Home 返回保持同一组子进程，10 轮完整启停均通过。

#### M4 应用启动与切换

一加 13 真机已从应用列表打开 5.2.0.22 的设置、时钟、图库和相机。复现并修复了多应用共用加载器导致的错误窗口激活，以及相机读取 Android 不存在的 `/etc/mtab` 导致的崩溃。`test-device.py` 五轮启停通过，首轮还验证了时钟、图库和返回原设置进程。手动测试了秒表启动和记圈。这里只验证图库分类页及相机界面；没有接入媒体索引、闹钟调度或镜头，黑色取景区不是可用预览。原机的应用隔离管理服务未运行，当前只允许打包时指定的应用，共享一个 APK 私有目录。

#### M4 相机接口

后续已增加 Android Camera2 与 Qt 多媒体服务插件。一加 13 在 Android 相机权限未授予时，旗鱼 Qt 枚举到 4 个可提供预览及 JPEG 的逻辑设备（前 1、后 3），检查了设备选择、方向、尺寸和加载/卸载。原版相机的前后切换请求分别到达宿主；测试版明确拒绝打开镜头，Qt 报不可用。已用生成的 8×6 纯色图验证私有目录 JPEG 写入和读回，用独立测试覆盖有填充和交错的图像平面。尚未验证实际预览、拍照、照片方向、图库索引或相机占用释放；未实现录像。

#### M4 网络状态

一加 13 在线 Wi-Fi 环境下，原版 ConnMan QML 组件已通过私有设备总线读到默认路由、`online` 状态、无线开关和已连接的服务，且与 Android 当前网络一致。锁屏显示 WLAN 图标，设置 → WLAN 显示 `Connected / Android Wi-Fi`，应用私有会话不会把它写成已保存网络。独立的 Qt HTTPS 校验也通过。当前接口只读；未验证掉线、跨网切换、移动数据、VPN 与浏览器，不负责扫描和修改 Android 网络配置。

### M5：是否值得切换默认后端

以下是建议验收目标，不是已取得的结果。测试环境保持一致，启动时间看中位数，帧时间与输入延迟看第 95 百分位。

| 指标 | 建议门槛 |
|---|---|
| 启动到可交互桌面 | 比同条件 0.5 缩短至少 30% |
| 滑动和打开设置 | 有效帧时间与输入延迟均不劣于 0.5，至少一项改善 20% |
| 资源与温度 | 记录峰值内存、CPU 时间、待机耗电及 30 分钟温升，不接受明显持续退化 |
| 稳定性 | 30 分钟交互无崩溃或黑屏，正常关机、数据持久化、故障回退均通过 |
| 权限与兼容性 | 如需 Root，保持独立实验版，不替代免 Root APK；单机结果不外推到其他机型 |

## 4. 仓库边界与回退

- 可复用入口：`android/src/main/java/org/sailfishos/vmprobe/`、`android/native/sfos_gpu.c`、`guest/build-stage2-rootfs.sh`、`guest/configure-desktop.sh`。`overlay/ubuntu/usr/local/bin/sailfish-session` 只作 Linux 容器设计参考，不能照搬其宿主权限与设备绑定。
- 原生实验与虚拟机的运行目录、缓存、用户数据分开。首版不做自动迁移，不把既有 ext4 盘当作原生可写根目录。退出时只清理本次实验创建的资源。
- GitHub Actions 只构建和测试可发布的源码组件。完整旗鱼镜像、用户数据、APK 签名密钥和包含个人信息的设备日志不进入 Git 或公共构建产物。
- 保持免刷机、不替换 Android 系统服务。网络、音频、相机、蓝牙和其他硬件属于最终目标；每项都要从旗鱼端验证，不能以测试桩、接口存在或降级路径冒充成功。
