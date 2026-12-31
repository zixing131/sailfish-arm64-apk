package org.sailfishos.nativequick;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.Locale;

/** Host test: java -cp classes org.sailfishos.nativequick.LanguageTest */
public final class LanguageTest {
    private static final List<String> CODES = List.of("de_DE.utf8", "en_GB.utf8", "en_US.utf8", "es_BO.utf8", "es_ES.utf8",
            "lt_LT.utf8", "nb_NO.utf8", "pt_BR.utf8", "pt_PT.utf8", "zh_CN.utf8", "zh_TW.utf8");

    private static void same(Object actual, Object expected) {
        if (!expected.equals(actual)) throw new AssertionError("expected " + expected + ", got " + actual);
    }

    public static void main(String[] args) throws Exception {
        String[][] cases = {{"lt-LT", "lt_LT"}, {"de-AT", "de_DE"}, {"pt-BR", "pt_BR"}, {"pt-AO", "pt_PT"}, {"es-MX", "es_ES"},
                {"no-NO", "nb_NO"}, {"en-AU", "en_GB"}, {"en-US", "en_US"}, {"ar-EG", "en_GB"}, {"zh-Hant", "zh_TW"}, {"zh", "zh_CN"}};
        for (var c : cases) same(Tr.match(Locale.forLanguageTag(c[0]), CODES), c[1] + ".UTF-8");

        Path base = Files.createTempDirectory("languages");
        same(Tr.systemLocale(base.resolve("missing")), Tr.FALLBACK);
        Path catalogs = Files.createDirectories(base.resolve("cache/static/usr/share/translations"));
        for (String n : new String[]{"x-lt.qm", "x-de.qm", "x-zh_CN.qm", "x-en_GB.qm", "x_eng_en.qm", "y-lt.qm"})
            Files.write(catalogs.resolve(n), new byte[]{1});
        Path shown = Files.createDirectories(base.resolve("work/usr/share/translations"));
        Files.write(shown.resolve("y-lt.qm"), new byte[]{2});
        DesktopFiles.linkTranslations(base.resolve("cache"), base.resolve("work"), "lt");
        try (var files = Files.list(shown)) {
            same(files.map(f -> f.getFileName().toString()).sorted().toList(), List.of("x-en_GB.qm", "x-lt.qm", "x_eng_en.qm", "y-lt.qm"));
        }
        same(Files.readAllBytes(shown.resolve("y-lt.qm"))[0], (byte) 2); // Files already in place win.
        System.out.println("LanguageTest passed");
    }
}
