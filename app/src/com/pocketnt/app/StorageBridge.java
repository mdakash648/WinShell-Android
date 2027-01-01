package com.pocketnt.app;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Discovers mounted SD cards and external USB OTG storage volumes (including multiple drives on a
 * hub) as direct POSIX mount paths and maps each to a Windows drive letter (E:..X:).
 *
 * No SAF/DocumentFile copy layer sits in between: once Android mounts a volume under /storage/<UUID>
 * and MANAGE_EXTERNAL_STORAGE (or WRITE_EXTERNAL_STORAGE on Android 10) is granted, the NT kernel
 * accesses the POSIX directory directly and shares live hotplug updates across every process via
 * shared memory (SLOT_VOLUMES).
 */
final class StorageBridge {
    private static final String TAG = Kernel.TAG;
    private static final char FIRST_LETTER = 'E';
    private static final char LAST_LETTER = 'X';  // Y: is kept for the optical disc drive
    private static final int[] RESCAN_DELAYS_MS = {0, 500, 1500, 3500};

    static final class Volume {
        final char letter;
        final String path;
        final String label;

        Volume(char letter, String path, String label) {
            this.letter = letter;
            this.path = path;
            this.label = label;
        }
    }

    private static final Object STATE_LOCK = new Object();
    private static final Map<String, Character> ASSIGNED = new LinkedHashMap<>();
    private static volatile List<Volume> latest = Collections.emptyList();

    private final Context app;
    private final Handler main;
    private final ExecutorService worker = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "pocketnt-storage");
        t.setDaemon(true);
        return t;
    });

    private volatile Link link;
    private boolean watching;
    private String lastEncoded;
    private Object api30Watcher;

    private final Runnable runScan = this::scanAndPushAsync;
    private final List<Runnable> pendingScans = new ArrayList<>();

    private final BroadcastReceiver mediaReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            scheduleRescans();
        }
    };

    private final BroadcastReceiver usbReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            scheduleRescans();
        }
    };

    StorageBridge(Context app, Handler main) {
        this.app = app.getApplicationContext();
        this.main = main;
    }

    void start(Link target) {
        this.link = target;
        this.lastEncoded = null;
        if (!watching) {
            watching = true;
            registerReceiver(mediaReceiver, mediaFilter());
            registerReceiver(usbReceiver, usbFilter());
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                api30Watcher = Api30Watcher.register(app, this::scheduleRescans);
            }
        }
        // Always publish an initial snapshot so SLOT_VOLUMES matches the current hardware state.
        scanAndPushAsync();
    }

    void stop() {
        link = null;
        lastEncoded = null;
        clearPendingScans();
        if (!watching) return;
        watching = false;
        try {
            app.unregisterReceiver(mediaReceiver);
        } catch (RuntimeException ignored) {
        }
        try {
            app.unregisterReceiver(usbReceiver);
        } catch (RuntimeException ignored) {
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && api30Watcher != null) {
            Api30Watcher.unregister(app, api30Watcher);
        }
        api30Watcher = null;
    }

    void refreshNow() {
        if (link == null) return;
        scanAndPushAsync();
    }

    private void registerReceiver(BroadcastReceiver r, IntentFilter filter) {
        try {
            if (Build.VERSION.SDK_INT >= 33) {
                app.registerReceiver(r, filter, Context.RECEIVER_EXPORTED);
            } else {
                app.registerReceiver(r, filter);
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "storage receiver registration failed", e);
        }
    }

    private static IntentFilter mediaFilter() {
        IntentFilter filter = new IntentFilter();
        filter.addAction(Intent.ACTION_MEDIA_MOUNTED);
        filter.addAction(Intent.ACTION_MEDIA_UNMOUNTED);
        filter.addAction(Intent.ACTION_MEDIA_REMOVED);
        filter.addAction(Intent.ACTION_MEDIA_EJECT);
        filter.addAction(Intent.ACTION_MEDIA_BAD_REMOVAL);
        filter.addDataScheme("file");
        return filter;
    }

    private static IntentFilter usbFilter() {
        IntentFilter filter = new IntentFilter();
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        return filter;
    }

    private void clearPendingScans() {
        main.removeCallbacks(runScan);
        for (Runnable r : pendingScans) main.removeCallbacks(r);
        pendingScans.clear();
    }

    private void scheduleRescans() {
        clearPendingScans();
        for (int delay : RESCAN_DELAYS_MS) {
            if (delay == 0) {
                main.post(runScan);
            } else {
                Runnable r = this::scanAndPushAsync;
                pendingScans.add(r);
                main.postDelayed(r, delay);
            }
        }
    }

    private void scanAndPushAsync() {
        final Link target = link;
        if (target == null) return;
        worker.execute(() -> {
            if (link != target) return;
            List<Volume> vols = scan(app);
            String encoded = encode(vols);
            synchronized (this) {
                if (link != target) return;
                if (encoded.equals(lastEncoded)) return;
                lastEncoded = encoded;
            }
            Log.i(TAG, "external storage update: " + (encoded.isEmpty() ? "none" : encoded.replace('\t', ' ')));
            target.volumes(encoded);
        });
    }

    /** Returns --drive specifications for volumes already mounted when starting Windows. */
    static List<String> bootSpecs(Context ctx) {
        List<Volume> vols = scan(ctx);
        List<String> specs = new ArrayList<>(vols.size());
        for (Volume v : vols) {
            if (v.path.indexOf('=') >= 0 || v.path.indexOf('\n') >= 0 || v.path.indexOf('\r') >= 0) continue;
            String label = v.label.replace('=', '-');
            specs.add(label.isEmpty() ? v.letter + "=" + v.path : v.letter + "=" + v.path + "=" + label);
        }
        return specs;
    }

    static List<Volume> activeVolumes(Context ctx) {
        List<Volume> current = latest;
        if (!current.isEmpty() || !Older.mayUseFiles(ctx)) return current;
        return scan(ctx);
    }

    static File directoryFor(Context ctx, char upperLetter) {
        if (upperLetter < FIRST_LETTER || upperLetter > LAST_LETTER) return null;
        for (Volume v : activeVolumes(ctx)) {
            if (v.letter == upperLetter) return new File(v.path);
        }
        return null;
    }

    private static String encode(List<Volume> vols) {
        StringBuilder sb = new StringBuilder();
        for (Volume v : vols) {
            if (v.path.indexOf('\t') >= 0 || v.path.indexOf('\n') >= 0 || v.path.indexOf('\r') >= 0) continue;
            if (sb.length() > 0) sb.append('\t');
            sb.append(v.letter).append('\t').append(v.path).append('\t').append(v.label);
        }
        return sb.toString();
    }

    private static final class Candidate {
        final String path;
        final String label;
        final boolean sdLike;

        Candidate(String path, String label, boolean sdLike) {
            this.path = path;
            this.label = label;
            this.sdLike = sdLike;
        }
    }

    static List<Volume> scan(Context ctx) {
        if (!Older.mayUseFiles(ctx)) {
            synchronized (STATE_LOCK) {
                ASSIGNED.clear();
                latest = Collections.emptyList();
                return latest;
            }
        }
        String primaryPath = canonical(WindowsFiles.storage());
        Map<String, Candidate> found = new LinkedHashMap<>();
        List<File> appExtRoots = externalRootsFromAppDirs(ctx);

        try {
            StorageManager sm = ctx.getSystemService(StorageManager.class);
            if (sm != null) {
                for (StorageVolume sv : sm.getStorageVolumes()) {
                    if (sv.isPrimary()) continue;
                    String state = sv.getState();
                    if (!Environment.MEDIA_MOUNTED.equals(state) && !Environment.MEDIA_MOUNTED_READ_ONLY.equals(state)) {
                        continue;
                    }
                    File dir = resolveDirectory(sv, appExtRoots);
                    String canon = usableMountPath(dir, primaryPath);
                    if (canon == null || found.containsKey(canon)) continue;
                    String desc = sanitizeLabel(sv.getDescription(ctx));
                    boolean sdLike = isSdDescription(desc);
                    if (desc.isEmpty()) desc = defaultLabel(dir.getName(), sdLike);
                    found.put(canon, new Candidate(canon, desc, sdLike));
                }
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "StorageManager enumeration failed", e);
        }

        // Fallback scan covers OEM ROMs or multi-port OTG hubs that mount /storage/<UUID> before
        // updating getStorageVolumes().
        File storageRoot = new File("/storage");
        File[] children = storageRoot.listFiles();
        if (children != null) {
            for (File child : children) {
                String name = child.getName();
                if (name.startsWith(".") || "emulated".equals(name) || "self".equals(name) || "enc_emulated".equals(name)) {
                    continue;
                }
                String canon = usableMountPath(child, primaryPath);
                if (canon == null || found.containsKey(canon)) continue;
                found.put(canon, new Candidate(canon, defaultLabel(name, false), false));
            }
        }

        List<Candidate> ordered = new ArrayList<>(found.values());
        ordered.sort(Comparator.<Candidate, Boolean>comparing(c -> !c.sdLike).thenComparing(c -> c.path));

        synchronized (STATE_LOCK) {
            Set<String> presentPaths = found.keySet();
            ASSIGNED.entrySet().removeIf(entry -> !presentPaths.contains(entry.getKey()));

            Set<Character> usedLetters = new HashSet<>(ASSIGNED.values());
            for (Candidate c : ordered) {
                if (ASSIGNED.containsKey(c.path)) continue;
                char next = firstFreeLetter(usedLetters);
                if (next == 0) break;
                ASSIGNED.put(c.path, next);
                usedLetters.add(next);
            }

            List<Volume> result = new ArrayList<>(ASSIGNED.size());
            for (Map.Entry<String, Character> entry : ASSIGNED.entrySet()) {
                Candidate c = found.get(entry.getKey());
                if (c != null) result.add(new Volume(entry.getValue(), c.path, c.label));
            }
            result.sort(Comparator.comparingInt(v -> v.letter));
            latest = Collections.unmodifiableList(result);
            return latest;
        }
    }

    private static char firstFreeLetter(Set<Character> used) {
        for (char c = FIRST_LETTER; c <= LAST_LETTER; c++) {
            if (!used.contains(c)) return c;
        }
        return 0;
    }

    private static List<File> externalRootsFromAppDirs(Context ctx) {
        List<File> roots = new ArrayList<>();
        try {
            File[] dirs = ctx.getExternalFilesDirs(null);
            if (dirs == null) return roots;
            for (File d : dirs) {
                if (d == null) continue;
                String p = d.getAbsolutePath();
                int idx = p.indexOf("/Android/data/");
                if (idx > 0) roots.add(new File(p.substring(0, idx)));
            }
        } catch (RuntimeException ignored) {
        }
        return roots;
    }

    private static File resolveDirectory(StorageVolume sv, List<File> appExtRoots) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            File dir = Api30Watcher.directoryOf(sv);
            if (dir != null) return dir;
        }
        String uuid = sv.getUuid();
        if (uuid != null && !uuid.isEmpty()) {
            File direct = new File("/storage/" + uuid);
            if (direct.isDirectory()) return direct;
            for (File root : appExtRoots) {
                if (uuid.equalsIgnoreCase(root.getName())) return root;
            }
        }
        return null;
    }

    private static String usableMountPath(File dir, String primaryPath) {
        if (dir == null) return null;
        String canon = canonical(dir);
        if (canon == null || canon.equals("/") || canon.equals("/storage")
                || canon.equals("/storage/emulated") || canon.startsWith("/storage/emulated/")
                || canon.equals("/storage/self") || canon.startsWith("/storage/self/")
                || canon.equals("/storage/enc_emulated")) {
            return null;
        }
        if (primaryPath != null && canon.equals(primaryPath)) return null;
        try {
            if (!dir.isDirectory() || !dir.canRead()) return null;
            if (dir.list() == null) return null;
            return canon;
        } catch (SecurityException e) {
            return null;
        }
    }

    private static String canonical(File f) {
        if (f == null) return null;
        try {
            return f.getCanonicalPath();
        } catch (IOException e) {
            return f.getAbsolutePath();
        }
    }

    private static boolean isSdDescription(String desc) {
        String lower = desc.toLowerCase(Locale.ROOT);
        return lower.contains("sd card") || lower.contains("sdcard") || lower.contains("microsd")
                || lower.equals("sd") || lower.contains(" sd ");
    }

    private static String defaultLabel(String dirName, boolean sdLike) {
        if (sdLike) return "SD Card";
        if (dirName == null || dirName.isEmpty()) return "USB Drive";
        return "USB (" + sanitizeLabel(dirName) + ")";
    }

    private static String sanitizeLabel(String raw) {
        if (raw == null) return "";
        String clean = raw.replace('\t', ' ').replace('\r', ' ').replace('\n', ' ').trim();
        while (clean.contains("  ")) clean = clean.replace("  ", " ");
        if (clean.length() > 60) clean = clean.substring(0, 60).trim();
        return clean;
    }

    /** Isolates API 30 StorageVolume methods so Android 10 (API 29) never loads unavailable classes. */
    private static final class Api30Watcher {
        static File directoryOf(StorageVolume sv) {
            return sv.getDirectory();
        }

        static Object register(Context ctx, Runnable onChange) {
            StorageManager sm = ctx.getSystemService(StorageManager.class);
            if (sm == null) return null;
            StorageManager.StorageVolumeCallback cb = new StorageManager.StorageVolumeCallback() {
                @Override
                public void onStateChanged(StorageVolume volume) {
                    onChange.run();
                }
            };
            try {
                sm.registerStorageVolumeCallback(ctx.getMainExecutor(), cb);
                return cb;
            } catch (RuntimeException e) {
                Log.w(TAG, "StorageVolumeCallback registration failed", e);
                return null;
            }
        }

        static void unregister(Context ctx, Object token) {
            StorageManager sm = ctx.getSystemService(StorageManager.class);
            if (sm == null || !(token instanceof StorageManager.StorageVolumeCallback)) return;
            try {
                sm.unregisterStorageVolumeCallback((StorageManager.StorageVolumeCallback) token);
            } catch (RuntimeException ignored) {
            }
        }
    }
}
