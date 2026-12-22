# Sailfish OS 5.2.0.22 系统服务覆盖清单

基于锁定镜像 `sailfishos-vince-release-5.2.0.22-devel-20261030.zip` 提取的 263 份服务定义清单（118 个 systemd 系统 unit、69 个 systemd 用户 unit、58 个会话 D-Bus 服务文件、18 个设备 D-Bus 服务文件；大量条目互为同一服务的 D-Bus/unit 映射或按需启动，并非 263 个常驻进程）。

当前 APK 在未 root 的 Android 15（SELinux Enforcing）下采用私有进程编排与双私有 D-Bus 总线，不含完整 `systemd`。

## 1. 已运行的原版旗鱼服务（常驻或会话内启动）

| 服务 / 进程 | 总线名 | 来源 / 状态 |
|---|---|---|
| `dbus-daemon`（会话 + 设备） | `org.freedesktop.DBus` | 原版二进制，双私有 Unix socket，会话总线支持受限按需激活 |
| `lipstick` | `org.nemomobile.lipstick` / `org.nemomobile.compositor` / `org.freedesktop.Notifications` | 原版 ARM64 合成器，通过 ANGLE/Vulkan 在 Adreno 830 渲染 |
| `maliit-server` | `org.maliit.server` / `com.jolla.keyboard` | 原版虚拟键盘服务，按需在首个应用启动时拉起 |
| `dconf-service` | `ca.desrt.dconf` | 原版配置守护进程 |
| `timed` | `com.nokia.time` | 原版时间与闹钟守护进程 |
| `profiled` | `com.nokia.profiled` | 原版情景模式与铃声音量服务 |
| `ofonod` (`--plugin=sailfish_access`) | `org.ofono` | 原版进程，返回空调制解调器列表（蜂窝基带由 Android 宿主接管） |
| `mission-control-5` | `org.freedesktop.Telepathy.AccountManager` / `MissionControl5` | 原版 Telepathy 账户管理服务 |
| `commhistoryd` | `org.nemomobile.CommHistory` | 原版通信记录服务（接入私有联系人库） |
| `voicecall-manager` | `org.nemomobile.voicecall` | 原版通话管理服务（无语音供应商，不发起真实通话） |
| `pulseaudio` | Unix socket | 原版音频守护进程，经 pipe-sink 桥接至 Android `AudioTrack` |

## 2. 已集成的原版按需激活服务（D-Bus On-Demand）

| 服务 / 进程 | 总线名 | 行为与验证说明 |
|---|---|---|
| `fileoperationsd` | `org.nemomobile.FileOperations` | 会话总线 `<servicedir>` 按需激活，闲置后按原版 linger 定时器自动退出；**不计入常驻进程数**。已通过私有临时目录验证按需拉起、所有者 PID、内省接口及 `Copy`/`Rename`/`Delete`。 |
| `signond`（+ `signonpluginprocess` / `liboauth2plugin` / `libpasswordplugin`） | `com.google.code.AccountsSSO.SingleSignOn` | 会话总线 `<servicedir>` 按需激活（符号链接 `signond-bin` 让出 `$XDG_RUNTIME_DIR/signond/` socket 目录）；通过静态跳板 `signonpluginwrap` 挂载 glibc `signonpluginprocess` 加载原版 `oauth2` / `password` 插件。配合 `accounts.zip`（Jolla provider/service/UI、SSU 配置、设备标识与 `storedkeys.ini`），日常版持久化到私有 `.config/{libaccounts-glib,signond}`，测试包严格隔离在临时目录。 |

## 3. Android 宿主桥接的最小 D-Bus 等价实现

| 总线名 | 实现位置 | 说明 |
|---|---|---|
| `com.nokia.mce` | `session.cpp` (`Display`) | 桥接 Android 屏幕可见性、电量/充电状态与亮度配置 |
| `org.nemomobile.devicelock` | `keyguard.cpp` | 桥接 Android 安全锁屏状态 |
| `net.connman` | `connman.h` + `HostNetwork.java` | 桥接 Android Wi-Fi / 蜂窝网络只读路由状态，切换跳回 Android 系统面板 |
| `org.bluez` | `bluez.h` + `HostNetwork.java` | 桥接 Android 蓝牙只读状态，配对与连接由 Android 管理 |
| `org.freedesktop.PackageKit` | `packages.h` | 只读查询已安装应用（含 11 个内置系统应用、合并的 MeeCalc 及已安装的本地 RPM） |
| `org.freedesktop.Tracker3.Miner.Files` | `pictures.cpp` + `HostVideos.java` | 私有图库图片/视频索引 |

## 4. 下一批可评估的用户空间候选服务

| 候选服务 | 总线名 | 现状与前置条件 |
|---|---|---|
| `ambienced` | `com.jolla.ambienced` | 当前桌面壁纸由 `HomeWallpaperLoader.qml` 兜底加载默认氛围图；集成后需核对 SQLite 氛围库与 dconf 写入边界。 |
| `contactsd` | 进程服务 | 当前已通过 `contacts-init` + `libsfoscontacts.so` 支撑联系人/消息/电话；集成 `contactsd` 需评估同步插件与 `buteo` 依赖。 |
| `thumbnaild` | `org.nemomobile.Thumbnailer` | 按需缩略图守护进程；当前视频封面由宿主侧生成，接入前需确认只读私有相册范围。 |
| `nemo-transfer-engine` | `org.nemo.transferengine` | 分享与传输历史记录服务；接入前需确认插件与外部存储权限边界。 |
| `sailfish-homescreen-services` | `org.sailfishos.homescreen.ConnectionSelector` | 主屏连接选择与辅助服务；需避免与宿主网络面板重复弹窗。 |

## 5. 不适用于未 root Android 环境的系统/硬件守护进程

其余约 180+ 份清单属于以下类别，无法也不应在未 root Android 沙箱中直接启动：

- **systemd 生命周期与启动模板**：`systemd-*`、`mapplauncherd` `booster-*@.service`、`oneshot*`、`*-init-done.service`。
- **机型硬件与底层 HAL/Hybris 守护进程**：`droid-hal-init`、`wpa_supplicant`、`connmand`/`connman-vpnd`、`bluetoothd`/`obexd`、`sensorfwd`、`mce`（真机硬件版）、`ngfd`、`ohmd`、`droidmedia-flashlight`、`geoclue-hybris`、`udisks2`、`buteo-mtp`。
- **系统特权/沙箱/OTA 服务**：`polkitd`、`sailjaild`、`ssud`、`packagekitd`、`sailfish-osupdateservice`、`login1`/`hostname1`/`resolve1`、`crash-reporter-*`。
