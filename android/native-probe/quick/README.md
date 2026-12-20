# Sailfish Native 图形测试

这个独立 APK 不包含虚拟机。使用与原生进程测试相同的 Termux ARM64 glibc 2.44 和 Vince 5.2.0.22 的 Qt 5.6.3。应用不申请网络、存储或设备权限。编译工具与本地生成的运行库留在 `android/.probe-build/`。

## 构建

在仓库根目录执行。制备目录需要 Python 3.9+、`rpmfile`、`zstandard`、本地原始 Vince ZIP 和访问已锁定的 Jolla 仓库。C++ 编译可在 x86_64 Linux 上用 `g++-aarch64-linux-gnu` 与 `binutils` 完成；Android 打包沿用 `android/README.md` 的 SDK 与 JDK。不要合并不同版本的 Qt 头文件。

```sh
python3 android/native-probe/quick/prepare.py /path/to/sailfishos-vince-release-5.2.0.22-devel-20261030.zip android/.probe-build/m2
bash android/native-probe/quick/build.sh android/.probe-build/m2
python3 android/build-probe.py --quick android/.probe-build/m2
adb install -r android/.probe-build/sailfish-native-quick.apk
adb shell am start -W -n org.sailfishos.nativequick/.QuickActivity
adb logcat -s SailfishQuick
```

可在不同机器上制备、交叉编译、打包。复制完整制备目录，交叉编译后带回 `lib/quick`。制备脚本要求新的输出目录。仅使用自己编译的目录，目录中的 ARM64 文件将随 APK 运行。

## 绘制与验收

1. Android 的显示节拍唤醒独立通信线程，最多保留一个待绘制请求。停止显示时暂停请求，恢复时取消旧的拖动。
2. 原生 `QQuickWindow` 和 `QQmlEngine` 负责 `Main.qml` 的布局、动画、绑定和 `MouseArea`。`QQuickRenderControl` 窗口不创建 Linux GL 上下文。测试专用渲染器只输出实心、轴对齐的矩形、圆角和颜色；它不是通用 Qt 场景图渲染器。
3. Android 在 GLES 3 的 `Surface` 上绘制这些图元。动画不做 CPU 像素回读或 GPU 帧拷贝，也没有 AHardwareBuffer 槽位需要交还。记录的 `p95_ms` 是每 600 个 Android 绘制回调之间的第 95 百分位间隔，不能等同于实际屏幕帧率或 Lipstick 的性能。
4. 检查左上红标、右下蓝标、黄色圆点横向往返。拖动青色圆环，按下转红，松开复原，坐标与手指对齐。连续运行 10 分钟，切换后台再返回 10 次，检查动画与触控、`glError`、父子进程以及 `dumpsys meminfo` 中的 EGL 和 GL 占用。退出后检查无遗留子进程。

纯 Java 协议检查：

```sh
javac -encoding UTF-8 --release 17 -d android/.probe-build/test-classes android/native-probe/quick/java/QuickFrame.java android/tests/org/sailfishos/nativequick/QuickFrameTest.java
java -ea -cp android/.probe-build/test-classes org.sailfishos.nativequick.QuickFrameTest
```
