package org.sailfishos.vmprobe;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.util.HexFormat;
import java.util.LinkedHashMap;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

public final class SailfishImageTest {
    public static void main(String[] args) throws Exception {
        File directory = Files.createTempDirectory("sailfish-image-test-").toFile();
        try {
            File image = new File(directory, "image");
            refuse(image, archive(true, false));
            refuse(image, archive(false, true));
            assert directory.list().length == 0 : "失败导入不应保留缓存或目标目录";
            byte[] valid = archive(false, false);
            SailfishImage.importZip(new ByteArrayInputStream(valid), image);
            File disk = new File(image, "rootfs.ext4");
            assert disk.length() == 4 * 1024 * 1024 : "空洞不能截断磁盘末尾";
            byte[] restored = Files.readAllBytes(disk.toPath());
            assert restored[2 * 1024 * 1024] == 42 && restored[restored.length - 1] == 0;
            assert restored[1024 * 1024 + 1080] == 0;
            Files.write(disk.toPath(), new byte[]{42});
            refuse(image, valid);
            assert Files.readAllBytes(disk.toPath())[0] == 42 : "重复导入不得覆盖使用者磁盘";
            System.out.println("镜像导入及拒绝损坏、越界路径、覆盖的测试通过");
        } finally {
            try (var paths = Files.walk(directory.toPath())) {
                for (var path : paths.sorted(java.util.Comparator.reverseOrder()).toList()) Files.delete(path);
            }
        }
    }

    private static void refuse(File destination, byte[] bundle) throws IOException {
        try {
            SailfishImage.importZip(new ByteArrayInputStream(bundle), destination);
            throw new AssertionError("本应拒绝此镜像包");
        } catch (IOException expected) {
            // 损坏、不安全或会覆盖已有磁盘时，只应报告导入失败。
        }
    }

    private static byte[] archive(boolean corrupt, boolean extra) throws Exception {
        var data = new LinkedHashMap<String, byte[]>();
        byte[] kernel = new byte[64];
        System.arraycopy("ARMd".getBytes(StandardCharsets.US_ASCII), 0, kernel, 56, 4);
        byte[] disk = new byte[4 * 1024 * 1024];
        disk[2 * 1024 * 1024] = 42;
        disk[1080] = 0x53;
        disk[1081] = (byte) 0xef;
        data.put("Image", kernel);
        data.put("initramfs.cpio.gz", new byte[]{0x1f, (byte) 0x8b});
        data.put("rootfs.ext4", disk);
        var output = new ByteArrayOutputStream();
        try (var zip = new ZipOutputStream(output)) {
            zip.putNextEntry(new ZipEntry("SHA256SUMS"));
            for (var entry : data.entrySet()) {
                String hash = HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(entry.getValue()));
                zip.write((hash + "  " + entry.getKey() + "\n").getBytes(StandardCharsets.US_ASCII));
            }
            zip.closeEntry();
            if (corrupt) kernel[0] = 1;
            for (var entry : data.entrySet()) {
                zip.putNextEntry(new ZipEntry(entry.getKey()));
                zip.write(entry.getValue());
                zip.closeEntry();
            }
            if (extra) zip.putNextEntry(new ZipEntry("../escape"));
        }
        return output.toByteArray();
    }
}
