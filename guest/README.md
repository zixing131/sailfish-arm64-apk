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

Windows 上可通过 GitHub Actions 手动运行 [验证 ARM64 Sailfish 串口启动](../.github/workflows/validate-arm64-guest.yml)，由 ARM64 Linux runner 构建和执行。工作流只显示日志，不上传包含 Jolla RPM 的镜像。

1. `build-stage2-rootfs.sh` 核对仓库签名公钥和索引的 SHA-256，用 `zypper` 把最小系统安装到新目录。在制镜时初始化 Sailfish 兼容的 NDB 格式 RPM 数据库，并用客体 RPM 验证数据库，生成 `packages.tsv` 和 `rootfs.ext4`。
2. `virt_fixture.py` 和安卓探针共用固定校验值的 ARM64 内核。串口变体只打包 virtio 磁盘和 ext4 驱动；启动后挂载 `/dev/vda`，交给磁盘上的 Sailfish systemd。
3. `test-stage2-boot.py` 用临时差分启动，不修改原磁盘。只有串口按顺序出现根分区挂载、Sailfish 就绪和内核关机记录，且 QEMU 正常退出，才算通过。`SAILFISH_STAGE2_READY` 同时要求系统版本、ARM64 架构、ext4 根分区、cgroup v2 和 RPM 数据库检查通过。详细日志在 `guest-work/serial.log`。

## 当前验证范围

已检查签名元数据、ARM64 内核格式、initramfs 驱动装载顺序，以及判断串口通过与失败的条件；Windows 本机没有执行 ARM64 RPM 安装和完整 QEMU 引导。当前镜像脚本未接入 Lipstick 图形会话。串口跑通后再加 Qt、Mesa 和桌面服务，验证锁屏、输入和设置应用；旧会话依赖的 cgroup v1 接口需要另外检查，串口的 cgroup v2 通过不能代替桌面验证。
