# 阶段 2：启动 ARM64 Sailfish 客体

第一步只验证串口：用 Jolla 5.2.0.22 AArch64 RPM 构建独立的根文件系统，把它作为虚拟 ext4 磁盘交给 QEMU `virt`，由 Sailfish 的 systemd 担任 PID 1。不使用原 LiveCD 的 x86 二进制、Ubuntu 容器或手机刷机包。

## 构建并验证串口

本地制镜需要 ARM64 Linux。建议在 openSUSE Leap 16.0 ARM64 环境运行制镜脚本，需要 `bash`、`curl`、`python3`、`rpm`、`zypper` 和 `e2fsprogs`。安装 RPM 的操作需要构建机或构建容器内的 root，和手机权限无关。QEMU 启动检查不需要 root 或 KVM。

从仓库根目录操作；`guest-work` 必须是还不存在的目录。制镜失败时保留该目录用于检查日志，用新目录重试。

```sh
sudo bash guest/build-stage2-rootfs.sh guest-work
sudo chown "$(id -u):$(id -g)" guest-work
python3 guest/virt_fixture.py guest-work
python3 guest/test-stage2-boot.py guest-work
```

Windows 上可通过 GitHub Actions 手动运行 [验证 ARM64 Sailfish 虚拟机](../.github/workflows/validate-arm64-guest.yml)，由 ARM64 Linux runner 构建和执行。工作流只显示日志，不上传包含 Jolla RPM 的镜像。

1. `build-stage2-rootfs.sh` 核对仓库签名公钥和索引的 SHA-256，用 `zypper` 把最小系统安装到新目录。在制镜时初始化 Sailfish 兼容的 NDB 格式 RPM 数据库，并用客体 RPM 验证数据库，生成 `packages.tsv` 和 `rootfs.ext4`。
2. `virt_fixture.py` 和安卓探针共用固定校验值的 ARM64 内核。串口变体只打包 virtio 磁盘和 ext4 驱动；启动后挂载 `/dev/vda`，交给磁盘上的 Sailfish systemd。
3. `test-stage2-boot.py` 用临时差分启动，不修改原磁盘。只有串口按顺序出现根分区挂载、Sailfish 就绪和内核关机记录，且 QEMU 正常退出，才算通过。`SAILFISH_STAGE2_READY` 同时要求系统版本、ARM64 架构、ext4 根分区、cgroup v2 和 RPM 数据库检查通过。详细日志在 `guest-work/serial.log`。

## 构建桌面镜像

```sh
sudo bash guest/build-stage2-rootfs.sh --desktop guest-work
sudo chown "$(id -u):$(id -g)" guest-work
python3 guest/virt_fixture.py --desktop guest-work
python3 guest/test-desktop-boot.py guest-work
python3 guest/pack-image.py guest-work sailfish-5.2.0.22-arm64.zip
```

`--desktop` 加入 Lipstick、软件 Mesa、Qt EGLFS 和虚拟触摸屏驱动。桌面使用 QEMU 的 540×960 首选显示模式，不连接鼠标。串口关机通道只响应固定指令，不提供登录 shell。启动检查使用临时磁盘差分，确认 Lipstick 进程和 Wayland 套接字存在、显卡输出有像素内容，随后从客体正常关机。

## 复测 APK 内置的旧桌面盘

部分旧磁盘的默认输出是 800×600，Android 会在启动时临时挂载竖屏配置。将可信的完整 APK 中 `assets/sailfish.zip` 解到新的 `guest-work` 目录，并取出同一 APK 中的 `assets/phone-overlay.cpio.gz`。在 Linux 上运行：

```sh
python3 guest/test-desktop-boot.py --phone-overlay phone-overlay.cpio.gz guest-work
```

此模式和 Android 一样叠加手机启动归档和当前版本的 `/sfos-phone-init`，额外要求出现 `SAILFISH_PHONE_CONFIG=active`。仍用 `-snapshot`，严格检查 540×960 非黑画面与正常关机。这里测试的是软件渲染，不代替手机上的 VirGL 测试。

## 在 x86_64 Linux 上为桌面盘添加旗鱼应用

输入限于本项目 **5.2.0.22 的干净初始镜像**（含 `sailfish` 软件源和 zypper）及匹配的 `phone-overlay.cpio.gz`，不要使用已运行过的个人磁盘。需要 Python 3、支持 `virt` 的 `qemu-system-aarch64`、约 8 GiB 空闲空间和访问 Jolla 的网络。无需在宿主挂载文件系统或注册 ARM64 二进制处理器。

```sh
python3 guest/expand-desktop.py guest-work phone-overlay.cpio.gz desktop-apps
python3 guest/test-desktop-boot.py --phone-overlay phone-overlay.cpio.gz --first-boot desktop-apps
python3 guest/pack-image.py desktop-apps sailfish-apps-arm64.zip
```

首次启动停在语言选择界面是正常现象。`--first-boot` 单独检查向导进程标记 `SAILFISH_SETUP_STARTED`、竖屏输出与关机，不代表已通过 Lipstick 桌面检查。默认检查仍要求 `SAILFISH_DESKTOP_READY`。

脚本要求新的输出目录，在磁盘副本上启动一次性制镜环境。它使用客体的 RPM 数据库和 zypper，检查 Jolla 公钥、系统源和应用源的索引摘要，安装 `patterns-sailfish-applications`、`patterns-sailfish-store-applications` 和键盘布局。安装后检查 RPM 数据库与关键应用，卸载磁盘并正常关机才发布 `rootfs.ext4`。构建日志在 `desktop-apps/provision.log`；失败时 `.partial` 不可打包。生成的 APK 仍用原版 initramfs 和 systemd，不会在手机上安装 RPM。应用包不等于实体相机、电话、定位或商店账号已经接入。

## 当前验证范围

[ARM64 CI 串口](https://github.com/zixing131/sailfish-arm64-apk/actions/runs/48799729073)和 [此前的横屏 Lipstick 显示及关机](https://github.com/zixing131/sailfish-arm64-apk/actions/runs/48813278317)均已通过；新竖屏桌面和触摸事件已在一加 13 的 APK 中实测。Lipstick 仍报告旧 cgroup v1 路径和可选组件的警告；输出有画面不等于设置应用、触控和磁盘持久化已经验收。
