package org.sailfishos.vmprobe;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashMap;
import java.util.Map;
import java.util.zip.ZipInputStream;

final class SailfishImage {
    private static final Map<String, Long> LIMITS = Map.of(
        "Image", 96L << 20, "initramfs.cpio.gz", 128L << 20, "rootfs.ext4", 8L << 30);

    private SailfishImage() {}

    private static int readBlock(InputStream stream, byte[] block) throws IOException {
        int used = 0;
        while (used < block.length) {
            int n = stream.read(block, used, block.length - used);
            if (n == -1) break;
            used += n;
        }
        return used;
    }

    static void importZip(InputStream input, File destination) throws IOException {
        if (destination.exists()) throw new IOException("已有系统镜像，导入不会覆盖现有数据");
        File staging = Files.createTempDirectory(destination.getParentFile().toPath(), "sailfish-import-").toFile();
        try (var zip = new ZipInputStream(new java.io.BufferedInputStream(input, 256 * 1024))) {
            var first = zip.getNextEntry();
            if (first == null || !"SHA256SUMS".equals(first.getName())) throw new IOException("镜像包缺少校验清单");
            var manifest = new java.io.ByteArrayOutputStream();
            byte[] chunk = new byte[256];
            for (int count; (count = zip.read(chunk)) != -1;) {
                if (manifest.size() + count > 1024) throw new IOException("镜像清单过大");
                manifest.write(chunk, 0, count);
            }
            var expected = new HashMap<String, String>();
            for (String line : new String(manifest.toByteArray(), StandardCharsets.US_ASCII).trim().split("\\R")) {
                String[] fields = line.split("  ", -1);
                if (fields.length != 2 || !fields[0].matches("[0-9a-f]{64}") || !LIMITS.containsKey(fields[1])
                        || expected.putIfAbsent(fields[1], fields[0]) != null) throw new IOException("镜像清单格式错误");
            }
            if (!expected.keySet().equals(LIMITS.keySet())) throw new IOException("镜像清单不完整");
            byte[] buffer = new byte[1024 * 1024];
            byte[] zeros = new byte[buffer.length];
            for (var entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                String name = entry.getName();
                String hash = expected.remove(name);
                if (hash == null || entry.isDirectory()) throw new IOException("镜像包包含未知或重复的成员");
                MessageDigest digest = MessageDigest.getInstance("SHA-256");
                long size = 0;
                try (var file = new FileOutputStream(new File(staging, name))) {
                    for (int count; (count = readBlock(zip, buffer)) != 0;) {
                        size += count;
                        if (size > LIMITS.get(name)) throw new IOException("镜像成员超过大小限制：" + name);
                        if (staging.getUsableSpace() < 64L << 20) throw new IOException("内部存储空间不足");
                        digest.update(buffer, 0, count);
                        // ext4 空白块保留为空洞，校验仍覆盖完整镜像，包括尾部的零。
                        if (count == buffer.length && name.equals("rootfs.ext4") && java.util.Arrays.equals(buffer, zeros))
                            file.getChannel().position(size);
                        else file.write(buffer, 0, count);
                    }
                    if (file.getChannel().size() < size) {
                        file.getChannel().position(size - 1);
                        file.write(0);
                    }
                    file.getFD().sync();
                }
                String actual = String.format(java.util.Locale.ROOT, "%064x", new java.math.BigInteger(1, digest.digest()));
                if (size == 0 || !actual.equals(hash)) throw new IOException("镜像校验失败：" + name);
            }
            if (!expected.isEmpty()) throw new IOException("镜像包缺少必要文件");
            try (var kernel = new RandomAccessFile(new File(staging, "Image"), "r");
                 var root = new RandomAccessFile(new File(staging, "rootfs.ext4"), "r");
                 var initrd = new RandomAccessFile(new File(staging, "initramfs.cpio.gz"), "r")) {
                kernel.seek(56);
                root.seek(1024 + 56);
                if (kernel.readInt() != 0x41524d64 || root.readUnsignedShort() != 0x53ef || initrd.readUnsignedShort() != 0x1f8b)
                    throw new IOException("镜像不是 ARM64 Linux、ext4 和 gzip 格式的组合");
            }
            // 校验全部通过后才发布目录，损坏的导入不能留下可启动的半成品。
            Files.move(staging.toPath(), destination.toPath(), StandardCopyOption.ATOMIC_MOVE);
        } catch (NoSuchAlgorithmException error) {
            throw new IOException(error);
        } finally {
            for (String name : LIMITS.keySet()) new File(staging, name).delete();
            staging.delete();
        }
    }
}
