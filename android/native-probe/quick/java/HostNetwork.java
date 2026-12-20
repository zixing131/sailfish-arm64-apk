package org.sailfishos.nativequick;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.util.Base64;
import android.util.Log;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.net.UnknownHostException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.KeyStore;
import java.util.Map;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509TrustManager;

/** Resolve in the current Android network on each query, including VPN and Private DNS. */
final class HostNetwork implements AutoCloseable {
    private final ConnectivityManager manager;
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private volatile boolean closing;

    HostNetwork(Context context, File work, Map<String, String> env) throws Exception {
        manager = context.getSystemService(ConnectivityManager.class);
        var trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trust.init((KeyStore)null);
        var ca = new File(work, "ca.pem");
        try (var out = Files.newBufferedWriter(ca.toPath(), StandardCharsets.US_ASCII)) {
            for (var tm : trust.getTrustManagers()) if (tm instanceof X509TrustManager x509) {
                for (var certificate : x509.getAcceptedIssuers()) {
                    out.write("-----BEGIN CERTIFICATE-----\n");
                    out.write(Base64.encodeToString(certificate.getEncoded(), Base64.DEFAULT));
                    out.write("-----END CERTIFICATE-----\n");
                }
            }
        }
        if (ca.length() == 0) throw new IOException("Android 没有可用的根证书");
        env.put("SSL_CERT_FILE", ca.getPath());
        String path = new File(work, "resolver").getPath();
        try {
            bound.bind(new LocalSocketAddress(path, LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            bound.close();
            throw e;
        }
        env.put("SFOS_RESOLVER", path);
        new Thread(this::serve, "SailfishDNS").start();
    }

    private void serve() {
        while (!closing) {
            try (var client = server.accept()) {
                if (client.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                client.setSoTimeout(2500);
                var in = new DataInputStream(client.getInputStream());
                int length = in.readUnsignedByte();
                if (length < 1 || length > 254) continue;
                byte[] data = new byte[length];
                in.readFully(data);
                String host = new String(data, StandardCharsets.US_ASCII);
                if (!host.matches("[a-zA-Z0-9._-]+")) continue;
                var out = client.getOutputStream();
                var net = manager.getActiveNetwork();
                if (net == null) { out.write(255); continue; }
                try {
                    var result = net.getAllByName(host);
                    int n = Math.min(result.length, 16);
                    out.write(n);
                    for (int i = 0; i < n; i++) {
                        byte[] address = result[i].getAddress();
                        out.write(address.length);
                        out.write(address);
                    }
                } catch (UnknownHostException e) { out.write(0); }
            } catch (IOException e) {
                if (!closing) Log.w(QuickActivity.TAG, "DNS 请求未完成", e);
            }
        }
    }

    @Override public void close() {
        closing = true;
        try { android.system.Os.shutdown(bound.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR); }
        catch (android.system.ErrnoException ignored) { }
        try { server.close(); } catch (IOException ignored) { }
        try { bound.close(); } catch (IOException ignored) { }
    }
}
