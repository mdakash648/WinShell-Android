package com.pocketnt.app;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.ActivityNotFoundException;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.database.ContentObserver;
import android.media.AudioManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Window;
import android.view.WindowManager;
import android.widget.Toast;

/**
 * Bridges Android's live Wi-Fi, Bluetooth, Volume, and Brightness state to PocketNT's shell
 * (pntshell.exe Quick Settings & taskbar) without requiring root.
 *
 * Uses Android's official settings panels:
 * - Settings.Panel.ACTION_INTERNET_CONNECTIVITY for Wi-Fi (Android 10-16)
 * - Settings.ACTION_BLUETOOTH_SETTINGS for Bluetooth (Android 10-16)
 */
final class HardwareBridge {
    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";

    static final int FLAG_READY = 1;
    static final int FLAG_WIFI_ON = 1 << 1;
    static final int FLAG_WIFI_CONNECTED = 1 << 2;
    static final int FLAG_BT_ON = 1 << 3;
    static final int FLAG_BT_CONNECTED = 1 << 4;
    static final int FLAG_MUTED = 1 << 5;
    static final int FLAG_MOBILE_CONNECTED = 1 << 6;
    static final int FLAG_ETHERNET_CONNECTED = 1 << 7;

    private final Context app;
    private final Handler main;
    private Link link;
    private boolean watching;
    private int lastBrightness = -1;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            push();
        }
    };

    private ConnectivityManager.NetworkCallback wifiCallback;
    private ConnectivityManager.NetworkCallback defaultNetCallback;

    private final ContentObserver brightnessObserver;
    private final ContentObserver bluetoothObserver;

    HardwareBridge(Context app, Handler main) {
        this.app = app;
        this.main = main;
        this.brightnessObserver = new ContentObserver(main) {
            @Override
            public void onChange(boolean selfChange) {
                lastBrightness = readSystemBrightness();
                push();
            }
        };
        this.bluetoothObserver = new ContentObserver(main) {
            @Override
            public void onChange(boolean selfChange) {
                push();
            }
        };
    }

    void start(Link link) {
        this.link = link;
        if (!watching) {
            watching = true;
            IntentFilter filter = new IntentFilter();
            filter.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
            filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
            filter.addAction(BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED);
            filter.addAction(ACTION_VOLUME_CHANGED);
            try {
                if (Build.VERSION.SDK_INT >= 33) {
                    app.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
                } else {
                    app.registerReceiver(receiver, filter);
                }
            } catch (RuntimeException e) {
                Log.w(Kernel.TAG, "hw receiver", e);
            }
            try {
                ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
                if (cm != null) {
                    wifiCallback = new ConnectivityManager.NetworkCallback() {
                        @Override
                        public void onAvailable(Network network) {
                            main.post(HardwareBridge.this::push);
                        }

                        @Override
                        public void onLost(Network network) {
                            main.post(HardwareBridge.this::push);
                        }

                        @Override
                        public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                            main.post(HardwareBridge.this::push);
                        }
                    };
                    NetworkRequest req = new NetworkRequest.Builder()
                            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                            .build();
                    cm.registerNetworkCallback(req, wifiCallback);
                    defaultNetCallback = new ConnectivityManager.NetworkCallback() {
                        @Override
                        public void onAvailable(Network network) {
                            main.post(HardwareBridge.this::push);
                        }

                        @Override
                        public void onLost(Network network) {
                            main.post(HardwareBridge.this::push);
                        }

                        @Override
                        public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                            main.post(HardwareBridge.this::push);
                        }
                    };
                    cm.registerDefaultNetworkCallback(defaultNetCallback);
                }
            } catch (RuntimeException e) {
                Log.w(Kernel.TAG, "hw wifi callback", e);
            }
            try {
                app.getContentResolver().registerContentObserver(
                        Settings.System.getUriFor(Settings.System.SCREEN_BRIGHTNESS),
                        false, brightnessObserver);
            } catch (RuntimeException e) {
                Log.w(Kernel.TAG, "hw brightness observer", e);
            }
            try {
                app.getContentResolver().registerContentObserver(
                        Settings.Global.getUriFor(Settings.Global.BLUETOOTH_ON),
                        false, bluetoothObserver);
            } catch (RuntimeException e) {
                Log.w(Kernel.TAG, "hw bluetooth observer", e);
            }
        }
        lastBrightness = readSystemBrightness();
        push();
    }

    void stop() {
        link = null;
        if (!watching) return;
        watching = false;
        try {
            app.unregisterReceiver(receiver);
        } catch (RuntimeException ignored) {
        }
        try {
            ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
            if (cm != null && wifiCallback != null) cm.unregisterNetworkCallback(wifiCallback);
            if (cm != null && defaultNetCallback != null) cm.unregisterNetworkCallback(defaultNetCallback);
        } catch (RuntimeException ignored) {
        }
        wifiCallback = null;
        defaultNetCallback = null;
        try {
            app.getContentResolver().unregisterContentObserver(brightnessObserver);
        } catch (RuntimeException ignored) {
        }
        try {
            app.getContentResolver().unregisterContentObserver(bluetoothObserver);
        } catch (RuntimeException ignored) {
        }
    }

    boolean handle(String verb, String what, Activity front) {
        switch (verb) {
            case "hw_sync":
                push();
                return true;
            case "wifi_panel":
                openWifiPanel(front);
                return true;
            case "bluetooth_panel":
                openBluetoothPanel(front);
                return true;
            case "volume":
                setVolume(parsePercent(what));
                push();
                return true;
            case "mute":
                setMuted("1".equals(what.trim()));
                push();
                return true;
            case "brightness":
                setBrightness(parsePercent(what), front);
                push();
                return true;
            default:
                return false;
        }
    }

    void push() {
        Link l = link;
        if (l == null) return;
        int flags = FLAG_READY;

        boolean wifiOn = isWifiEnabled();
        if (wifiOn) flags |= FLAG_WIFI_ON;
        int transport = activeTransport();
        boolean wifiConn = transport == NetworkCapabilities.TRANSPORT_WIFI;
        boolean mobileConn = transport == NetworkCapabilities.TRANSPORT_CELLULAR;
        boolean ethConn = transport == NetworkCapabilities.TRANSPORT_ETHERNET;
        if (wifiConn) flags |= FLAG_WIFI_CONNECTED;
        if (mobileConn) flags |= FLAG_MOBILE_CONNECTED;
        if (ethConn) flags |= FLAG_ETHERNET_CONNECTED;

        if (isBluetoothEnabled()) flags |= FLAG_BT_ON;
        if (isBluetoothConnected()) flags |= FLAG_BT_CONNECTED;

        AudioManager am = app.getSystemService(AudioManager.class);
        int volPct = 70;
        boolean muted = false;
        if (am != null) {
            int max = Math.max(1, am.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
            int cur = am.getStreamVolume(AudioManager.STREAM_MUSIC);
            volPct = Math.round(cur * 100f / max);
            muted = am.isStreamMute(AudioManager.STREAM_MUSIC) || cur == 0;
        }
        if (muted) flags |= FLAG_MUTED;

        int briPct = lastBrightness >= 0 ? lastBrightness : readSystemBrightness();
        String ssid = wifiConn ? readWifiSsid() : "";
        l.hardware(flags, volPct, briPct, ssid);
    }

    private void openWifiPanel(Activity front) {
        Context from = front != null ? front : app;
        Intent intent = null;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            Intent panel = new Intent(Settings.Panel.ACTION_INTERNET_CONNECTIVITY);
            if (panel.resolveActivity(app.getPackageManager()) != null) intent = panel;
        }
        if (intent == null) intent = new Intent(Settings.ACTION_WIFI_SETTINGS);
        if (from == app) intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            from.startActivity(intent);
        } catch (ActivityNotFoundException e) {
            Toast.makeText(app, e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    private void openBluetoothPanel(Activity front) {
        Context from = front != null ? front : app;
        Intent intent = new Intent(Settings.ACTION_BLUETOOTH_SETTINGS);
        if (from == app) intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            from.startActivity(intent);
        } catch (ActivityNotFoundException e) {
            Toast.makeText(app, e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    private void setVolume(int percent) {
        AudioManager am = app.getSystemService(AudioManager.class);
        if (am == null) return;
        int max = Math.max(1, am.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
        int level = Math.round(percent * max / 100f);
        try {
            am.setStreamVolume(AudioManager.STREAM_MUSIC, level, 0);
        } catch (SecurityException e) {
            Log.w(Kernel.TAG, "setVolume denied", e);
        }
    }

    private void setMuted(boolean mute) {
        AudioManager am = app.getSystemService(AudioManager.class);
        if (am == null) return;
        try {
            am.adjustStreamVolume(AudioManager.STREAM_MUSIC,
                    mute ? AudioManager.ADJUST_MUTE : AudioManager.ADJUST_UNMUTE, 0);
        } catch (SecurityException e) {
            Log.w(Kernel.TAG, "setMuted denied", e);
        }
    }

    private void setBrightness(int percent, Activity front) {
        lastBrightness = percent;
        // Apply immediately to the current window without requiring any special permission.
        if (front != null) {
            Window w = front.getWindow();
            if (w != null) {
                WindowManager.LayoutParams p = w.getAttributes();
                p.screenBrightness = Math.max(0.01f, percent / 100f);
                w.setAttributes(p);
            }
        }
        // Also update system-wide brightness if the user granted WRITE_SETTINGS.
        if (Settings.System.canWrite(app)) {
            int val = Math.max(1, Math.min(255, Math.round(percent * 255f / 100f)));
            try {
                Settings.System.putInt(app.getContentResolver(), Settings.System.SCREEN_BRIGHTNESS_MODE,
                        Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL);
                Settings.System.putInt(app.getContentResolver(), Settings.System.SCREEN_BRIGHTNESS, val);
            } catch (RuntimeException e) {
                Log.w(Kernel.TAG, "system brightness write failed", e);
            }
        }
    }

    private int readSystemBrightness() {
        try {
            int raw = Settings.System.getInt(app.getContentResolver(), Settings.System.SCREEN_BRIGHTNESS, 180);
            return Math.max(0, Math.min(100, Math.round(raw * 100f / 255f)));
        } catch (RuntimeException e) {
            return 70;
        }
    }

    private boolean isWifiEnabled() {
        try {
            WifiManager wm = (WifiManager) app.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            return wm != null && wm.isWifiEnabled();
        } catch (RuntimeException e) {
            return false;
        }
    }

    /** Returns TRANSPORT_WIFI, TRANSPORT_CELLULAR, TRANSPORT_ETHERNET, or -1 if offline. */
    private int activeTransport() {
        try {
            ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
            if (cm == null) return -1;
            Network active = cm.getActiveNetwork();
            if (active != null) {
                NetworkCapabilities caps = cm.getNetworkCapabilities(active);
                if (caps != null) {
                    if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) return NetworkCapabilities.TRANSPORT_WIFI;
                    if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) return NetworkCapabilities.TRANSPORT_CELLULAR;
                    if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) return NetworkCapabilities.TRANSPORT_ETHERNET;
                    if (caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
                        for (Network net : cm.getAllNetworks()) {
                            if (net.equals(active)) continue;
                            NetworkCapabilities c = cm.getNetworkCapabilities(net);
                            if (c == null || !c.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) continue;
                            if (c.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) return NetworkCapabilities.TRANSPORT_WIFI;
                            if (c.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) return NetworkCapabilities.TRANSPORT_CELLULAR;
                            if (c.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) return NetworkCapabilities.TRANSPORT_ETHERNET;
                        }
                    }
                }
            }
            return -1;
        } catch (RuntimeException e) {
            return -1;
        }
    }

    @SuppressLint("MissingPermission")
    private String readWifiSsid() {
        try {
            WifiManager wm = (WifiManager) app.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            if (wm == null) return "";
            WifiInfo info = wm.getConnectionInfo();
            if (info == null) return "";
            String ssid = info.getSSID();
            if (ssid == null || ssid.equals("<unknown ssid>")) return "";
            if (ssid.startsWith("\"") && ssid.endsWith("\"") && ssid.length() >= 2) {
                ssid = ssid.substring(1, ssid.length() - 1);
            }
            return ssid;
        } catch (RuntimeException e) {
            return "";
        }
    }

    private boolean hasBluetoothConnect() {
        return Build.VERSION.SDK_INT < Build.VERSION_CODES.S
                || app.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
    }

    @SuppressLint("MissingPermission")
    private boolean isBluetoothEnabled() {
        // On Android 12-16, BluetoothAdapter.isEnabled() works without BLUETOOTH_CONNECT;
        // fall back to Settings.Global.BLUETOOTH_ON if any OEM restricts the adapter call.
        try {
            BluetoothManager bm = app.getSystemService(BluetoothManager.class);
            BluetoothAdapter adapter = bm != null ? bm.getAdapter() : BluetoothAdapter.getDefaultAdapter();
            if (adapter != null) return adapter.isEnabled();
        } catch (RuntimeException e) {
            Log.w(Kernel.TAG, "bt adapter isEnabled fallback", e);
        }
        try {
            return Settings.Global.getInt(app.getContentResolver(), Settings.Global.BLUETOOTH_ON, 0) != 0;
        } catch (RuntimeException e) {
            return false;
        }
    }

    @SuppressLint("MissingPermission")
    private boolean isBluetoothConnected() {
        if (!hasBluetoothConnect()) return false;
        try {
            BluetoothManager bm = app.getSystemService(BluetoothManager.class);
            BluetoothAdapter adapter = bm != null ? bm.getAdapter() : BluetoothAdapter.getDefaultAdapter();
            if (adapter == null || !adapter.isEnabled()) return false;
            return adapter.getProfileConnectionState(BluetoothProfile.A2DP) == BluetoothProfile.STATE_CONNECTED
                    || adapter.getProfileConnectionState(BluetoothProfile.HEADSET) == BluetoothProfile.STATE_CONNECTED;
        } catch (RuntimeException e) {
            return false;
        }
    }

    private static int parsePercent(String text) {
        try {
            return Math.max(0, Math.min(100, Integer.parseInt(text.trim())));
        } catch (NumberFormatException e) {
            return 0;
        }
    }
}
