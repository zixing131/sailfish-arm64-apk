package org.sailfishos.vmprobe;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.system.ErrnoException;
import android.system.Os;

import org.json.JSONException;

import java.io.DataInputStream;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.UUID;

// QEMU Display1 的点对点连接，不依赖系统总线。每个监听端独占一个 socket。
final class DisplayBus implements AutoCloseable {
    interface PassFd { void send(FileDescriptor fd) throws IOException, JSONException; }
    interface Listener { void call(String member, ByteBuffer args, FileDescriptor fd) throws IOException; }
    private final LocalSocket socket = new LocalSocket();
    private final ByteBuffer header = ByteBuffer.allocate(4096).order(ByteOrder.LITTLE_ENDIAN);
    private ByteBuffer body = ByteBuffer.allocate(4096).order(ByteOrder.LITTLE_ENDIAN);
    private DataInputStream input;
    private int serial;

    DisplayBus(PassFd pass) throws IOException, JSONException {
        try (var server = new LocalServerSocket(UUID.randomUUID().toString())) {
            socket.connect(server.getLocalSocketAddress());
            try (var peer = server.accept()) {
                if (peer.getPeerCredentials().getPid() != android.os.Process.myPid()) throw new IOException("显示连接来源错误");
                pass.send(peer.getFileDescriptor());
            }
            socket.setSoTimeout(8000);
            input = new DataInputStream(socket.getInputStream());
            var auth = new StringBuilder("\0AUTH EXTERNAL ");
            for (byte b : Integer.toString(Os.getuid()).getBytes(StandardCharsets.US_ASCII)) auth.append(Integer.toHexString(b));
            negotiate(auth.toString(), "OK ");
            negotiate("NEGOTIATE_UNIX_FD", "AGREE_UNIX_FD");
            socket.getOutputStream().write("BEGIN\r\n".getBytes(StandardCharsets.US_ASCII));
            socket.setSoTimeout(0);
        } catch (IOException | JSONException | RuntimeException e) {
            close();
            throw e;
        }
    }

    private void negotiate(String request, String expected) throws IOException {
        socket.getOutputStream().write((request + "\r\n").getBytes(StandardCharsets.US_ASCII));
        var line = new StringBuilder();
        for (int c; (c = input.readUnsignedByte()) != 10;) {
            if (line.length() >= 256) throw new IOException("D-Bus 握手过长");
            line.append((char)c);
        }
        if (!line.toString().startsWith(expected)) throw new IOException("D-Bus 握手失败：" + line);
    }

    private static int aligned(int n) { return (n + 7) & ~7; }
    private static void signature(ByteBuffer b, String value) {
        b.put((byte)value.length()).put(value.getBytes(StandardCharsets.US_ASCII)).put((byte)0);
    }
    private static void string(ByteBuffer b, String value) {
        b.putInt(value.length()).put(value.getBytes(StandardCharsets.US_ASCII)).put((byte)0);
    }
    private void field(int code, String type, Object value) {
        header.position(aligned(header.position()));
        header.put((byte)code);
        signature(header, type);
        if (value instanceof Integer i) header.putInt(i);
        else if (type.equals("g")) signature(header, (String)value);
        else string(header, (String)value);
    }
    private void begin(int kind) {
        java.util.Arrays.fill(header.array(), (byte)0);
        header.clear();
        header.put((byte)'l').put((byte)kind).put((byte)0).put((byte)1).putInt(0).putInt(++serial).putInt(0);
    }
    private void send(byte[] data, FileDescriptor fd) throws IOException {
        header.putInt(4, data.length).putInt(12, header.position() - 16);
        header.position(aligned(header.position()));
        header.put(data);
        if (fd != null) socket.setFileDescriptorsForSend(new FileDescriptor[]{fd});
        socket.getOutputStream().write(header.array(), 0, header.position());
    }
    DisplayBus register(boolean audio) throws IOException, JSONException {
        return new DisplayBus(fd -> {
            begin(1);
            field(1, "o", "/org/qemu/Display1/" + (audio ? "Audio" : "Console_0"));
            field(2, "s", "org.qemu.Display1." + (audio ? "Audio" : "Console"));
            field(3, "s", audio ? "RegisterOutListener" : "RegisterListener");
            field(8, "g", "h");
            field(9, "u", 1);
            send(new byte[4], fd);
        });
    }

    static byte[] properties(boolean map) {
        if (!map) return new byte[4];
        var b = ByteBuffer.allocate(128).order(ByteOrder.LITTLE_ENDIAN);
        b.position(8);
        string(b, "Interfaces");
        signature(b, "as");
        b.position((b.position() + 3) & ~3);
        int array = b.position();
        b.putInt(0);
        string(b, "org.qemu.Display1.Listener.Unix.Map");
        b.putInt(array, b.position() - array - 4).putInt(0, b.position() - 8);
        return java.util.Arrays.copyOf(b.array(), b.position());
    }

    private String member() throws IOException {
        String name = "";
        while (aligned(header.position()) < header.limit()) {
            header.position(aligned(header.position()));
            int code = header.get() & 255;
            if (header.get() != 1) throw new IOException("D-Bus 字段签名错误");
            int type = header.get();
            header.get();
            if (type == 'u') { header.getInt(); continue; }
            int size = type == 'g' ? header.get() & 255 : header.getInt();
            if (size < 0 || size >= header.remaining()) throw new IOException("D-Bus 字段长度错误");
            if (code == 3) name = new String(header.array(), header.position(), size, StandardCharsets.US_ASCII);
            header.position(header.position() + size + 1);
        }
        return name;
    }

    void listen(boolean video, Listener listener) throws IOException {
        for (;;) {
            header.clear();
            input.readFully(header.array(), 0, 16);
            FileDescriptor[] fds = socket.getAncillaryFileDescriptors();
            try {
                int size = header.getInt(4), fields = header.getInt(12), id = header.getInt(8);
                if (header.get(0) != 'l' || header.get(3) != 1 || fields < 0 || fields > header.capacity() - 16
                        || size < 0 || size > 34 * 1024 * 1024) throw new IOException("D-Bus 消息长度或格式错误");
                input.readFully(header.array(), 16, aligned(fields));
                header.limit(16 + fields).position(16);
                String method = member();
                if (size > body.capacity()) body = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN);
                body.clear().limit(size);
                input.readFully(body.array(), 0, size);
                if (header.get(1) == 3) {
                    String reason = size > 4 ? new String(body.array(), 4, Math.min(256, size - 5), StandardCharsets.UTF_8) : "";
                    // 注册失败时对应监听 socket 会单独报错，保留其余通道和触摸连接。
                    android.util.Log.w("SailfishVm", "QEMU 拒绝 D-Bus 请求：" + reason);
                    continue;
                }
                if (header.get(1) != 1) continue;
                boolean getAll = method.equals("GetAll");
                boolean reply = (header.get(2) & 1) == 0;
                if (!getAll) listener.call(method, body, fds == null || fds.length == 0 ? null : fds[0]);
                if (reply) {
                    begin(2);
                    field(5, "u", id);
                    if (getAll) field(8, "g", "a{sv}");
                    send(getAll ? properties(video) : new byte[0], null);
                }
            } finally {
                if (fds != null) for (var fd : fds) try { Os.close(fd); } catch (ErrnoException ignored) {}
            }
        }
    }

    @Override public void close() throws IOException { socket.close(); }
}
