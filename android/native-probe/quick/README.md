# Sailfish Native 图形测试

这个独立 APK 不包含虚拟机。使用与原生进程测试相同的 Termux ARM64 glibc 2.44 和 Vince 5.2.0.22 的 Qt 5.6.3。应用不申请网络、存储或设备权限。编译工具与本地生成的运行库留在 `android/.probe-build/`。

## 构建

在仓库根目录执行。制备目录需要 Python 3.9+、`rpmfile`、`zstandard`、本地原始 Vince ZIP 和访问已锁定的 Jolla 仓库。C++ 编译可在 ARM64 Linux 上用 `CXX=g++`，或在 x86_64 Linux 上使用 `g++-aarch64-linux-gnu`、`binutils` 和 `qemu-user`。后者仅在构建机运行匹配 Qt 版本的 `moc`，可用 `QEMU_AARCH64` 指定路径；手机端只包含原生 ARM64 程序。Android 打包沿用 `android/README.md` 的 SDK 与 JDK。不要合并不同版本的 Qt 头文件。

```sh
python3 android/native-probe/quick/prepare.py /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip android/.probe-build/m2
bash android/native-probe/quick/build.sh android/.probe-build/m2
python3 android/build-probe.py --quick android/.probe-build/m2
adb install -r android/.probe-build/sailfish-native-quick.apk
adb shell am start -W -n org.sailfishos.nativequick/.QuickActivity
adb logcat -s SailfishQuick
```

可在不同机器上制备、交叉编译、打包。复制完整制备目录，交叉编译后带回 `lib/quick` 和 `lib/libsfosshm.so`。制备脚本要求新的输出目录。仅使用自己编译的目录，目录中的 ARM64 文件将随 APK 运行。

## 会话依赖实验（M3 前置检查）

先按上面的步骤制备一个**新目录**，然后在 `build.sh` 之前运行以下命令（另需 `pyelftools`）：

```sh
python3 android/native-probe/quick/session-kit.py /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip android/.probe-build/m2
```

此选项改变了客户端的绘制方式。`build.sh` 检测到 `dbus-daemon` 后会编译会话代码。它在私有目录启动不支持自动激活服务的会话总线，父进程注册 `org.sailfishos.NativeQuick`，独立客户端查询注册者并确认不同于自身。检查 `SFOS_DBUS_CLIENT`、`SFOS_QT_GLES`、`SFOS_QSG_RENDERER`、`SFOS_WAYLAND_COMMIT` 和 `SFOS_WAYLAND_UPLOAD`。信息栏使用真实 `QQuickView`，经 Wayland EGL 和 Mesa llvmpipe 软件渲染，Android GLES 做最终合成。此构建的 `SFOS_ELF_LIST` 只检查原版 Lipstick、设置及 MCE 的动态依赖，不代表已经启动它们。桌面还依赖原生 Qt 图形接口、系统资源和服务。不要把软件渲染结果记作 Adreno 上的 Qt 场景图性能。

## 原生桌面（实验版）

使用新的输出目录。在 Linux 下使用 `CXX` 指定 ARM64 编译器，默认 `aarch64-linux-gnu-g++`。在 x86_64 上可用 `CXX=clang++ bash android/native-probe/quick/build.sh KIT --target=aarch64-linux-gnu --sysroot=... --gcc-toolchain=... -fuse-ld=lld` 指定已安装的交叉编译工具链。需要额外的 Python 库 `pyelftools` 和 Pillow 9.1+。

```sh
python3 android/native-probe/quick/prepare.py /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip android/.probe-build/desktop
python3 android/native-probe/quick/session-kit.py --desktop /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip android/.probe-build/desktop
# 可选：在已验证的一加 13 平台使用 Adreno 830，跳过此行保留软件绘制。
python3 android/native-probe/quick/gpu-kit.py android/.probe-build/desktop
bash android/native-probe/quick/build.sh android/.probe-build/desktop
python3 android/build-probe.py --quick android/.probe-build/desktop
adb install -r android/.probe-build/sailfish-native-desktop.apk
adb shell am start -W -n org.sailfishos.nativedesktop/org.sailfishos.nativequick.QuickActivity
```

跨机构建时，还要取回 `lib/libsfosdata.so`、`lib/libsfoscamera.so`、`lib/libsfoscontacts.so`、`lib/libnss_sfos.so.2`、`lib/contacts-init`、`lib/pictures` 和测试用的 `tools/networkcheck`、`tools/alarmcheck`、`tools/cameracheck`、`tools/gallerycheck`、`tools/contactscheck`、`tools/audiocheck`。制备目录和 APK 含本地镜像的专有组件，仅供本机测试，不上传。`org.sailfishos.nativedesktop` 和图形测试、虚拟机使用不同的数据目录。桌面要求 Android 已设置安全锁屏并由宿主解锁；私有会话只读取锁屏状态，不处理或保存宿主密码，不提供修改凭据的接口。

1. 监督进程启动私有用户及设备 D-Bus、dconf、原版 `timed`（时间与闹钟）和 `profiled`（情景模式）。启动时必须确认 `timed` 接受用户模式且 `profiled` 能读取有效的铃声音量。时区按 Android 当前时区从镜像中的 599 个时区文件中选取；未知时区的应用时钟使用当前偏移量。会话不设置宿主时钟，不执行闹钟附带的外部命令，也不保证退出 APK 后唤醒。原版 `ofonod` 仅启用发行版的 D-Bus 访问控制插件，监督进程核对服务所有者的进程号及枚举结果，不再由兼容层返回固定的空列表。没有将 Android 基带接入私有总线。MCE 提供显示与输入状态和只读 Android 锁屏状态。电池电量、充电连接与电源类型、充放电和省电模式来自 Android，按 MCE 设备服务接口发布初值与变更。测不到电量时隐藏图标，不推断充电阈值或允许应用更改充电策略。MCE 的 `get_config` 和 `get_config_all` 只返回 Android 可读取的屏幕亮度百分比与自动亮度设置，监听变更但不修改宿主。仪器测试同时检查原版 `DisplaySettings`、单项与批量查询。按应用可见的 0–255 范围转换为旗鱼的 1–100%，亮屏时 0 映射到 1%，读取失败单独标成不可用。探测前后亮度或模式改变则报错，不放宽核对阈值。它不会启动手机硬件守护进程，不占用 Android 的 SIM 卡和系统总线。
2. 原版 Lipstick 在私有 Wayland 输出上运行，另建 `sfos-desktop` 供旗鱼应用连接。启动向导按原版完成状态运行，不写入向导的完成文件。用户配置在 APK 私有 `files` 下保留，活动结束时清理本次缓存目录。
3. QML、主题和翻译来自锁定的 Vince 镜像，Qt 插件仅从安装器的只读目录加载。适配层把资源目录、应用命令、启动通知、共享内存临时文件和设备状态 socket 指向本次会话。每次会话需要解包约 124 MiB 数据。内层 `desktop.zip` 对已压缩的 JPEG 和 PNG 直接存储，减少启动时的解压开销；更新制备脚本后需重新生成资源包才会生效。
4. 私有会话只按固定标识启动原版 `jolla-settings`、`jolla-clock`、`jolla-gallery`、`jolla-camera`、`jolla-contacts`、`sailfish-tutorial`、`silicacomponentgallery-qt5`、`store-client`、`voicecall-ui`、`jolla-messages` 和 `sailfish-browser`，不执行外部命令或参数。每个程序有独立的加载器链接，便于桌面按进程匹配窗口。它们共享 APK 私有身份，不具备原机 Sailjail 的逐应用隔离，不支持安装任意第三方程序。主屏使用自带的 5.2 背景，图标使用 `z2.0`，控件尺寸按可用宽高调整。屏幕两边中央区域留给旗鱼手势，Android 的 Home 切到后台，Back 退出。
5. 可选 GPU 套件在 Android 12 以上、`Build.SOC_MODEL` 为 `SM8750` 的手机上给原版 Lipstick 和应用使用 ANGLE 的 Wayland EGL 后端，经 Vulkan 和 Turnip 绘制。只在一加 13 上验过。`MESA_VK_WSI_DEBUG=sw` 选择共享内存呈现，匹配两个合成器的 `wl_shm`，不代表 Vulkan 在 CPU 上执行，也不是零拷贝。Gecko 115 在创建独立网页表面时出现过进程崩溃，Maliit 全屏输入窗口则会遮住键盘上方的内容。浏览器和键盘进程保留 Mesa llvmpipe；未带套件和其他芯片也用 llvmpipe。双缓冲共享内存只在新提交时上传纹理，保留 RGB565 和 BGRA 布局，由 Android GPU 显示。两端都完成映射后立即删除帧文件的目录项。新画面第一次进入待发布状态就唤醒 Android。共享槽始终包含完整紧凑图像，用第 3–15 位和第 16–28 位分别传递未变化的顶部和底部行数。换槽时重新复制上次及本次变化范围的并集；Android 合并未绘制请求，在纹理重建时强制整帧上传。`frame-rows-test.cpp` 可在宿主用 C++14 编译运行，验证补齐、奇数宽 RGB565、格式切换及连续提交。设备支持当前分辨率下的 90 Hz 时，桌面窗口请求该刷新率，实际调度仍由 Android 决定。仅取帧的请求使用操作码 5，不重复触发动画回调；遇到输入或正常刷新时优先处理原请求。`SFOS_LIPSTICK_SURFACE` 和 `SFOS_NATIVE_DESKTOP_FRAME` 是传输状态，不代表桌面可交互，必须另测锁屏、应用列表、设置和恢复。不要将图元测试的帧时间作为桌面实测数据。

### 原版浏览器

应用使用原版 Sailfish Browser 3.0.3 和 Gecko 115.40.0。安装器提供只读引擎二进制及插件，`QuickRuntime` 为 XUL 数据、组件清单和库建立私有目录链接。QtMozEmbed 的引擎后备目录按固定镜像检查后重定位，保留 ELF 原库搜索路径。浏览器的 Qt 外层窗口保持透明，以便显示单独的网页表面。

仪器构建使用独立的临时浏览器配置。`BootChecks` 和 `SessionChecks` 启动原版浏览器后，通过其私有 `openUrl` 接口打开本地测试 HTML，核对两块颜色及 JavaScript 更改样式后的反转画面。`--mixed` 则测试书签、地址栏与多次返回，不追踪网页历史或访问外部地址。Qt 的 HTTPS 测试不代表浏览器的证书信任或线上页面测试。当前各应用共享 APK 身份，不应视为已经具备原机逐应用隔离。

### 原版商店和只读应用目录

商店使用固定的 `store-client show` 命令、原版页面和新建的会话私有空数据库，不接入 Android 账户。`rpm_apps.py` 从已校验的镜像读取 RPM 包记录，要求每个应用程序及桌面入口归属同一软件包且两个文件的 SHA-256 均匹配。生成的 `usr/share/sailfish-native/applications.tsv` 只列随包实际提供的应用，不把源镜像内其他软件报成已安装。私有 `org.freedesktop.PackageKit` 接口只提供已安装应用查询，不支持安装、更新、卸载或修改软件源。启动检查核对原版商店未登录页、目录请求和私有空库。没有接通账号认证、购买或软件分发。

### 通信服务

在应用自己的总线上启动 `mission-control-5`（Telepathy 账户管理）、`commhistoryd`（通信历史）、`voicecall-manager`（通话管理），核对注册进程。仪器查询空账户列表、空通话提供方和历史服务接口。使用原版电话和消息界面、通话记录插件及本地化资源。Android 基带、通话、紧急呼叫、短信和用户账号均未接入，不能用来拨号或发短信。需要紧急呼叫时使用 Android 电话应用。测试只验证电话历史页、消息无账户提示、切换和返回，不点击拨号、联系人或发送按钮。

### 屏幕键盘与联系人

显示键盘时将原有 200 ms 淡入与面板调整同时开始，保留布局计算、输入区域更新、淡入和隐藏动画。快速点击的按下和抬起可能共享一次 Android 唤醒。通信线程按序发送已排队的触摸包，不等下一显示周期；移动仍会合并，取消事件清空旧队列并唤醒线程。

首个内层应用或向导启动时，监督进程在会话私有路径启动一个 `maliit-server`，运行镜像中的原版 Jolla 键盘。应用通过 Maliit 输入上下文接收按键，未接入 Android 剪贴板、实体键盘或系统输入法。当前只验证了英文布局。

People 使用原版 QtContacts SQLite 引擎，数据在 APK 私有目录内，不要求手机通讯录权限。Android 不提供所需的 System V 进程间通信接口。`contacts-init` 在通信客户端之前串行初始化私有数据库，已有数据库只读核对结构。电话、短信、People、历史及通话服务通过 `libsfoscontacts.so` 启用 `SFOS_CONTACTS_IPC=1` 共享模式，仅支持 QtContacts 所用的操作子集，要求当前用户独占的 `0700 ipc/` 目录。它以共享映射、文件记录锁和 futex 协调客户端，进程退出后撤销该客户端的锁和附加计数。目录随会话清理，不跨会话复用。

原版引擎首次创建数据库早于其写锁，空库同时打开可能因 WAL 初始化竞争失败。仪器测试必须先让真实 `PeopleModel` 完成空库初始化，然后并发启动两个读取进程，分别通过输出管道确认已经读取空列表，再启动独立写入进程。两个读取方都须收到同一合成联系人，进程全部退出后重新读取也须成功。此测试不接入日常联系人库，也不等于启用了实际电话或短信。

在 Linux 构建机上可独立检查信号量、超时和临时映射：

```sh
c++ -std=c++14 -pthread android/native-probe/quick/contacts-ipc.cpp android/native-probe/quick/contacts-ipc-test.cpp -o android/.probe-build/contacts-ipc-test
android/.probe-build/contacts-ipc-test
```

### 相机（实验性）

桌面版包含 Qt 5.6 的 `mediaservice` 插件，使用 Android Camera2 提供的前后摄像头、传感器朝向和输出尺寸。启动桌面只读设备信息。原版 `jolla-camera` 请求取景时才申请 Android 相机权限。Android 检查私有 socket 的对端用户和进程、Activity 前台及焦点，暂停或失焦时结束相机会话。测试包始终禁止开镜头，不弹出相机授权框。

- 预览用按需传输的平面 YUV420，每个镜头选择不超过 640×480 像素数的一个尺寸；只有 Qt 视频表面成功接收首帧才打印 `SFOS_CAMERA_PREVIEW`。单张 JPEG 使用不超过 1300 万像素的设备输出，宿主生成文件名，保存在 APK 私有 `files/Pictures/Camera`。不访问 Android 公共相册。
- 拍照模式按镜头的 Camera2 能力报告自动对焦、连续对焦及可选对焦区域。旗鱼取景器先处理旋转和镜像，再将归一化点换算到与预览宽高比一致的传感器裁剪区域。只有收到 Camera2 的锁定结果才显示对焦成功，等待期间继续传输预览，失败或 3 秒超时后取消。切换镜头及退出预览会清除旧状态。
- 录像只接受已开始取景、前台解锁且最近 1.5 秒有触摸释放的原版相机请求。带声音录制另需 Android 麦克风权限，系统授权后须再次点击，不自动录制。回归包不打开镜头或麦克风。Qt 选择静音时不创建音轨。
- Camera2 在预览加 JPEG 与预览加编码表面间切换。录像请求 16:9、最高 1280×720、30 帧/秒 H.264，带声音时请求 48 kHz 双声道 AAC。这些是请求参数，不保证真机达到。原版取景页读取 APK 私有分区的可用空间；不足 32 MiB 不开始，录制至少预留 16 MiB 的起始空间。停止或失焦时尝试封装，校验视频轨、音轨和时长后才将临时文件改名到 `files/Videos/Camera`。Qt 只接受宿主返回的有效文件名，最终时长以成片为准。
- 保存 JPEG 前用 Android 采样解码检查截断或损坏。录像期间如果系统报告麦克风静音，或成片缺少请求的音轨，在前台提示并保留有效视频。主动静音录制若检测到意外音轨则拒绝发布。毫秒重名时尝试后续文件名，不覆盖旧照片或视频。
- 实拍验收须在正常包、操作者在场且同意拍摄时进行：确认权限拒绝不取景，允许后观察前后取景方向、切换和快门，检查保存、重开、失焦释放、恢复与退出。元数据、自检位图和拒绝路径通过都不能代替实拍。图库索引、对焦与曝光控制、录像和帧率另测。

### 原生会话中断与重启

如果启动失败、通信中断或上一会话仍未退出，桌面隐藏失效的画面，解除常亮并显示“重新启动”。解锁 Android 后点击按钮，重新创建 Activity，等待旧会话清理完成再启动。不会自动循环重启，不清空用户目录，也不自动导入或启动虚拟机。

`SessionChecks` 最后会在 `org.sailfishos.nativechecks` 自己的进程中结束测试用原生主进程，触发错误界面并点击重启。确认 `recovery` 输出和 `INSTRUMENTATION_CODE: -1`；故障测试中一次原生窗口退出及播放连接中断是预期现象。它检查新会话的锁屏、主屏、应用列表、旧工作目录清理和一个临时持久化样本。未保存的编辑无法由此恢复。

### 私有图库

`jolla-gallery` 按需启动 `pictures` 子进程，使用 5.2.0.22 的 TinySPARQL 和 ICU 解析器在内存中建立 `tracker:Pictures` 和 `tracker:Video` 索引，在私有会话总线上提供 `org.freedesktop.Tracker3.Miner.Files`。只接收 APK 私有 `Pictures/Camera` 中的 JPEG 和 `Videos/Camera` 中的 MP4，按相机命名规则筛选，忽略临时文件和符号链接。查询端点只读，禁用跨服务查询。图库退出时结束索引进程；重开时重新读取文件，不保存额外的持久数据库。不读取 Android 公共相册或云相册。

`HostVideos` 仅为同一应用的本地请求解析固定格式的文件名，使用 Android 媒体接口读取时长、尺寸、旋转角度和首帧，生成会话目录中的 JPEG 封面。旗鱼图库的分类、网格及全屏预览使用封面，文件操作仍指向 MP4。

原版图库的播放界面仍使用 `QtMultimedia`。`player.h` 为 `jolla-gallery` 提供 Qt 播放和视频输出控件。Android 核对前台状态和图库的进程号，只打开私有相机视频，用 `MediaPlayer` 解码，通过独立的 OpenGL ES 表面缩放到 360×640 或 640×360，再把帧交给旗鱼。一次只请求一帧，保留播放器时钟。失焦或暂停 Activity 会中断播放并释放资源。选中私有视频进入全屏时预先准备解码器，保持封面可见，直到用户开始播放才启动媒体时钟；不为列表缩略图创建播放器。没有开放外部文件、网络视频或通用格式播放。

### 蓝牙和无线面板（实验性）

Android 12 及以上使用 `BLUETOOTH_CONNECT`，Android 11 使用 `BLUETOOTH`。未获授权时只报告硬件存在，不列出适配器，也不推断电源状态。普通包中，在旗鱼设置页点击蓝牙才会请求“附近设备”权限。获准后通过 ConnMan 和 BlueZ 传递适配器电源状态。普通包可点击 `Show paired devices` 显示 Android 已配对设备。此操作要求蓝牙已打开、应用处于前台且已获授权。设备名、地址、类别和可确认的连接状态通过应用私有套接字交给 BlueZ，接收端核对父进程和用户身份，不把名单写入日志或磁盘。失焦和退到后台时清空，返回后在本次会话内重新读取。名单最多 64 KiB，单个名称最多 1024 个 UTF-8 字节。除 GATT 连接及可用的蓝牙音频输出外，还通过 Android 公开的媒体音频（A2DP）、通话耳机、助听器及 Android 13 以上低功耗音频接口查询已连接设备。只把名单中已有的已配对设备标成已连接，不依据广播附带的名称、地址或连接标志。连接不代表该设备正在播放声音。失焦、关闭蓝牙或退出后释放接口，迟到的连接回调也须释放；未显示已连接不代表其他协议都已断开。

点击 `Pair or manage in Android`、搜索菜单或已配对设备会打开 Android 蓝牙设置，由操作者选择设备和确认配对、连接或移除。应用不申请扫描权限，不自行开启发现或更改配对。WLAN 开关仍交给 Android 的 WLAN 面板。只接受来自本次 `jolla-settings` 进程、前台解锁且刚发生触摸的请求。测试包将请求记录为 `SFOS_RADIO_TEST_BLOCKED`，不打开系统界面。测试包验证 BluezQt 管理器初始化和设备列表为空，不允许读取手机的配对名单。

`build.sh` 还会生成仅用于编译机的 `tools/bluez-test`，不打入 APK。在已设置匹配的 Qt 库路径和 QML 导入目录的 ARM64 构建环境下使用 `dbus-run-session -- tools/bluez-test --private-test-bus`。它使用独立的临时总线、模拟的适配器状态和合成设备记录，检查原版 BluezQt 的配对列表、名称及连接更新、移除、损坏记录拒绝。它还用同一套原版 ConnMan QML 组件检查 Wi-Fi、并存的移动数据、蜂窝默认路由、未验证的移动数据、VPN、掉线和恢复。这些输入是测试数据，不操作真实适配器或切换网络，不能代替外设和蜂窝实测。

### 输入、网络、音频和相机自检

桌面 APK 使用 Android 网络、网络状态及 Wi-Fi 状态权限；普通图形测试不需要。`HostNetwork` 监听默认网络、无线开关和飞行模式，将网络类型、校验状态和可用的信号强度写入会话私有目录。私有设备总线上的 `net.connman` 只读适配器向原版设置和桌面发布状态及变更，不保存无线网络名称、密码或地址，不代替 Android 扫描、连接或切换网络。Qt 子进程的主机名查询通过应用私有 socket 转交 Android 当前网络，使用 Android 信任的证书颁发机构，不关闭 TLS 校验。原版 Qt 音频插件通过私有 PulseAudio socket 和 FIFO 输出 48 kHz 双声道 PCM16，不向外部监听，不打开麦克风。普通包不包含仪器测试组件和自检程序。

移动网络页面在无客体调制解调器时，显示 Android 的默认路由以及已观测到的辅助移动数据连接。只被动订阅网络变化：蜂窝网络同时满足可访问互联网、通过 Android 验证、未暂停且应用未被阻止时，才计为可用的辅助连接。它不会抢占默认路由或主动启用数据。`Internet settings in Android` 由操作者在系统面板选择网络；自检包会拦截该请求。`SessionChecks` 的 `cellular` 结果分别标明默认、辅助或未观测到；只有默认路由是蜂窝时，当前 HTTPS 检查才能用作蜂窝路径的证据。它不提供电话、短信或 SIM 管理。

`audiocheck` 使用旗鱼 `QAudioOutput` 送入 24,000 帧。测试用私有 Activity 触发前后台切换，分别检查前台、暂停、恢复时到达管道的非零音频帧和静音 AudioTrack 播放头增量。暂停时应仍有管道输入、但释放音频焦点和播放器，播放头增量为零。`audioRouteTypes` 只记录前后台切换前后播放头实际推进时 Android 对应的输出设备类型，不记录名称、地址。设置静音失败时不启动播放。

如果系统切换输出设备等原因使 AudioTrack 失效，保留原有 PulseAudio 管道，继续按实时节奏消费数据，至少 250 ms 后在有前台焦点和非静音数据时重建输出，不重复发送可能只播放了一部分的数据块。`SessionChecks` 和 `BootChecks` 都会把已释放的 AudioTrack 交给输出函数，验证失败后用新轨道静音播放全零数据，`mutedFramesAfterOutputLoss` 必须至少为 12000。这项独立检查不请求焦点，不代表已发生真实蓝牙切换或可听播放。

下列测试需要空闲的已解锁手机和可访问 Jolla 的网络。日常桌面为 `org.sailfishos.nativedesktop`，两个回归构建共用独立的 `org.sailfishos.nativechecks`（Sailfish Native Test）。测试时只替换回归包，不读取或清空日常桌面的配置、图库和联系人。首次运行回归包需要正常完成其首次设置，然后退出。自检向应用自身发送双指交叉事件、用 `pacat` 送入短音频并在静音的 AudioTrack 上检查播放头、用旗鱼 `Connman 0.2` QML 组件读取默认路由及联网状态，与 Android 当前网络逐项比较，并从旗鱼 Qt 访问固定 HTTPS 地址、校验元数据。`cameracheck` 通过 Qt 的 `QCameraInfo`、`QCamera` 和 `QCameraImageCapture` 读取设备并检查加载、输出尺寸及卸载；JPEG 测试使用在临时目录生成的 8×6 纯色图，不拍照。`gallerycheck` 通过原版 `QtDocGallery` 模型读取该图的属性、解码像素并验证移出及重新加入时的更新。成功为 `INSTRUMENTATION_CODE: -1`。

有可用视频规格时，`cameracheck` 在临时目录接入独立的测试 socket，用真实 Qt 录像控件验证无预览、请求拒绝、取消、静音开始、停止和切回拍照。`SessionChecks` 仅生成预览数据和红、绿、蓝色块及角标，将画面送到 Android `MediaRecorder` 编码表面，核对唯一视频轨、尺寸、旋转、时长及首尾附近两帧颜色。`gallerycheck` 核对视频元数据、首帧、文件移出与恢复及损坏文件过滤。然后仪器在默认桌面布局上解锁、进入原版图库，通过应用自身的 `PixelCopy` 检查分类、视频网格和全屏封面。视频自检需要保持默认壁纸和两行启动器布局，使用临时图库，不把生成的媒体写入日常版。点击原版播放键后依次检查绿色、蓝色、绿色和旋转后的角标，再操作重播、暂停、继续。确认同时有 `SFOS_VIDEO_CHECK`、`video=synthetic`、`galleryUi` 和 `movieUi` 输出。静音短片不验证相机传感器、Camera2 多路流、录音、音画同步或持续帧率。

支持录像时，Qt 自检也会触发一次隔离的 `QCameraImageCapture` 快门请求，检查曝光与保存信号顺序、私有路径、合成 JPEG 的像素和图库读取。若同一测试镜头支持指定区域，另检查归一化坐标、对焦区域、锁定、解锁和失败状态。确认 `SFOS_STILL_CHECK=synthetic-jpeg-readback` 和适用时的 `SFOS_FOCUS_CHECK=synthetic-lock-unlock-failure`。这些结果不代表实拍、光学合焦或真实曝光。

`movieTiming` 报告首次播放的画面抽样。合成片中每帧包含 8 位编号及其逐位反码。先从 MP4 解码出全部实际保留的编号，再用 `PixelCopy` 从原版图库所在的 SurfaceView 读回编号；与封面相同的第一帧单列，不当作运动。后续帧号必须来自成片且递增，抽样覆盖须至少 90%、末尾至多差一帧、相邻不同帧的观测间隔须小于 100 ms。首次运动从播放键抬起返回开始计时。它包含抽样开销，不等于显示器扫描时间，也不把 30 帧/秒的编码请求当成实测帧率。

```sh
python3 android/build-probe.py --quick android/.probe-build/desktop --device-tests
adb install -r android/.probe-build/sailfish-native-checks.apk
adb shell am start -W -n org.sailfishos.nativechecks/org.sailfishos.nativequick.QuickActivity
# 首次设置和手势配置完成后按返回键退出回归桌面。
adb shell am instrument -w org.sailfishos.nativechecks/org.sailfishos.nativequick.SessionChecks
```

`SessionChecks` 还会在异常恢复后的新会话里检查两个新增的原版程序：从 Components 进入 Slider，拖动后比较滑块的位置；滑回桌面，再从 Tutorial 点击 Start 进入第一课。分别查找 `components` 和 `tutorial` 结果。教程中的教学画面不是桌面、电话、锁屏或其他系统功能的验收证据。

### 独立无窗口启动检查

普通包和无窗口自检使用同一份会话准备代码。自检包为单独的 `org.sailfishos.nativeboot`，只有仪器入口，没有 Android Activity。它要求宿主已安全解锁且屏幕亮着，仅向自己的私有 Wayland 会话发送触摸包；不采集 Android 屏幕、不打开相机和麦克风、不请求蓝牙或音频焦点。首次启动等待原版向导自行正常退出并产生完成标记。需要用户选择时自检失败，不自动接受条款或填入账户。随后验证应用列表、组件滑块、教程第一课和会话退出。无窗口包单独附带 `alarmcheck`，仅在临时 `alarm-test` 目录、私有用户及设备总线中运行。时间服务使用这次测试专属的空事件目录。检查原版 `Nemo.Alarms` 保存一个禁用的闹钟，重建模型确认标题、时间、状态和 ID，删除后再次重建确认列表为空。成功为 `alarm=disabled save, model reload and deletion verified`。不设置 Android 闹钟，不要求麦克风，也不验证定时唤醒或响铃。帧数及耗时来自应用私有缓冲区，不能替代前台显示时序和硬件验收。

```sh
python3 android/build-probe.py --quick android/.probe-build/desktop --boot-test
adb install -r android/.probe-build/sailfish-native-boot-test.apk
adb shell am instrument -w org.sailfishos.nativeboot/org.sailfishos.nativequick.BootChecks
```

首次运行应核对 `firstStart=true`、`wizard=true`、`wizardExited=true`，且只在向导已有正常完成标记后才开始应用操作。后续运行检查正常锁屏。两者都需要 `components`、`tutorial`、`frames` 和 `INSTRUMENTATION_CODE: -1`。如果安装尚未完成、宿主未解锁、向导等待人工操作或 UI 校验失败，不计入启动验收。

无窗口包默认不发起联网探测。需要验证当前网络时，按 Android 已选择的默认网络运行下列其中一条。二者都不会申请切换网络、绑定接口或开启移动数据；不匹配时在启动请求前失败。蜂窝检查会消耗少量移动流量。

```sh
adb shell am instrument -w -e transport wifi org.sailfishos.nativeboot/org.sailfishos.nativequick.BootChecks
adb shell am instrument -w -e transport cellular org.sailfishos.nativeboot/org.sailfishos.nativequick.BootChecks
```

检查 `ConnMan`、`HTTPS`、`transfer` 和 `INSTRUMENTATION_CODE: -1`。两个仪器包共用旗鱼 Qt 请求、域名解析、证书、响应摘要、蓝牙空名单和电源状态检查。`transfer` 记录请求期间该 Android 应用身份下的收发字节增量，并核对默认网络及其类型未变，发现断网、被阻止或切换时判失败。这是应用合计流量，不是接口抓包，也不保证网络在测试期间没有其他流量。辅助蜂窝可用但默认仍是 Wi-Fi 时不能作为蜂窝传输证据。

### 桌面真机回归

在独立回归包中正常完成首次设置，在旗鱼的 Settings → Gestures 中关闭 Show hints and tips，正常退出后回到 Android 启动器。`test-device.py` 适用于本次校准的一加 13（1216×2640，使用默认桌面背景），在每次输入前检查前台应用。使用默认的四列三行布局、空白的私有联系人和图库、时钟的闹钟页，连接已解锁的测试机，先退出桌面。脚本按图标特征定位十一个入口，遇到缺失或不唯一的图标会停止，不假定升级后的顺序。第一轮还会启动时钟、图库和联系人，使用原版键盘输入 `Test`、退格并取消编辑，再恢复原设置进程。五轮均检查退出清理。默认不打开相机；测试截图只放在新的本地目录，不要上传。

```sh
python3 android/build-probe.py --quick android/.probe-build/desktop --test-profile
adb install -r android/.probe-build/sailfish-native-profile.apk
python3 android/native-probe/quick/test-device.py SERIAL android/.probe-build/rounds
```

### 验证 Adreno 渲染

GPU 套件按 SHA-256 固定 Electron 41.0.0 的 ARM64 ANGLE、Mesa for Android Container 的 Turnip 27.0.0-devel-20261129-r1、Debian 13 ARM64 Vulkan 加载器及其依赖。只抽取所需库和头文件，不执行安装脚本。`build.sh` 用 `CC` 编译 EGL 适配库和测试程序（默认 `aarch64-linux-gnu-gcc`，Clang 交叉构建时另设 `CC=clang`）。跨机构建还要取回 `lib/libangle-wayland.so` 和 `tools/gpucheck`。GPU 套件内的软件渲染库与原套件相同。

运行下文无窗口检查。`gpucheck` 仅在 GPU 版 `--boot-test` 打包，选择物理 GPU，清除两种颜色、等待栅栏、读回并逐像素比较。`BootChecks` 另外核对首次成功交换 EGL 缓冲的进程号与实际 Lipstick 表面所有者一致，且 `GL_RENDERER` 含 ANGLE、Vulkan、Adreno。只有 Android 的 `GPU=...` 日志或 Vulkan 枚举成功都不算桌面 GPU 通过。

### 显示设置与手势

长按 Android 桌面的 **Sailfish Native → 设置**。默认使用整个竖屏窗口，可单独避开顶部状态栏和挖孔、底部导航及强制手势区。关闭全屏会同时避开两端，保留原来的单项选择。先保存旗鱼中的工作，再确认保存设置；改变有效布局后下次进入会重建会话。检查包与日常包分别保存配置。

Qt、Wayland、共享帧和触摸都按预览的实际像素尺寸工作。全屏时居中的摄像头挖孔会让主屏时钟移向左侧；其他应用的顶栏仍可能被遮挡。Android 保留强制手势，从底部手势区上方起滑展开应用列表。`test-device.py` 读取该机 `SFOS_BOUNDS` 区分六行与七行布局，屏蔽截图中的宿主栏位。混合应用测试使用上下避让、55 ms 原地按压，前台或活动时间意外改变时停止；旧的 360×720 计时不代表高清性能。

### 启动至可交互的计时

使用 `--device-tests` 仪器包，在上述默认布局和空闲设备上单独运行：

```sh
# 可在 -w 后加 -e display full、top、bottom、both 或 window，临时测试布局，不改保存的设置。
adb shell am instrument -w org.sailfishos.nativechecks/org.sailfishos.nativequick.StartupChecks
```

从测试进程发起 Activity 启动时开始，按 Android 单调时钟记录累计毫秒。测试只向自己的 `SurfaceView` 发送手势，通过 `PixelCopy` 识别锁屏、解锁后主屏、应用列表、设置和 WLAN 页，读回像素不写盘。不点击 WLAN 开关。它包含手势、应用加载和像素采样时间，不含 Android 创建测试进程的时间。要求 `INSTRUMENTATION_CODE: -1`，计时包与正常包按自检说明切换。

在 `-w` 后加 `-e display full -e scroll true` 可在设置页执行 8 次交替滚动，每次 800 ms，核实页面往返后再进入 WLAN。该手势直接放开，惯性会使列表落点变化；`-e scroll drag` 单独测拖动，移动 800 ms 后静止 180 ms 再放开，不改变位置断言。两种模式分别统计。报告中 `drag0` 至 `drag7` 为 `System.nanoTime()` 记录的移动起止，运行时需同步轮询对应 `SurfaceView` 的 `dumpsys SurfaceFlinger --latency`，防止历史记录被覆盖。`SFOS_UPLOAD_NS` 只量度 `glTexSubImage2D` 调用，不代表 GPU 执行完成。该模式不做每帧校验，不能替代按内容去重的长测。

Android 的最终二维合成不再要求深度缓冲，并请求短暂切到后台时保留 EGL 上下文。系统回收后仍从共享帧重建纹理。软件路径上的 Mesa 使用独立 GL 命令线程。桌面请求直接接收触摸。按下、首次移动、抬起和取消立即唤醒，连续移动每 8 ms 最多额外唤醒一次，正常显示节拍仍可取走最新位置。计时包复制一份完整纹理快照，把校验和计算移出 GL 提交，复用快照前等上一次校验结束，保留原始提交时间和每一帧。

### 连续交互与资源采样

在无仪器代码的 `--test-profile` 回归包上运行 `python3 android/native-probe/quick/test-device.py SERIAL android/.probe-build/native-soak --soak`。在第五轮设置页面上下滚动 30 分钟，每次滚动后检查画面变化，至少 600 次。约每分钟检查进程集合、累计 CPU 时间、总 PSS（按比例分摊的内存）、电量、电池温度和热状态，结果保存在 `soak.jsonl`。失去前台、画面不响应、进程改变、过热或低电时停止。采样用 `/proc/<pid>/status` 中的 `Tgid` 检查 `ps` 返回的应用进程，避免把工作线程误认为第二个应用实例，仍检查独立进程重复和退出。另使用 `dumpsys meminfo`、`battery` 和 `thermalservice` 的本机输出格式，不等于逐帧监测；外接电源时不能做续航判断。

每次滑动前后还从目标 `SurfaceView` 读取实际显示时间，保存为 `swipes.jsonl`，若历史记录覆盖、缺失或顺序错误则失败。原始窗口可能包含触摸前的上一段动画。无仪器包没有触摸时间戳，不能把每个间隔都归因为卡顿，也不能假定它们只是等待。

在 `--device-tests` 回归包上可同时跑长测和手势计时。原始显示间隔和以按下为起点的画面变化间隔会同时保留。离线检查将每次内容变化与原始显示记录逐项对齐，分别报告横跨按下的间隔和按下后的间隔；按下后实际显示间隔、内容变化间隔或首次响应达到 100 ms 时检查失败。

```sh
python3 android/native-probe/quick/test-device.py SERIAL android/.probe-build/native-paired --soak --timings
python3 android/native-probe/quick/timings.py --verify-soak android/.probe-build/native-paired
```

### 十一应用混合回归

`--mixed` 必须使用 `--device-tests`，沿用上述屏幕、默认布局和空白测试数据要求；相机初始为拍照模式。每轮循环执行 48 个动作：从列表进入时钟、图库、联系人、相机、组件库、教程、商店、电话、消息、浏览器、设置并滑回封面，切换秒表和闹钟，通过联系人菜单新建、逐键输入、退格并取消，切换录像和拍照模式，进入滑块页、拖动并滑回。每次会话退出前还会重新打开列表、进入教程、点击 Start 并核对第一课；教程内的教学手势不代替真实桌面操作。只操作隔离回归包，检查宿主禁止打开镜头的标记，不点击快门，不保存联系人。按键可以只产生一帧变化，此时只有首次响应，没有帧间隔。滚动和转场仍至少需要两个变化帧。

```sh
python3 android/native-probe/quick/test-device.py SERIAL android/.probe-build/native-mixed --mixed --soak
python3 android/native-probe/quick/timings.py --verify-mixed android/.probe-build/native-mixed
```

去掉 `--soak` 只跑五轮，共 255 个应用动作。加上它会在第五轮十一个应用均打开后，再连续切换和操作至少 30 分钟、20 个完整循环，每轮检查 26 个进程、画面、温度与内存。`actions.jsonl` 保留每个动作的原始显示间隔、触摸标记和内容变化，`mixed.jsonl` 记录长测资源采样，`timings.json` 在每次完成桌面动作后更新，六种桌面动作也保留手势前的参考点和原始显示间隔 `display_intervals_ms`。如果一次动作中检测到多次按下，在分析显示时间前就停止。离线检查逐帧匹配桌面和应用的显示时间，核对每轮应用动作顺序、长间隔和总时长；旧版桌面记录没有原始间隔时会单独提示。首次变化或起于手指抬起前的间隔达到 100 ms 会失败。抬起后所有长间隔仍计入总数、分位数和最大值，须逐项核对，不能凭测试退出码判定所有动画流畅。

只在计时包中额外记录 Silica 光标定时器、时钟页面的时间变化信号，以及状态栏时钟可见时的文字变化信号（`STATUS`）。`timer_events` 记录长间隔中收到的事件种类和到下次显示的毫秒数。它不改变定时器周期，不扣减间隔；信号和显示时间相关不等于已证明唯一原因。没有相应信号时保留未归因记录。旧五应用记录仍可离线验证，结果明确标注覆盖的应用数。

### 原生桌面显示计时

用 `--device-tests` 构建并安装测试包，退出已有会话后运行：

```sh
python3 android/native-probe/quick/timings.py
python3 android/native-probe/quick/test-device.py SERIAL android/.probe-build/native-timing --timings
```

只有正常打开 `--device-tests` 测试包而未运行仪器自检时，才记录触摸按下、抬起时间和每次绘制的纹理校验值。重用缓存纹理时沿用其校验值；日志不含触点坐标或原始帧。脚本仅查询目标 `SurfaceView` 的 `dumpsys SurfaceFlinger --latency`，以请求时间匹配最近一次绘制，按实际显示时间计算相邻不同源图像的间隔。对每个手势单独计算，不拼接手势间等待，不剔除窗口内长间隔。缺少手势前参考帧、时间戳缺失或截断时判失败。除解锁、列表、设置和滑回外，还测设置页向上、向下滚动。输出 `timings.json` 以及每组的中位数、95 分位和最大值。所有至少 100 ms 的间隔同时记录在 `long_gaps`，其中 `body_changed` 表示顶端 48 行以外是否有变化，`center_changed` 表示顶端 48 行和最右 6 列以外是否有变化。这些字段仅用于区分状态栏、滚动指示器和内容变化，不影响整帧校验值、计数、分位数或最大间隔。

计时包在内存中保留前一次上传的纹理。上传间隔达到 80 ms 时比较前后纹理，同格式且前一帧校验值和实际显示序列匹配时，在长间隔记录中附带变化范围的宽高 `area`（逻辑像素）。未匹配不猜测位置或大小。不会记录原始纹理或变化位置。

`release_ms` 为实测按下到抬起的时间差。`regions` 为每个相邻内容变化间隔记录一个区域标记：`C` 表示中央区域发生变化，`R` 表示中央未变而右侧发生变化（顶端也可能变化），`S` 表示只变了顶端。长测离线核对以间隔起点在抬起前还是抬起后分组，另列达到 45 ms 的区域分布。跨抬起的间隔全部计入前一组。区域和触摸分组只辅助诊断，不改变整帧统计或 100 ms 检查；旧记录缺少抬起标记时不做这一分组。

此方法依赖一加 13 的图层命名和时间戳行为。源图像使用 CRC32 区分，可能有碰撞；匹配基于同一设备的单调时钟，不是硬件帧 ID。按下到下一次内容变化包含手势识别时间，不能证明因果或页面就绪。校验和日志有成本，比较优化前后应保持测试包、刷新率和工作负载一致，测完可用 `--test-profile` 无仪器版本替换回归包。

## 绘制与验收

1. Android 的显示节拍唤醒独立通信线程，最多保留一个待绘制请求。停止显示时暂停请求，恢复时取消旧的拖动。
2. 原生 `QQuickWindow` 和 `QQmlEngine` 负责 `Main.qml` 的布局、动画、绑定和 `MouseArea`。`QQuickRenderControl` 窗口不创建 Linux GL 上下文。测试专用渲染器只输出实心、轴对齐的矩形、圆角和颜色；它不是通用 Qt 场景图渲染器。
3. Android 在 GLES 3 的 `Surface` 上绘制这些图元。动画不做 CPU 像素回读或 GPU 帧拷贝，也没有 AHardwareBuffer 槽位需要交还。记录的 `p95_ms` 是每 600 个 Android 绘制回调之间的第 95 百分位间隔，不能等同于实际屏幕帧率或 Lipstick 的性能。
4. 第二个进程用旗鱼的 Qt Wayland 插件和 `QBackingStore` 在 CPU 上画 360×56 的信息栏，经私有 Wayland socket 提交给 `QWaylandCompositor`。`libsfosshm.so` 只接受共享内存缓冲。Qt 5.6 内置的临时文件模板指向不可用的 `/tmp`，制备时把该模板等长替换为会话私有目录下的相对路径。信息栏仅在提交或 GL 上下文重建时上传 80,640 字节；这是一次纹理上传，不是零拷贝或 GPU 客户端。`SFOS_WAYLAND_COMMIT` 和 `SFOS_WAYLAND_UPLOAD` 应成对出现，首次绘制后底部显示客户端的文字。
5. 检查左上红标、右下蓝标、黄色圆点横向往返。拖动青色圆环，按下转红，松开复原，坐标与手指对齐。连续运行 10 分钟，切换后台再返回 10 次，检查动画与触控、`glError`、父子进程以及 `dumpsys meminfo` 中的 EGL 和 GL 占用。退出后检查无遗留子进程。

纯 Java 协议检查：

```sh
javac -encoding UTF-8 --release 17 -d android/.probe-build/test-classes android/native-probe/quick/java/QuickFrame.java android/tests/org/sailfishos/nativequick/BootPixels.java android/tests/org/sailfishos/nativequick/QuickFrameTest.java
java -ea -cp android/.probe-build/test-classes org.sailfishos.nativequick.QuickFrameTest
javac -encoding UTF-8 --release 17 -d android/.probe-build/test-classes android/native-probe/quick/java/FocusRegion.java android/tests/org/sailfishos/nativequick/FocusRegionTest.java
java -ea -cp android/.probe-build/test-classes org.sailfishos.nativequick.FocusRegionTest
javac -encoding UTF-8 --release 17 -cp "$ANDROID_HOME/platforms/android-36/android.jar" -d android/.probe-build/test-classes android/native-probe/quick/java/BluetoothProfiles.java android/tests/org/sailfishos/nativequick/BluetoothProfilesTest.java
java -ea -cp "android/.probe-build/test-classes:$ANDROID_HOME/platforms/android-36/android.jar" org.sailfishos.nativequick.BluetoothProfilesTest
```
