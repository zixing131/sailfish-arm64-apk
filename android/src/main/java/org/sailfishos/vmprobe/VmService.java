package org.sailfishos.vmprobe;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.net.ConnectivityManager;
import android.os.Binder;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.util.Log;

import org.json.JSONException;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

public final class VmService extends Service {
    private static final String TAG = "SailfishVm";
    final class LocalBinder extends Binder { VmService service() { return VmService.this; } }
    private final Handler main = new Handler(Looper.getMainLooper());
    private final HandlerThread inputThread = new HandlerThread("VmInput");
    private Handler input;
    private final Object move = new Object();
    private final StringBuilder history = new StringBuilder();
    private final Runnable notifyUi = this::refresh;
    private volatile QmpClient touchConnection;
    private volatile Process vm;
    private boolean shutdownSent;
    private File image;
    private SailfishActivity activity;
    GuestDisplay display = new GuestDisplay();
    boolean running;
    boolean virgl;
    volatile boolean stopping, preparing, ready;
    private int guestHeight;

    @Override public void onCreate() {
        super.onCreate();
        image = new File(getFilesDir(), "sailfish");
        inputThread.start();
        input = new Handler(inputThread.getLooper());
    }
    @Override public Binder onBind(Intent intent) { return new LocalBinder(); }
    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        if (running) return START_NOT_STICKY;
        var manager = getSystemService(NotificationManager.class);
        manager.createNotificationChannel(new NotificationChannel("vm", "旗鱼虚拟机", NotificationManager.IMPORTANCE_LOW));
        var open = PendingIntent.getActivity(this, 0, new Intent(this, SailfishActivity.class), PendingIntent.FLAG_IMMUTABLE);
        startForeground(1, new Notification.Builder(this, "vm").setSmallIcon(android.R.drawable.ic_media_play)
            .setContentTitle("Sailfish VM 正在运行").setContentText("点此返回虚拟机，退出前请正常关机")
            .setContentIntent(open).setOngoing(true).build());
        virgl = intent != null && intent.getBooleanExtra("virgl", false);
        guestHeight = intent == null ? 960 : intent.getIntExtra("height", 960);
        preparing = !image.exists();
        ready = false;
        running = true;
        synchronized (history) { history.setLength(0); }
        print(preparing ? "正在展开内置 Sailfish 镜像，首次运行需要一些时间…" : "复用已有系统磁盘");
        refresh();
        new Thread(this::boot, TAG).start();
        return START_NOT_STICKY;
    }
    void bindScreen(SailfishActivity target) { activity = target; refresh(); }
    void unbindScreen(SailfishActivity target) {
        if (activity != target) return;
        activity = null;
        display.attach(null);
        touch(new TouchSlots(), false);
    }
    private void print(String line) {
        Log.i(TAG, line);
        synchronized (history) {
            history.append(line).append('\n');
            if (history.length() > 16000) history.delete(0, history.length() - 12000);
        }
        if (!main.hasCallbacks(notifyUi)) main.postDelayed(notifyUi, 200);
    }
    void refresh() {
        if (activity == null) return;
        String log;
        synchronized (history) { log = history.toString(); }
        activity.update(this, log);
    }
    private String dnsOptions() {
        var cm = getSystemService(ConnectivityManager.class);
        var props = cm.getLinkProperties(cm.getActiveNetwork());
        if (props != null && !props.isPrivateDnsActive()) {
            for (var dns : props.getDnsServers()) if (dns instanceof java.net.Inet4Address)
                return " sfosdns=" + dns.getHostAddress();
        }
        return "";
    }

    private void boot() {
        Process process = null;
        File work = null;
        try {
            if (preparing) {
                try (var stream = getAssets().open("sailfish.zip", android.content.res.AssetManager.ACCESS_STREAMING)) {
                    SailfishImage.importZip(stream, image);
                }
                preparing = false;
                print("内置镜像安装完成，后续启动使用私有磁盘。");
            }
            print(virgl ? "正在检测 VirGL，等待客体 GPU 自检…" : "正在启动 ARM64 Sailfish（软件渲染）…");
            work = Files.createTempDirectory(getCacheDir().toPath(), "vm-").toFile();
            File initrd = new File(work, "phone.cpio.gz");
            try (var output = Files.newOutputStream(initrd.toPath());
                 var phone = getAssets().open("phone-overlay.cpio.gz")) {
                Files.copy(new File(image, "initramfs.cpio.gz").toPath(), output);
                byte[] overlay = new byte[4096];
                for (int size; (size = phone.read(overlay)) != -1;) output.write(overlay, 0, size);
            }
            if (virgl) {
                try (var mesa = getAssets().open("virgl.cpio.gz");
                     var output = Files.newOutputStream(initrd.toPath(), java.nio.file.StandardOpenOption.APPEND)) {
                    byte[] chunk = new byte[65536];
                    for (int n; (n = mesa.read(chunk)) != -1;) output.write(chunk, 0, n);
                }
            }
            var app = getApplicationInfo();
            String core = virgl ? "libqemu_virgl.so" : "libqemu_probe.so";
            var command = new ProcessBuilder(new File(app.nativeLibraryDir, core).getPath(),
                // Avoid emulating wide SVE/SME instructions selected by guest libc on a TCG CPU.
                "-machine", "virt,gic-version=2", "-cpu", "max,sve=off,sme=off", "-accel", "tcg,thread=multi,tb-size=256",
                "-smp", "4", "-m", "2560", "-nodefaults", "-display", "dbus,p2p=on,audiodev=sound" + (virgl ? ",gl=es" : ""), "-monitor", "none",
                "-qmp", "unix:qmp.sock,server=on,wait=off",
                "-device", (virgl ? "virtio-gpu-gl-pci" : "virtio-gpu-pci") + ",xres=540,yres=" + guestHeight, "-device", "virtio-multitouch-pci",
                "-netdev", "user,id=net0,ipv6=off", "-device", "virtio-net-pci,netdev=net0,romfile=",
                "-audiodev", "dbus,id=sound,out.frequency=48000,out.channels=2,out.format=s16",
                "-device", "virtio-sound-pci,audiodev=sound",
                "-serial", "stdio", "-no-reboot", "-kernel", new File(image, "Image").getPath(),
                "-initrd", initrd.getPath(),
                "-drive", "file=" + new File(image, "rootfs.ext4").getPath() + ",format=raw,if=none,id=rootdisk",
                "-device", "virtio-blk-pci,drive=rootdisk", "-append",
                "console=ttyAMA0 rdinit=/sfos-phone-init systemd.unified_cgroup_hierarchy=1 net.ifnames=0 systemd.show_status=auto" + dnsOptions());
            command.directory(work).redirectErrorStream(true);
            command.environment().put("LD_LIBRARY_PATH", app.nativeLibraryDir + ":" + app.sourceDir + "!/qemu-libs");
            command.environment().put("HOME", work.getPath());
            command.environment().put("TMPDIR", work.getPath());
            process = command.start();
            final Process running = process;
            vm = running;
            main.post(() -> { if (vm == running && stopping) poweroff(running); });
            File directory = work;
            if (virgl && new File(app.nativeLibraryDir, "libsfos_gpu.so").isFile()) {
                var target = display;
                new Thread(() -> GpuFrames.listen(new File(directory, "gpu.sock"), running, target), "VmGpu").start();
            }
            new Thread(() -> display(directory, running), TAG + "Display").start();

            boolean poweredOff = false;
            try (var reader = new BufferedReader(new InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
                for (String line; (line = reader.readLine()) != null;) {
                    if (line.contains("SAILFISH_DESKTOP_READY") || line.contains("SAILFISH_SETUP_STARTED")) ready = true;
                    poweredOff |= line.contains("reboot: Power down");
                    print(line);
                }
            }
            int code = process.waitFor();
            print(code == 0 && poweredOff ? "客体已正常关机" : "虚拟机异常退出，退出码：" + code);
        } catch (IOException | InterruptedException e) {
            print("启动失败：" + e.getMessage());
        } finally {
            if (process != null && process.isAlive()) process.destroy();
            touchConnection = null;
            vm = null;
            if (work != null) {
                new File(work, "gpu.sock").delete();
                new File(work, "qmp.sock").delete();
                new File(work, "phone.cpio.gz").delete();
                work.delete();
            }
            main.post(() -> {
                running = false;
                preparing = false;
                stopping = false;
                shutdownSent = false;
                display.attach(null);
                display = new GuestDisplay();
                refresh();
                stopForeground(STOP_FOREGROUND_REMOVE);
                stopSelf();
            });
        }
    }

    private void display(File work, Process running) {
        File path = new File(work, "qmp.sock");
        try {
            for (int n = 0; n < 150 && !path.exists() && running.isAlive(); n++) Thread.sleep(100);
            if (!running.isAlive()) return;
            try (var qmp = new QmpClient(path); var bus = qmp.openDisplay()) {
                var video = bus.register(false);
                GuestDisplay output = display;
                new Thread(() -> {
                    try (video) { video.listen(true, output); }
                    catch (IOException | RuntimeException e) { report(running, "显示", e); }
                }, "VmVideo").start();
                touchConnection = qmp;
                try {
                    var sound = bus.register(true);
                    new Thread(() -> {
                        try (sound; var audio = new GuestAudio()) { sound.listen(false, audio); }
                        catch (IOException | RuntimeException e) { report(running, "音频", e); }
                    }, "VmAudio").start();
                } catch (IOException e) { report(running, "音频", e); }
                bus.listen(false, (method, data, fd) -> {});
            }
        } catch (IOException | JSONException | InterruptedException | RuntimeException e) {
            if (vm == running) touchConnection = null;
            report(running, "虚拟机连接", e);
        }
    }

    private void report(Process process, String what, Exception e) {
        if (process == vm && process.isAlive() && !stopping) {
            Log.e(TAG, what, e);
            print(what + "异常：" + e);
        }
    }
    void touch(TouchSlots points, boolean moving) {
        QmpClient connection = touchConnection;
        if (connection == null) return;
        if (moving) input.removeCallbacksAndMessages(move);
        input.postDelayed(() -> {
            if (connection != touchConnection) return;
            try { connection.touch(points); }
            catch (IOException | JSONException e) { Log.w(TAG, "触控发送失败", e); }
        }, moving ? move : null, 0);
    }
    void requestPoweroff() {
        if (!running || stopping || preparing) return;
        stopping = true;
        refresh();
        print("已请求关机，正在等待客体同步磁盘…");
        Process process = vm;
        if (process != null) poweroff(process);
    }
    private void poweroff(Process process) {
        if (shutdownSent) return;
        shutdownSent = true;
        new Thread(() -> {
            try {
                process.getOutputStream().write("SAILFISH_VM_POWEROFF\n".getBytes(StandardCharsets.US_ASCII));
                process.getOutputStream().flush();
                if (!process.waitFor(45, TimeUnit.SECONDS)) print("客体未响应关机请求，可以重试");
            } catch (IOException | InterruptedException e) {
                print("关机请求失败：" + e.getMessage());
            } finally {
                main.post(() -> { if (vm == process && process.isAlive()) { shutdownSent = false; stopping = false; refresh(); } });
            }
        }, TAG + "Stop").start();
    }
    @Override public void onDestroy() {
        inputThread.quitSafely();
        main.removeCallbacks(notifyUi);
        super.onDestroy();
    }
}
