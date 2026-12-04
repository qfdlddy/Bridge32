package com.zettabridge.launcher;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

public final class LauncherContractsTest {
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    private static void write(File file, String text) throws Exception {
        File parent = file.getParentFile();
        if (parent != null) check(parent.isDirectory() || parent.mkdirs(), "mkdir " + parent);
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write(text.getBytes(StandardCharsets.UTF_8));
        }
    }

    private static String read(File file) throws Exception {
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
    }

    private static File apk(File root, String... entries) throws Exception {
        File apk = new File(root, "test.apk");
        try (ZipOutputStream out = new ZipOutputStream(new FileOutputStream(apk))) {
            for (int i = 0; i < entries.length; i += 2) {
                out.putNextEntry(new ZipEntry(entries[i]));
                out.write(entries[i + 1].getBytes(StandardCharsets.UTF_8));
                out.closeEntry();
            }
        }
        return apk;
    }

    private static File xapk(File root, String name, String... entries) throws Exception {
        File file = new File(root, name);
        try (ZipOutputStream out = new ZipOutputStream(new FileOutputStream(file))) {
            for (int i = 0; i < entries.length; i += 2) {
                out.putNextEntry(new ZipEntry(entries[i]));
                out.write(entries[i + 1].getBytes(StandardCharsets.UTF_8));
                out.closeEntry();
            }
        }
        return file;
    }

    /**
     * The container layout is decided by name alone, so the whole decision table - one base APK,
     * several, a manifest that names one of them, a split bundle, and an archive with no manifest -
     * is checked without an Android runtime.
     */
    private static void testXapkArchive(File root) throws Exception {
        File single = xapk(root, "single.xapk",
                "com.example.game.apk", "apk",
                "icon.png", "png",
                "Android/obb/com.example.game/main.42.com.example.game.obb", "obb",
                "manifest.json", "{\"package_name\":\"com.example.game\",\"version_code\":42}");
        XapkArchive archive = XapkArchive.read(single);
        check(archive.hasSplitApks() == false, "a single-APK XAPK has no splits");
        check("com.example.game.apk".equals(archive.preferredApk()), "the only APK is the base");
        check(archive.expansionFiles().size() == 1, "the OBB entry is found");
        check("Android/obb/com.example.game/main.42.com.example.game.obb"
                      .equals(archive.expansionFiles().get(0)), "the OBB entry is the full path");
        check("com.example.game".equals(archive.manifestPackage()), "manifest package is read");
        check("main.42.com.example.game.obb".equals(
                      XapkArchive.fileName(archive.expansionFiles().get(0))),
              "stored name is the last path segment");

        File several = xapk(root, "several.xapk",
                "com.example.other.apk", "0123456789",
                "com.example.game.apk", "short",
                "manifest.json", "{\"package_name\":\"com.example.game\"}");
        archive = XapkArchive.read(several);
        check("com.example.game.apk".equals(archive.preferredApk()),
              "the manifest's own APK wins over a larger stranger");
        check("com.example.game.apk".equals(archive.candidatesByPreference().get(0).name),
              "candidate order starts with the manifest's APK");
        check(archive.apkEntries().get(0).name.equals("com.example.other.apk"),
              "candidates are largest first before preference");

        File splits = xapk(root, "splits.xapk",
                "base.apk", "apk",
                "config.arm64_v8a.apk", "split",
                "manifest.json", "{\"package_name\":\"com.example.game\"}");
        archive = XapkArchive.read(splits);
        check(archive.hasSplitApks(), "a configuration APK marks the archive as split");
        check(archive.describeSplits(3).contains("config.arm64_v8a.apk"),
              "the refusal names the split entry");
        check(archive.apkEntries().size() == 1, "the base APK is still a candidate");

        File nested = xapk(root, "nested.xapk",
                "split_apks/base.apk", "0123456789",
                "split_apks/config.armeabi_v7a.apk", "split");
        archive = XapkArchive.read(nested);
        check(archive.hasSplitApks(), "split_apks config APKs mark the archive as split");
        check(archive.preferredApk() == null,
              "an unmergeable split bundle offers no base APK to import");

        File noManifest = xapk(root, "nomanifest.xapk",
                "a.apk", "0123456789",
                "b.apk", "01234",
                "patch.5.com.example.game.obb", "obb");
        archive = XapkArchive.read(noManifest);
        check(archive.preferredApk().equals("a.apk"), "without a manifest the largest APK wins");
        check(archive.manifestPackage() == null, "without a manifest there is no package");
        check(archive.expansionFiles().size() == 1, "a bare expansion filename is accepted");

        File notAZip = new File(root, "not-a-container.apk");
        write(notAZip, "definitely not a zip");
        try {
            XapkArchive.read(notAZip);
            throw new AssertionError("a non-zip was accepted as a container");
        } catch (java.util.zip.ZipException expected) {
            // The importer turns this into "not an installable APK".
        }
    }

    private static void testAbiPriority() {
        Set<String> all = new HashSet<>(Arrays.asList("x86", "armeabi", "armeabi-v7a", "arm64-v8a"));
        check("arm64-v8a".equals(PluginFiles.selectAbi(all)), "arm64 must win");
        all.remove("arm64-v8a");
        check("armeabi-v7a".equals(PluginFiles.selectAbi(all)), "v7a must win over armeabi");
        all.remove("armeabi-v7a");
        check("armeabi".equals(PluginFiles.selectAbi(all)), "armeabi fallback");
        all.remove("armeabi");
        check(PluginFiles.selectAbi(all) == null, "unsupported ABI must not be selected");
        check(PluginFiles.selectAbi(new HashSet<>()) == null, "Java-only APK has no selected ABI");
    }

    private static void testNamesAndDelegation() {
        check("liblime.so".equals(PluginFiles.libraryFileName("lime")), "mapped library name");
        // ART may hand findLibrary either the bare name or the name it already mapped, and both
        // have to resolve to the same file. This is also the case that used to fail outright on a
        // desktop JVM, where mapLibraryName answers "lime.dll".
        check("liblime.so".equals(PluginFiles.libraryFileName("liblime.so")), "already-mapped name");
        check("liblime.so".equals(PluginFiles.libraryFileName("lime.so")), "name with a suffix");
        for (String bad : new String[] {"", ".", "..", "a/b", "a\\b", "bad\0name"}) {
            check(PluginFiles.libraryFileName(bad) == null, "unsafe library name: " + bad);
        }
        check(PluginFiles.safeRelativePath("system/lib/libc.so"), "safe asset path");
        for (String bad : new String[] {"", "/absolute", "../escape", "a/../escape", "a//b", "a\\b"}) {
            check(!PluginFiles.safeRelativePath(bad), "unsafe asset path: " + bad);
        }
        check(PluginClassLoader.delegateToBridge("com.zettabridge.core.ZBridge"), "bridge delegation");
        check(PluginClassLoader.delegateToBridge("com.zettabridge.core.internal.Api"), "bridge subtree");
        check(!PluginClassLoader.delegateToBridge("com.zettabridge.launcher.LibraryActivity"),
                "launcher classes stay hidden");
        check(!PluginClassLoader.delegateToBridge("com.example.Plugin"), "plugin classes stay child-first");
    }

    private static void testExtractionAndMetadata(File root) throws Exception {
        File archive = apk(root,
                "lib/arm64-v8a/libboth.so", "64",
                "lib/armeabi-v7a/libboth.so", "32v7",
                "lib/armeabi-v7a/libonly.so", "only",
                "lib/x86/libignored.so", "x86",
                "assets/not-a-library.so", "asset");
        Set<String> abis = PluginFiles.scanAbis(archive);
        check(abis.equals(new HashSet<>(Arrays.asList("arm64-v8a", "armeabi-v7a", "x86"))), "ABI scan");

        File lib = new File(root, "plugin/lib");
        write(new File(lib, "stale.so"), "stale");
        final int[] fixed = {0};
        PluginFiles.extractLibraries(archive, lib, "armeabi-v7a", file -> {
            fixed[0]++;
            check(file.getName().startsWith("lib"), "fixer receives a library");
        });
        check(!new File(lib, "stale.so").exists(), "reimport removes stale libraries");
        check("32v7".equals(read(new File(lib, "libboth.so"))), "selected ABI extracted");
        check("only".equals(read(new File(lib, "libonly.so"))), "second library extracted");
        check(fixed[0] == 2, "all arm32 libraries fixed before completion");

        File failed = new File(root, "failed/lib");
        boolean rejected = false;
        try {
            PluginFiles.extractLibraries(archive, failed, "armeabi-v7a", file -> {
                throw new java.io.IOException("injected fixup failure");
            });
        } catch (java.io.IOException expected) {
            rejected = true;
        }
        check(rejected && !failed.exists(), "failed fixup leaves no completed library directory");

        PluginRecord record = new PluginRecord(new File(root, "plugin"));
        record.packageName = "com.example.plugin";
        record.label = "Plugin";
        record.launcherActivity = "com.example.Main";
        record.targetSdk = 16;
        record.selectedAbi = "armeabi-v7a";
        record.abis.addAll(abis);
        record.save();
        PluginRecord loaded = PluginRecord.load(record.dir);
        check(loaded != null && "armeabi-v7a".equals(loaded.selectedAbi), "selected ABI metadata");
        check(loaded.isTranslated() && loaded.isLaunchable(), "arm32 plugin ready");
        check("32-bit armeabi-v7a: ready".equals(loaded.status()), "arm32 status");
    }

    private static void testProxy(File root) throws Exception {
        File template = new File(root, "runtime/libzbproxy.so");
        File guest = new File(root, "plugin/lib/liblime.so");
        File proxyDir = new File(root, "plugin/proxy");
        write(template, "proxy-v1");
        write(guest, "guest");
        File proxy = PluginFiles.resolveLibrary(new File(root, "plugin/lib"), proxyDir, template, true, "lime");
        check(proxy != null && proxy.getName().equals("liblime.so"), "proxy path");
        check("proxy-v1".equals(read(proxy)), "proxy copied atomically");
        check(proxy.equals(PluginFiles.resolveLibrary(new File(root, "plugin/lib"), proxyDir, template, true, "lime"))
                      && "proxy-v1".equals(read(proxy)),
                "an up-to-date proxy is reused without a rewrite");
        // A newer template replaces the per-plugin copy, so a launcher update that fixes the
        // proxy reaches a plugin that was imported by an earlier version. The copy is read-only,
        // which is why replacing it has to survive a filesystem that refuses that.
        write(template, "proxy-v2");
        check(template.setLastModified(proxy.lastModified() + 2000), "template is newer than the proxy");
        check(proxy.equals(PluginFiles.resolveLibrary(new File(root, "plugin/lib"), proxyDir, template, true, "lime")),
                "same proxy path reused");
        check("proxy-v2".equals(read(proxy)), "a stale proxy is replaced by the newer template");
        check(PluginFiles.resolveLibrary(new File(root, "plugin/lib"), proxyDir, template, true, "missing") == null,
                "missing guest library falls back");
        check(PluginFiles.resolveLibrary(new File(root, "plugin/lib"), proxyDir, template, false, "lime").equals(guest),
                "arm64 uses the real library");
    }

    private static void testDirectoryPublication(File root) throws Exception {
        File target = new File(root, "publish/plugin");
        File staging = new File(root, "publish/staging");
        write(new File(target, "data/save.dat"), "save");
        write(new File(target, "lib/stale.so"), "old");
        write(new File(staging, "lib/current.so"), "new");
        write(new File(staging, "meta.properties"), "complete");
        PluginFiles.replaceDirectoryKeeping(staging, target, "data");
        check("save".equals(read(new File(target, "data/save.dat"))), "reimport preserves plugin data");
        check(!new File(target, "lib/stale.so").exists(), "reimport drops stale runtime files");
        check("new".equals(read(new File(target, "lib/current.so"))), "reimport publishes staged files");

        File stagedApk = new File(root, "staging.apk");
        File publishedApk = new File(root, "published/base.apk");
        write(stagedApk, "apk-bytes");
        PluginFiles.moveOrCopy(stagedApk, publishedApk);
        check(!stagedApk.exists(), "moveOrCopy removes staging file");
        check("apk-bytes".equals(read(publishedApk)), "moveOrCopy publishes contents");
    }

    private static void testZipAlignment(File root) throws Exception {
        check(PluginFiles.zipStoredEntryAlignment("lib/arm64-v8a/libzbridge.so") == 16384,
                "native lib/*.so uses 16 KiB alignment");
        check(PluginFiles.zipStoredEntryAlignment("assets/bundled/lib/libunity.so") == 4,
                "bundled asset .so uses 4-byte alignment");
        check(PluginFiles.zipStoredEntryAlignment("resources.arsc") == 4,
                "resources.arsc uses 4-byte alignment");
        // Exact boundary math: local file header is 30 + nameBytes.length + extra.length.
        check(PluginFiles.zipAlignmentPadding(0, "resources.arsc".length(), 4) == 0,
                "30 + 14 = 44 is already 4-byte aligned");
        check(PluginFiles.zipAlignmentPadding(0, "a.png".length(), 4) == 1,
                "30 + 5 = 35 needs 1 byte to reach 36");
        check(PluginFiles.zipAlignmentPadding(0, "lib/arm64-v8a/libzbridge.so".length(), 16384)
                == 16384 - (30 + "lib/arm64-v8a/libzbridge.so".length()),
                ".so at offset 0 pads data payload to 16384");

        // End-to-end check with mixed DEFLATED and STORED entries in a real ZipOutputStream.
        File alignedZip = new File(root, "aligned.apk");
        final long[] written = {0L};
        java.io.OutputStream rawOut = new FileOutputStream(alignedZip);
        java.io.OutputStream counting = new java.io.OutputStream() {
            @Override
            public void write(int b) throws java.io.IOException {
                rawOut.write(b);
                written[0]++;
            }

            @Override
            public void write(byte[] b, int off, int len) throws java.io.IOException {
                rawOut.write(b, off, len);
                written[0] += len;
            }

            @Override
            public void flush() throws java.io.IOException {
                rawOut.flush();
            }

            @Override
            public void close() throws java.io.IOException {
                rawOut.close();
            }
        };
        try (ZipOutputStream zos = new ZipOutputStream(counting)) {
            ZipEntry deflated = new ZipEntry("AndroidManifest.xml");
            deflated.setMethod(ZipEntry.DEFLATED);
            zos.putNextEntry(deflated);
            zos.write("manifest-payload-with-deflate".getBytes(StandardCharsets.UTF_8));
            zos.closeEntry();

            String[] storedNames = {
                "resources.arsc",
                "lib/arm64-v8a/libzbridge.so",
                "res/mipmap-hdpi/ic_launcher.png",
                "assets/bundled/lib/libunity.so"
            };
            for (String name : storedNames) {
                byte[] payload = ("payload:" + name).getBytes(StandardCharsets.UTF_8);
                java.util.zip.CRC32 crc = new java.util.zip.CRC32();
                crc.update(payload);
                ZipEntry e = new ZipEntry(name);
                e.setMethod(ZipEntry.STORED);
                e.setSize(payload.length);
                e.setCompressedSize(payload.length);
                e.setCrc(crc.getValue());
                zos.flush();
                int align = PluginFiles.zipStoredEntryAlignment(name);
                int pad = PluginFiles.zipAlignmentPadding(
                        written[0], name.getBytes(StandardCharsets.UTF_8).length, align);
                if (pad > 0) e.setExtra(new byte[pad]);
                zos.putNextEntry(e);
                zos.write(payload);
                zos.closeEntry();
            }
        }
        // Parse local file headers directly from disk and assert data payload offsets.
        byte[] zipBytes = Files.readAllBytes(alignedZip.toPath());
        java.nio.ByteBuffer bb = java.nio.ByteBuffer.wrap(zipBytes).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        int pos = 0;
        int checkedStored = 0;
        while (pos + 30 <= zipBytes.length && bb.getInt(pos) == 0x04034b50) {
            int flags = bb.getShort(pos + 6) & 0xFFFF;
            int method = bb.getShort(pos + 8) & 0xFFFF;
            int compSize = bb.getInt(pos + 18);
            int nameLen = bb.getShort(pos + 26) & 0xFFFF;
            int extraLen = bb.getShort(pos + 28) & 0xFFFF;
            String name = new String(zipBytes, pos + 30, nameLen, StandardCharsets.UTF_8);
            int dataOffset = pos + 30 + nameLen + extraLen;
            if (method == ZipEntry.STORED) {
                int align = PluginFiles.zipStoredEntryAlignment(name);
                check((dataOffset % align) == 0,
                        "STORED entry " + name + " data offset " + dataOffset + " not aligned to " + align);
                checkedStored++;
                pos = dataOffset + compSize;
            } else {
                // Skip DEFLATED entry with data descriptor by finding next LFH or CD signature.
                int next = dataOffset;
                while (next + 4 <= zipBytes.length) {
                    int sig = bb.getInt(next);
                    if (sig == 0x04034b50 || sig == 0x02014b50) break;
                    next++;
                }
                check((flags & 0x08) != 0 || next > dataOffset, "deflated entry located");
                pos = next;
            }
        }
        check(checkedStored == 4, "verified all 4 STORED entries in ZIP");
    }

    private static void testObbNormalization(File root) throws Exception {
        check("patch.107.com.zettabridge.launcher.obb".equals(
                PluginFiles.obbFileName("patch", 107L, "com.zettabridge.launcher")),
                "obbFileName format");
        File obbDir = new File(root, "obb-norm");
        byte[] data = {9, 8, 7};
        String stored1 = PluginFiles.importObb(
                new java.io.ByteArrayInputStream(data), obbDir,
                "com.example.plugin", "com.zettabridge.launcher",
                "main.42.com.example.plugin.obb");
        check("main.42.com.zettabridge.launcher.obb".equals(stored1),
                "plugin-named OBB normalizes to host package");
        check(Arrays.equals(data, Files.readAllBytes(new File(obbDir, stored1).toPath())),
                "normalized OBB contents match");

        String stored2 = PluginFiles.importObb(
                new java.io.ByteArrayInputStream(data), obbDir,
                "com.example.plugin", "com.zettabridge.launcher",
                "patch.42.com.zettabridge.launcher.obb");
        check("patch.42.com.zettabridge.launcher.obb".equals(stored2),
                "host-named OBB accepted as-is");

        for (String bad : new String[] {
            "main.42.com.other.app.obb",
            "../main.42.com.example.plugin.obb",
            "main.abc.com.example.plugin.obb",
            "invalid.42.com.example.plugin.obb"
        }) {
            boolean rejected = false;
            try {
                PluginFiles.importObb(new java.io.ByteArrayInputStream(data), obbDir,
                        "com.example.plugin", "com.zettabridge.launcher", bad);
            } catch (java.io.IOException expected) {
                rejected = true;
            }
            check(rejected, "rejected invalid OBB name: " + bad);
        }
    }

    private static void testObbOwnership(File root) throws Exception {
        // The OBB root is shared by every plugin, so ownership has to survive a reload: an import
        // checks it and a plugin delete removes exactly the files listed here.
        File plugins = new File(root, "obb-owner/plugins");
        File mine = new File(plugins, "com.example.plugin");
        check(mine.mkdirs(), "created plugin directory");
        PluginRecord record = new PluginRecord(mine);
        record.packageName = "com.example.plugin";
        record.label = "Plugin";
        record.targetSdk = 23;
        record.obbNames.add("main.4.com.zettabridge.launcher.obb");
        record.save();
        PluginRecord reloaded = PluginRecord.load(mine);
        check(reloaded != null, "plugin metadata reloads");
        check(reloaded.obbNames.equals(
                        java.util.Collections.singletonList("main.4.com.zettabridge.launcher.obb")),
                "a plugin remembers the expansion file it imported");

        File theirs = new File(plugins, "com.example.other");
        check(theirs.mkdirs(), "created second plugin directory");
        java.util.Properties properties = new java.util.Properties();
        properties.setProperty("package", "com.example.other");
        properties.setProperty(PluginFiles.OBB_NAMES_KEY,
                "main.5.com.zettabridge.launcher.obb\npatch.5.com.zettabridge.launcher.obb");
        try (FileOutputStream out = new FileOutputStream(new File(theirs, "meta.properties"))) {
            properties.store(out, "test");
        }

        check("com.example.other".equals(PluginFiles.obbOwner(plugins,
                        "main.5.com.zettabridge.launcher.obb", "com.example.plugin")),
                "an expansion file names the other plugin that owns it");
        check(PluginFiles.obbOwner(plugins, "main.4.com.zettabridge.launcher.obb",
                        "com.example.plugin") == null,
                "a plugin may replace its own expansion file");
        check(PluginFiles.obbOwner(plugins, "main.6.com.zettabridge.launcher.obb",
                        "com.example.other") == null,
                "an unclaimed expansion file has no owner");
        check(PluginFiles.obbOwner(null, "main.4.com.zettabridge.launcher.obb",
                        "com.example.other") == null,
                "no plugin directory means no owner");
    }

    private interface FakeTelephonyService extends android.os.IInterface {
        String getDeviceIdWithFeature(String callingPackage, String featureId);
        String getImeiForSlot(int slotIndex, String callingPackage, String featureId);
        String getMeidForSlot(int slotIndex, String callingPackage, String featureId);
        String getSubscriberIdForSubscriber(int subId, String callingPackage, String featureId);
        String getIccSerialNumberForSubscriber(int subId, String callingPackage, String featureId);
        String getLine1NumberForSubscriber(int subId, String callingPackage, String featureId);
        String getSerialForPackage(String callingPackage, String featureId);
        String getNetworkOperatorName();
        String callRestrictedAction();
        int getPhoneType();
    }

    private static void testDeviceIdCompat() {
        String seedA = "android-id-1|app.mware.com.tabletappandroid";
        String seedB = "android-id-1|com.example.other";

        String imeiA1 = GuestDeviceIdCompat.syntheticImei(seedA);
        String imeiA2 = GuestDeviceIdCompat.syntheticImei(seedA);
        String imeiB = GuestDeviceIdCompat.syntheticImei(seedB);
        check(imeiA1.equals(imeiA2), "synthetic IMEI is deterministic for same seed");
        check(!imeiA1.equals(imeiB), "different plugins get distinct synthetic IMEIs");
        check(imeiA1.length() == 15 && imeiA1.startsWith("35"), "synthetic IMEI is 15 digits starting with 35");
        check(GuestDeviceIdCompat.isValidLuhn(imeiA1), "synthetic IMEI satisfies Luhn check");
        check(GuestDeviceIdCompat.isValidLuhn(imeiB), "second synthetic IMEI satisfies Luhn check");

        android.os.IBinder fakeBinder = (android.os.IBinder) java.lang.reflect.Proxy.newProxyInstance(
                android.os.IBinder.class.getClassLoader(),
                new Class<?>[] {android.os.IBinder.class},
                (p, m, a) -> {
                    if ("getInterfaceDescriptor".equals(m.getName())) return "com.android.internal.telephony.ITelephony";
                    if ("isBinderAlive".equals(m.getName())) return Boolean.TRUE;
                    if ("queryLocalInterface".equals(m.getName())) return null;
                    return null;
                });

        FakeTelephonyService real = new FakeTelephonyService() {
            @Override
            public android.os.IBinder asBinder() {
                return fakeBinder;
            }
            @Override
            public String getDeviceIdWithFeature(String callingPackage, String featureId) {
                throw new SecurityException("getDeviceId: The uid 10055 does not meet the requirements");
            }
            @Override
            public String getImeiForSlot(int slotIndex, String callingPackage, String featureId) {
                throw new SecurityException("getImeiForSlot denied");
            }
            @Override
            public String getMeidForSlot(int slotIndex, String callingPackage, String featureId) {
                throw new SecurityException("getMeidForSlot denied");
            }
            @Override
            public String getSubscriberIdForSubscriber(int subId, String callingPackage, String featureId) {
                throw new SecurityException("getSubscriberId denied");
            }
            @Override
            public String getIccSerialNumberForSubscriber(int subId, String callingPackage, String featureId) {
                throw new SecurityException("getIccSerialNumber denied");
            }
            @Override
            public String getLine1NumberForSubscriber(int subId, String callingPackage, String featureId) {
                throw new SecurityException("getLine1Number denied");
            }
            @Override
            public String getSerialForPackage(String callingPackage, String featureId) {
                throw new SecurityException("getSerial denied");
            }
            @Override
            public String getNetworkOperatorName() {
                return "CarrierOK";
            }
            @Override
            public String callRestrictedAction() {
                throw new SecurityException("unrelated privileged op");
            }
            @Override
            public int getPhoneType() {
                throw new SecurityException("non-string method");
            }
        };

        FakeTelephonyService proxy = (FakeTelephonyService) GuestDeviceIdCompat.wrapService(
                FakeTelephonyService.class, real, () -> seedA, false);

        check(proxy.asBinder() == fakeBinder, "asBinder() delegates to real IBinder for linkToDeath");
        check("CarrierOK".equals(proxy.getNetworkOperatorName()), "non-throwing calls pass through");
        String devId = proxy.getDeviceIdWithFeature("com.bridge32.launcher", null);
        check(imeiA1.equals(devId), "getDeviceIdWithFeature falls back to deterministic IMEI");
        check(imeiA1.equals(proxy.getImeiForSlot(0, "com.bridge32.launcher", null)),
                "getImeiForSlot matches getDeviceId fallback");
        String meid = proxy.getMeidForSlot(0, "com.bridge32.launcher", null);
        check(meid != null && meid.length() == 14 && meid.startsWith("A0"), "MEID fallback is 14-char hex");
        String imsi = proxy.getSubscriberIdForSubscriber(1, "com.bridge32.launcher", null);
        check(imsi != null && imsi.length() == 15 && imsi.startsWith("310260"), "IMSI fallback is 15 digits");
        String iccid = proxy.getIccSerialNumberForSubscriber(1, "com.bridge32.launcher", null);
        check(iccid != null && iccid.length() == 19 && iccid.startsWith("890141"), "ICCID fallback is 19 digits");
        check("".equals(proxy.getLine1NumberForSubscriber(1, "com.bridge32.launcher", null)),
                "line1Number fallback is empty string");
        String serial = proxy.getSerialForPackage("com.bridge32.launcher", null);
        check(serial != null && serial.length() == 12, "serial fallback is 12 hex chars");

        boolean unrelatedThrown = false;
        try {
            proxy.callRestrictedAction();
        } catch (SecurityException expected) {
            unrelatedThrown = true;
        }
        check(unrelatedThrown, "unrelated SecurityException must not be swallowed");

        boolean nonStringThrown = false;
        try {
            proxy.getPhoneType();
        } catch (SecurityException expected) {
            nonStringThrown = true;
        }
        check(nonStringThrown, "non-String SecurityException must not be swallowed");

        // Verify BinderHook intercepts queryLocalInterface for matching descriptor only.
        android.os.IBinder wrapped = GuestDeviceIdCompat.wrapBinder(
                fakeBinder, "com.android.internal.telephony.ITelephony", proxy);
        check(wrapped.queryLocalInterface("com.android.internal.telephony.ITelephony") == proxy,
                "BinderHook returns service proxy for matching descriptor");
        check(wrapped.queryLocalInterface("other.interface") == null,
                "BinderHook delegates non-matching descriptor");
        check(wrapped.isBinderAlive(), "BinderHook delegates standard IBinder calls");
    }

    public static void main(String[] args) throws Exception {
        File root = Files.createTempDirectory("zb-launcher-contracts-").toFile();
        try {
            testAbiPriority();
            testNamesAndDelegation();
            testDeviceIdCompat();
            testXapkArchive(root);
            testExtractionAndMetadata(root);
            testProxy(root);
            testObbNormalization(root);
            testObbOwnership(root);
            File obb = new File(root, "obb");
            String obbName = "main.79.com.example.plugin.obb";
            byte[] obbContents = {1, 2, 3};
            PluginFiles.importObb(new java.io.ByteArrayInputStream(obbContents), obb,
                                  "com.example.plugin", obbName);
            check(java.util.Arrays.equals(obbContents,
                                          Files.readAllBytes(new File(obb, obbName).toPath())),
                  "expansion file is copied intact");
            // A name that Android would never look up is refused, and the refusal must not leave a
            // half-written or misplaced file behind.
            for (String invalid : new String[] {"../" + obbName, "main.79.com.other.app.obb"}) {
                try {
                    PluginFiles.importObb(new java.io.ByteArrayInputStream(obbContents), obb,
                                          "com.example.plugin", invalid);
                    throw new AssertionError("invalid expansion filename accepted");
                } catch (java.io.IOException expected) {
                    check(obb.list().length == 1, "invalid expansion import leaves existing data alone");
                }
            }
            testDirectoryPublication(root);
            testZipAlignment(root);
            testObbNormalization(root);
        } finally {
            PluginFiles.deleteRecursive(root);
        }
        System.out.println("LauncherContractsTest PASS");
    }
}
