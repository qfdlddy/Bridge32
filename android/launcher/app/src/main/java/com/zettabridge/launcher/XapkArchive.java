package com.zettabridge.launcher;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * An XAPK (or APK-set) container: a ZIP whose payload is one base APK, usually its expansion
 * files, and - in the split-bundle flavour - additional configuration APKs.
 *
 * <p>Only the layout is decided here: which entry is the base APK, which entries are expansion
 * files, and whether the archive needs split merging. Everything is plain {@code java.util.zip}
 * and plain string scanning so the launcher contract suite can run it on a desktop JVM; the APK
 * itself is validated by the caller with {@code PackageManager.getPackageArchiveInfo}.
 */
final class XapkArchive {
    private static final String MANIFEST = "manifest.json";
    private static final String EXPANSION_NAME = "^(main|patch|extras)\\.[0-9]+\\..+\\.obb$";
    /** Enough for an XAPK manifest, small enough that a huge entry cannot stall an import. */
    private static final long MANIFEST_LIMIT = 64 * 1024;

    /** One candidate APK entry, largest first so the base APK is usually the first candidate. */
    static final class Apk {
        final String name;
        final long size;

        Apk(String name, long size) {
            this.name = name;
            this.size = size;
        }
    }

    private final List<Apk> apks;
    private final List<String> expansionFiles;
    private final List<String> splits;
    private final String packageName;

    private XapkArchive(List<Apk> apks, List<String> expansionFiles, List<String> splits, String packageName) {
        this.apks = apks;
        this.expansionFiles = expansionFiles;
        this.splits = splits;
        this.packageName = packageName;
    }

    static XapkArchive read(File file) throws IOException {
        try (ZipFile zip = new ZipFile(file)) {
            return read(zip);
        }
    }

    static XapkArchive read(ZipFile zip) throws IOException {
        List<Apk> apks = new ArrayList<>();
        List<String> expansionFiles = new ArrayList<>();
        List<String> splits = new ArrayList<>();
        Apk splitBase = null;
        String manifest = null;
        java.util.Enumeration<? extends ZipEntry> entries = zip.entries();
        while (entries.hasMoreElements()) {
            ZipEntry entry = entries.nextElement();
            if (entry == null || entry.isDirectory()) continue;
            final String name = entry.getName();
            final String base = fileName(name);
            final String lower = base.toLowerCase(Locale.ROOT);
            if (name.equals(MANIFEST)) {
                manifest = name;
                continue;
            }
            if (lower.endsWith(".apk")) {
                if (lower.startsWith("config.") || lower.startsWith("split_")) {
                    // A configuration APK is an add-on to a base APK; it cannot stand alone.
                    splits.add(name);
                } else if (name.contains("/")) {
                    if (name.startsWith("split_apks/") && lower.equals("base.apk")) {
                        splitBase = new Apk(name, nonNegative(entry.getSize()));
                    } else {
                        // An APK nested somewhere else cannot be launched from this launcher.
                        splits.add(name);
                    }
                } else {
                    apks.add(new Apk(name, nonNegative(entry.getSize())));
                }
                continue;
            }
            if (base.matches(EXPANSION_NAME)) expansionFiles.add(name);
        }
        if (splitBase != null && splits.isEmpty()) apks.add(splitBase);
        apks.sort(Comparator.comparingLong((Apk apk) -> apk.size).reversed());
        return new XapkArchive(apks, expansionFiles, splits,
                manifest == null ? null : readManifestPackage(zip, manifest));
    }

    private static long nonNegative(long value) {
        return value < 0 ? 0 : value;
    }

    /** The part after the last separator, which is what the platform and the guest both use. */
    static String fileName(String path) {
        final int slash = path.lastIndexOf('/');
        return slash < 0 ? path : path.substring(slash + 1);
    }

    private static String readManifestPackage(ZipFile zip, String name) {
        ZipEntry entry = zip.getEntry(name);
        if (entry == null || entry.getSize() > MANIFEST_LIMIT) return null;
        try (InputStream in = zip.getInputStream(entry)) {
            java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
            byte[] chunk = new byte[4096];
            int read;
            while ((read = in.read(chunk)) > 0) {
                bytes.write(chunk, 0, read);
                if (bytes.size() > MANIFEST_LIMIT) return null;
            }
            return jsonString(new String(bytes.toByteArray(), StandardCharsets.UTF_8), "package_name");
        } catch (IOException unreadable) {
            return null;
        }
    }

    /**
     * Value of a top-level string field in a JSON document, without a JSON parser: the launcher's
     * manifest only needs one field, and {@code org.json} is a stub on a desktop JVM.
     */
    static String jsonString(String json, String key) {
        if (json == null) return null;
        final String needle = "\"" + key + "\"";
        int at = json.indexOf(needle);
        if (at < 0) return null;
        int colon = json.indexOf(':', at + needle.length());
        if (colon < 0) return null;
        int quote = json.indexOf('"', colon + 1);
        if (quote < 0) return null;
        StringBuilder value = new StringBuilder();
        for (int i = quote + 1; i < json.length(); ++i) {
            char c = json.charAt(i);
            if (c == '\\' && i + 1 < json.length()) {
                value.append(json.charAt(++i));
                continue;
            }
            if (c == '"') return value.toString();
            value.append(c);
        }
        return null;
    }

    /** Candidate APK entries, largest first. Empty when the archive holds no usable APK. */
    List<Apk> apkEntries() {
        return apks;
    }

    /**
     * The APK to try first: the one named after the manifest's package, because a container may
     * carry more than one; otherwise the largest, which is the base APK in every layout seen so far.
     */
    String preferredApk() {
        if (apks.isEmpty()) return null;
        if (packageName != null) {
            for (Apk apk : apks) {
                if (apk.name.equals(packageName + ".apk")) return apk.name;
            }
        }
        return apks.get(0).name;
    }

    /** Expansion-file entries, in archive order. */
    List<String> expansionFiles() {
        return expansionFiles;
    }

    /**
     * The APK entries in the order to try them: the manifest's own app first, then the rest largest
     * first, so a container that carries more than one build still imports a usable one.
     */
    List<Apk> candidatesByPreference() {
        String preferred = preferredApk();
        List<Apk> ordered = new ArrayList<>(apks.size());
        if (preferred == null) {
            ordered.addAll(apks);
            return ordered;
        }
        for (Apk apk : apks) {
            if (apk.name.equals(preferred)) ordered.add(apk);
        }
        for (Apk apk : apks) {
            if (!apk.name.equals(preferred)) ordered.add(apk);
        }
        return ordered;
    }

    /** True when the archive also carries configuration APKs, which this launcher cannot merge. */
    boolean hasSplitApks() {
        return !splits.isEmpty();
    }

    /** Up to {@code limit} split entry names, for the refusal message. */
    String describeSplits(int limit) {
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < splits.size() && i < limit; ++i) {
            if (text.length() > 0) text.append(", ");
            text.append(splits.get(i));
        }
        if (splits.size() > limit) text.append(", ...");
        return text.toString();
    }

    /** The package the container says it holds, or null when it has no manifest. */
    String manifestPackage() {
        return packageName;
    }
}
