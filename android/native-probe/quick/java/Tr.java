package org.sailfishos.nativequick;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Language choices for the Android side: UI text and the default Sailfish locale. */
final class Tr {
    static final String FALLBACK = "en_GB.UTF-8";

    private Tr() {}

    /** Chinese text on Chinese phones, English everywhere else. */
    static String s(String zh, String en) {
        return "zh".equals(Locale.getDefault().getLanguage()) ? zh : en;
    }

    /** The Sailfish locale that best matches the phone, from jolla-supported-languages/*.conf. */
    static String systemLocale(Path languages) {
        var codes = new ArrayList<String>();
        try (var files = Files.newDirectoryStream(languages, "*.conf")) {
            for (Path file : files) {
                for (String line : new String(Files.readAllBytes(file), StandardCharsets.UTF_8).split("\\R")) {
                    if (line.startsWith("LocaleCode=")) codes.add(line.substring(11).trim());
                }
            }
        } catch (IOException | java.nio.file.DirectoryIteratorException e) {
            return FALLBACK;
        }
        java.util.Collections.sort(codes);
        return match(Locale.getDefault(), codes);
    }

    static String match(Locale phone, List<String> codes) {
        String language = phone.getLanguage();
        // Java keeps some pre-1989 ISO codes and Android reports Norwegian as either no or nb.
        if (language.equals("no")) language = "nb";
        String country = phone.getCountry();
        if (language.equals("zh") && country.isEmpty()) country = "Hant".equals(phone.getScript()) ? "TW" : "CN";
        String sameLanguage = null;
        for (String code : codes) {
            String base = code.split("[.@]", 2)[0];
            if (!base.matches("[a-z]{2,3}(_[A-Z]{2})?")) continue;
            if (base.equals(language + "_" + country)) return base + ".UTF-8";
            if (!base.split("_")[0].equals(language)) continue;
            // Prefer the main variant (de_DE, pt_PT) over regional ones (es_BO, nl_BE).
            if (sameLanguage == null || base.equalsIgnoreCase(language + "_" + language)) sameLanguage = base;
        }
        if (language.equals("en") || sameLanguage == null) return FALLBACK;
        return sameLanguage + ".UTF-8";
    }
}
