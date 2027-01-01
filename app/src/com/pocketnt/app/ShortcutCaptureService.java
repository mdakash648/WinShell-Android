package com.pocketnt.app;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.AccessibilityServiceInfo;
import android.content.Context;
import android.os.Build;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityManager;

import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Optional AccessibilityService for Android 10-16 that captures physical keyboard system keys
 * (Win/Meta, Win+Tab, Win+D, Win+*, Alt+Tab, Caps Lock, Num Lock, Scroll Lock) before Android's
 * PhoneWindowManager intercepts them. Active only while a WinShell window is focused with its menu
 * bar hidden; all other apps and keys pass straight through untouched.
 */
public final class ShortcutCaptureService extends AccessibilityService {
    private static final Object LOCK = new Object();
    private static final Map<Integer, Integer> captured = new HashMap<>();
    private static Object activeOwner;
    private static Link activeLink;
    private static boolean active;

    static void setActive(Object owner, Link link, boolean on) {
        synchronized (LOCK) {
            if (on && link != null) {
                if (activeLink != null && activeLink != link) releaseLocked(activeLink);
                activeOwner = owner;
                activeLink = link;
                active = true;
            } else if (owner == null || activeOwner == owner) {
                if (activeLink != null) releaseLocked(activeLink);
                activeOwner = null;
                activeLink = null;
                active = false;
            }
        }
    }

    static boolean isEnabled(Context ctx) {
        AccessibilityManager am = ctx.getSystemService(AccessibilityManager.class);
        if (am == null) return false;
        List<AccessibilityServiceInfo> enabled =
                am.getEnabledAccessibilityServiceList(AccessibilityServiceInfo.FEEDBACK_ALL_MASK);
        String pkg = ctx.getPackageName();
        String cls = ShortcutCaptureService.class.getName();
        for (AccessibilityServiceInfo info : enabled) {
            if (info.getResolveInfo() == null || info.getResolveInfo().serviceInfo == null) continue;
            if (pkg.equals(info.getResolveInfo().serviceInfo.packageName)
                    && cls.equals(info.getResolveInfo().serviceInfo.name)) {
                return true;
            }
        }
        return false;
    }

    private static void releaseLocked(Link link) {
        if (captured.isEmpty()) return;
        link.key(0, true);
        for (int vk : captured.values()) link.key(vk, false);
        captured.clear();
    }

    private static boolean isPhysicalEvent(KeyEvent event) {
        InputDevice d = event.getDevice();
        return d != null && !d.isVirtual();
    }

    @Override
    protected boolean onKeyEvent(KeyEvent event) {
        // Android 17+ handles full shortcut capture natively via setKeyboardCaptureEnabled(true).
        if (Build.VERSION.SDK_INT >= 37) return false;
        final int keyCode = event.getKeyCode();
        final int action = event.getAction();
        synchronized (LOCK) {
            final Link link = activeLink;
            if (!active || link == null) {
                if (link != null) releaseLocked(link);
                return false;
            }
            if (action == KeyEvent.ACTION_UP) {
                Integer vk = captured.remove(keyCode);
                if (vk == null) return false;
                link.key(vk, false);
                return true;
            }
            if (action != KeyEvent.ACTION_DOWN) return false;
            if (!isPhysicalEvent(event) || event.isSystem()) return false;

            boolean isMeta = keyCode == KeyEvent.KEYCODE_META_LEFT || keyCode == KeyEvent.KEYCODE_META_RIGHT;
            boolean isAlt = keyCode == KeyEvent.KEYCODE_ALT_LEFT || keyCode == KeyEvent.KEYCODE_ALT_RIGHT;
            boolean isLock = keyCode == KeyEvent.KEYCODE_CAPS_LOCK
                    || keyCode == KeyEvent.KEYCODE_NUM_LOCK
                    || keyCode == KeyEvent.KEYCODE_SCROLL_LOCK;
            boolean metaActive = captured.containsKey(KeyEvent.KEYCODE_META_LEFT)
                    || captured.containsKey(KeyEvent.KEYCODE_META_RIGHT)
                    || event.isMetaPressed();
            boolean altLeftActive = captured.containsKey(KeyEvent.KEYCODE_ALT_LEFT)
                    || (event.getMetaState() & KeyEvent.META_ALT_LEFT_ON) != 0;
            boolean altRightActive = captured.containsKey(KeyEvent.KEYCODE_ALT_RIGHT)
                    || (event.getMetaState() & KeyEvent.META_ALT_RIGHT_ON) != 0;
            boolean altActive = altLeftActive || altRightActive || event.isAltPressed();
            boolean ctrlShiftEsc = keyCode == KeyEvent.KEYCODE_ESCAPE
                    && event.isCtrlPressed() && event.isShiftPressed();

            // Leave Ctrl+Space, Meta+Space, and Alt+Space (including Ctrl+Alt+Space keyboard toggle) to PanelView/Android.
            if (keyCode == KeyEvent.KEYCODE_SPACE && (event.isCtrlPressed() || metaActive || altActive)) {
                return false;
            }

            boolean want = isMeta || isAlt || isLock || metaActive || altActive || ctrlShiftEsc;
            if (!want) return false;

            if (keyCode >= KeyEvent.KEYCODE_NUMPAD_0 && keyCode <= KeyEvent.KEYCODE_NUMPAD_DOT
                    && keyCode != KeyEvent.KEYCODE_NUMPAD_DIVIDE
                    && keyCode != KeyEvent.KEYCODE_NUMPAD_MULTIPLY
                    && keyCode != KeyEvent.KEYCODE_NUMPAD_SUBTRACT
                    && keyCode != KeyEvent.KEYCODE_NUMPAD_ADD
                    && !event.isNumLockOn()) {
                return false;
            }

            int vk = PanelView.virtualKey(keyCode);
            if (vk == 0) return false;

            captured.put(keyCode, vk);
            boolean command = event.isCtrlPressed() || metaActive || altLeftActive || isMeta || isAlt || isLock || ctrlShiftEsc;
            int ch = command ? 0 : event.getUnicodeChar();
            link.key(vk, true, ch > 0 && PanelView.usCharacter(keyCode, false) != 0 ? ch : 0);
            return true;
        }
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event) {
        // Not used; we only filter hardware keyboard shortcuts while WinShell is focused.
    }

    @Override
    public void onInterrupt() {
        synchronized (LOCK) {
            if (activeLink != null) releaseLocked(activeLink);
        }
    }

    @Override
    public void onDestroy() {
        synchronized (LOCK) {
            if (activeLink != null) releaseLocked(activeLink);
            activeOwner = null;
            activeLink = null;
            active = false;
        }
        super.onDestroy();
    }
}
