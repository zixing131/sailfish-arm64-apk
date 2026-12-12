package org.sailfishos.vmprobe;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;

final class QmpClient implements AutoCloseable {
    private final LocalSocket socket = new LocalSocket();
    private final BufferedReader reader;
    private final BufferedWriter writer;

    QmpClient(File path) throws IOException, JSONException {
        try {
            socket.connect(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(4000);
            reader = new BufferedReader(new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            writer = new BufferedWriter(new OutputStreamWriter(socket.getOutputStream(), StandardCharsets.UTF_8));
            String greeting = reader.readLine();
            if (greeting == null || !new JSONObject(greeting).has("QMP")) throw new IOException("未收到 QEMU 问候");
            execute(new JSONObject().put("execute", "qmp_capabilities"));
        } catch (IOException | JSONException error) {
            socket.close();
            throw error;
        }
    }

    void execute(JSONObject command) throws IOException, JSONException {
        writer.write(command.toString());
        writer.newLine();
        writer.flush();
        for (String line; (line = reader.readLine()) != null;) {
            var response = new JSONObject(line);
            if (response.has("error")) throw new IOException(response.getJSONObject("error").getString("desc"));
            if (response.has("return")) return;
        }
        throw new IOException("QEMU 控制连接已关闭");
    }

    DisplayBus openDisplay() throws IOException, JSONException {
        return new DisplayBus(fd -> {
            var args = new JSONObject().put("fdname", "display");
            socket.setFileDescriptorsForSend(new java.io.FileDescriptor[]{fd});
            try { execute(new JSONObject().put("execute", "getfd").put("arguments", args)); }
            finally { socket.setFileDescriptorsForSend(null); }
            execute(new JSONObject().put("execute", "add_client").put("arguments", args.put("protocol", "@dbus-display")));
        });
    }

    private TouchSlots previous = new TouchSlots();

    void touch(TouchSlots next) throws IOException, JSONException {
        var events = new JSONArray();
        if (previous.active() != next.active()) {
            events.put(new JSONObject().put("type", "btn").put("data",
                new JSONObject().put("button", "touch").put("down", next.active())));
        }
        for (int i = 0; i < TouchSlots.MAX; i++) {
            int before = previous.ids[i], after = next.ids[i];
            if (before >= 0 && before != after) events.put(contactEvent("end", i, -1, "x", 0));
            if (after < 0 || (before == after && previous.x[i] == next.x[i] && previous.y[i] == next.y[i])) continue;
            // QEMU 的 data 事件只写坐标；每次切换手指都必须先选中 slot。
            events.put(contactEvent(before == after ? "update" : "begin", i, i, "x", 0));
            events.put(contactEvent("data", i, i, "x", axis(next.x[i])));
            events.put(contactEvent("data", i, i, "y", axis(next.y[i])));
        }
        if (events.length() != 0) execute(new JSONObject().put("execute", "input-send-event")
            .put("arguments", new JSONObject().put("events", events)));
        previous = next;
    }

    private static int axis(float value) {
        return Math.round(Math.max(0, Math.min(1, value)) * 32767);
    }

    private static JSONObject contactEvent(String phase, int slot, int trackingId, String axis, int value) throws JSONException {
        return new JSONObject().put("type", "mtt").put("data",
            new JSONObject().put("type", phase).put("slot", slot).put("tracking-id", trackingId)
                .put("axis", axis).put("value", value));
    }

    @Override public void close() throws IOException {
        socket.close();
    }
}
