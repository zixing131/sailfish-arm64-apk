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

## 绘制与验收

1. Android 的显示节拍唤醒独立通信线程，最多保留一个待绘制请求。停止显示时暂停请求，恢复时取消旧的拖动。
2. 原生 `QQuickWindow` 和 `QQmlEngine` 负责 `Main.qml` 的布局、动画、绑定和 `MouseArea`。`QQuickRenderControl` 窗口不创建 Linux GL 上下文。测试专用渲染器只输出实心、轴对齐的矩形、圆角和颜色；它不是通用 Qt 场景图渲染器。
3. Android 在 GLES 3 的 `Surface` 上绘制这些图元。动画不做 CPU 像素回读或 GPU 帧拷贝，也没有 AHardwareBuffer 槽位需要交还。记录的 `p95_ms` 是每 600 个 Android 绘制回调之间的第 95 百分位间隔，不能等同于实际屏幕帧率或 Lipstick 的性能。
4. 第二个进程用旗鱼的 Qt Wayland 插件和 `QBackingStore` 在 CPU 上画 360×56 的信息栏，经私有 Wayland socket 提交给 `QWaylandCompositor`。`libsfosshm.so` 只接受共享内存缓冲。Qt 5.6 内置的临时文件模板指向不可用的 `/tmp`，制备时把该模板等长替换为会话私有目录下的相对路径。信息栏仅在提交或 GL 上下文重建时上传 80,640 字节；这是一次纹理上传，不是零拷贝或 GPU 客户端。`SFOS_WAYLAND_COMMIT` 和 `SFOS_WAYLAND_UPLOAD` 应成对出现，首次绘制后底部显示客户端的文字。
5. 检查左上红标、右下蓝标、黄色圆点横向往返。拖动青色圆环，按下转红，松开复原，坐标与手指对齐。连续运行 10 分钟，切换后台再返回 10 次，检查动画与触控、`glError`、父子进程以及 `dumpsys meminfo` 中的 EGL 和 GL 占用。退出后检查无遗留子进程。

纯 Java 协议检查：

```sh
javac -encoding UTF-8 --release 17 -d android/.probe-build/test-classes android/native-probe/quick/java/QuickFrame.java android/tests/org/sailfishos/nativequick/QuickFrameTest.java
java -ea -cp android/.probe-build/test-classes org.sailfishos.nativequick.QuickFrameTest
```
