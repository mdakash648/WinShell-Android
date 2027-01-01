#include "quick.hpp"

#include "taskbar.hpp"
#include "texts.hpp"
#include "tray.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

using ui::px;

namespace quick {

static HWND g_window;
static bool g_shown;
static HardwareState g_hw;

enum class Drag { None, Brightness, Volume };
static Drag g_drag = Drag::None;

enum class Hit { None, WifiTile, BtTile, StyleTile, BrightSlider, VolIcon, VolSlider, Notifications, Settings };
static Hit g_hover = Hit::None;

static int g_width, g_height;
static int g_wheel_bri = 0, g_wheel_vol = 0;

static RECT tile_rect(int col) {
    const int pad = px(16), gap = px(10), top = px(16);
    const int w = (g_width - pad * 2 - gap * 2) / 3;
    const int left = pad + col * (w + gap);
    return {left, top, left + w, top + px(68)};
}

static RECT bright_row_rect() { return {px(12), px(96), g_width - px(12), px(140)}; }
static RECT bright_icon_rect() { return {px(16), px(102), px(48), px(134)}; }
static RECT bright_track_rect() { return {px(54), px(102), g_width - px(56), px(134)}; }
static RECT bright_val_rect() { return {g_width - px(52), px(102), g_width - px(16), px(134)}; }

static RECT vol_row_rect() { return {px(12), px(140), g_width - px(12), px(184)}; }
static RECT vol_icon_rect() { return {px(16), px(146), px(48), px(178)}; }
static RECT vol_track_rect() { return {px(54), px(146), g_width - px(56), px(178)}; }
static RECT vol_val_rect() { return {g_width - px(52), px(146), g_width - px(16), px(178)}; }

static RECT footer_rect() { return {0, px(196), g_width, g_height}; }
static RECT notif_btn_rect() { return {g_width - px(88), px(204), g_width - px(52), px(236)}; }
static RECT settings_btn_rect() { return {g_width - px(48), px(204), g_width - px(12), px(236)}; }

Battery battery() {
    Battery b;
    SYSTEM_POWER_STATUS s{};
    if (!GetSystemPowerStatus(&s)) return b;
    if (s.BatteryLifePercent <= 100 && !(s.BatteryFlag & 128)) {
        b.present = true;
        b.percent = s.BatteryLifePercent;
    }
    b.ac_online = (s.ACLineStatus == 1);
    b.charging = (s.BatteryFlag & 8) != 0 || (b.ac_online && b.percent >= 0 && b.percent < 100);
    return b;
}

void draw_battery_icon(Canvas &c, RECT box, const Battery &b, COLORREF color) {
    // Draw a crisp battery outline + fill level directly so it looks sharp at every DPI
    // regardless of icon font version.
    const int bw = px(20), bh = px(11), cap_w = px(2), cap_h = px(5);
    const int left = (box.left + box.right - bw - cap_w) / 2;
    const int top = (box.top + box.bottom - bh) / 2;
    const RECT body{left, top, left + bw, top + bh};
    const RECT inner{left + px(1), top + px(1), left + bw - px(1), top + bh - px(1)};
    const RECT cap{body.right, top + (bh - cap_h) / 2, body.right + cap_w, top + (bh + cap_h) / 2};

    COLORREF fill_color = color;
    if (b.charging) fill_color = RGB(76, 209, 120);
    else if (b.present && b.percent <= 20) fill_color = RGB(255, 92, 92);

    c.round(body, px(2), color, 220);
    c.round(inner, px(1), ui::kBar);
    c.round(cap, px(1), color, 220);

    if (b.present && b.percent > 0) {
        const int pad = px(2);
        const int max_w = std::max(1, static_cast<int>(inner.right - inner.left) - pad * 2);
        const int fw = std::max(px(2), MulDiv(max_w, std::clamp(b.percent, 0, 100), 100));
        c.round({inner.left + pad, inner.top + pad, inner.left + pad + fw, inner.bottom - pad}, px(1), fill_color);
    }
}

void draw_signal_icon(Canvas &c, RECT box, COLORREF color) {
    // Crisp 4-bar rising mobile data signal icon that renders sharply at every DPI and font set.
    const int bar_w = std::max(2, px(2));
    const int gap = std::max(1, px(2));
    const int total_w = 4 * bar_w + 3 * gap;
    const int max_h = px(12);
    const int left = (box.left + box.right - total_w) / 2;
    const int bottom = (box.top + box.bottom + max_h) / 2;
    for (int i = 0; i < 4; i++) {
        const int bh = std::max(px(3), MulDiv(max_h, i + 1, 4));
        const int x = left + i * (bar_w + gap);
        c.round({x, bottom - bh, x + bar_w, bottom}, px(1), color);
    }
}

const HardwareState &state() { return g_hw; }

void set_hardware_state(const HardwareState &s) {
    g_hw = s;
    g_hw.volume = std::clamp(g_hw.volume, 0, 100);
    g_hw.brightness = std::clamp(g_hw.brightness, 0, 100);
    if (g_shown) {
        // Redraw lazily on next line below via helper.
        InvalidateRect(g_window, nullptr, FALSE);
        // Layered window: redraw directly.
        SendMessageW(g_window, WM_APP + 1, 0, 0);
    }
    taskbar::changed();
}

static Hit hit_at(POINT p) {
    for (int i = 0; i < 3; i++) {
        RECT r = tile_rect(i);
        if (PtInRect(&r, p)) return i == 0 ? Hit::WifiTile : i == 1 ? Hit::BtTile : Hit::StyleTile;
    }
    RECT r = bright_track_rect();
    if (PtInRect(&r, p)) return Hit::BrightSlider;
    r = vol_icon_rect();
    if (PtInRect(&r, p)) return Hit::VolIcon;
    r = vol_track_rect();
    if (PtInRect(&r, p)) return Hit::VolSlider;
    r = notif_btn_rect();
    if (PtInRect(&r, p)) return Hit::Notifications;
    r = settings_btn_rect();
    if (PtInRect(&r, p)) return Hit::Settings;
    return Hit::None;
}

static int slider_value(const RECT &track, int x) {
    const int margin = px(8);
    const int left = track.left + margin;
    const int span = std::max(1, static_cast<int>(track.right - margin - left));
    return std::clamp(MulDiv(x - left, 100, span), 0, 100);
}

static void draw_tile(Canvas &c, int col, wchar_t glyph, const wchar_t *title, const wchar_t *sub, bool active, Hit id, bool signal_icon = false) {
    const RECT r = tile_rect(col);
    const bool hover = (g_hover == id);
    COLORREF bg = active ? ui::kAccent : (hover ? ui::kActive : ui::kHover);
    COLORREF fg = active ? RGB(16, 16, 16) : ui::kText;
    COLORREF sub_fg = active ? RGB(24, 24, 24) : ui::kFaint;
    c.round(r, px(6), bg);
    const RECT icon_box{r.left + px(4), r.top + px(6), r.right - px(4), r.top + px(32)};
    if (signal_icon) draw_signal_icon(c, icon_box, fg);
    else c.symbol(glyph, icon_box, fg, 16);
    c.text(title, {r.left + px(4), r.top + px(32), r.right - px(4), r.top + px(48)}, fg, ui::font(11, true), DT_CENTER);
    c.text(sub, {r.left + px(4), r.top + px(47), r.right - px(4), r.bottom - px(4)}, sub_fg, ui::font(10), DT_CENTER);
}

static void draw_slider(Canvas &c, const RECT &icon_r, const RECT &track_r, const RECT &val_r, wchar_t glyph, int value, bool dimmed, Hit icon_id) {
    if (icon_id != Hit::None && g_hover == icon_id) c.round(icon_r, px(4), ui::kHover);
    c.symbol(glyph, icon_r, dimmed ? ui::kFaint : ui::kText, 15);

    const int margin = px(8);
    const int left = track_r.left + margin, right = track_r.right - margin;
    const int mid_y = (track_r.top + track_r.bottom) / 2;
    const int bar_h = px(4);
    const int fill_x = left + MulDiv(right - left, std::clamp(value, 0, 100), 100);

    c.round({left, mid_y - bar_h / 2, right, mid_y + bar_h / 2}, bar_h / 2, ui::kBorder);
    if (fill_x > left) c.round({left, mid_y - bar_h / 2, fill_x, mid_y + bar_h / 2}, bar_h / 2, dimmed ? ui::kFaint : ui::kAccent);

    const int outer = px(18), inner = px(10);
    c.round({fill_x - outer / 2, mid_y - outer / 2, fill_x + outer / 2, mid_y + outer / 2}, outer / 2, ui::kActive);
    c.round({fill_x - inner / 2, mid_y - inner / 2, fill_x + inner / 2, mid_y + inner / 2}, inner / 2, dimmed ? ui::kFaint : ui::kAccent);

    wchar_t pct[16];
    wsprintfW(pct, L"%d%%", value);
    c.text(pct, val_r, ui::kFaint, ui::font(11), DT_RIGHT);
}

static void draw() {
    if (!g_shown) return;
    RECT work = ui::work_area();
    g_width = px(352);
    g_height = px(244);

    Canvas c(g_width, g_height);
    c.fill({0, 0, g_width, g_height}, ui::kPanel);

    const bool net_mobile = !g_hw.wifi_connected && g_hw.mobile_connected;
    const bool net_eth = !g_hw.wifi_connected && !g_hw.mobile_connected && g_hw.ethernet_connected;
    const wchar_t *net_title = net_mobile ? text_of(Text::MobileData)
        : net_eth ? text_of(Text::Ethernet) : text_of(Text::WiFi);
    const wchar_t *net_sub = g_hw.wifi_connected
        ? (g_hw.wifi_name[0] ? g_hw.wifi_name : text_of(Text::Connected))
        : (net_mobile || net_eth) ? text_of(Text::Connected)
        : text_of(g_hw.wifi_on ? Text::On : Text::Off);
    const bool net_active = g_hw.wifi_connected || net_mobile || net_eth || g_hw.wifi_on;
    const wchar_t net_glyph = net_eth ? 0xE839 : (net_active ? 0xE701 : 0xEB55);
    const wchar_t *bt_sub = g_hw.bt_connected ? text_of(Text::Connected)
        : text_of(g_hw.bt_on ? Text::On : Text::Off);
    const wchar_t *style_sub = text_of(taskbar::icons_only() ? Text::IconsOnlyShort : Text::Labels);

    draw_tile(c, 0, net_glyph, net_title, net_sub, net_active, Hit::WifiTile, net_mobile);
    draw_tile(c, 1, 0xE702, text_of(Text::Bluetooth), bt_sub, g_hw.bt_on, Hit::BtTile);
    draw_tile(c, 2, 0xE89F, text_of(Text::Labels), style_sub, taskbar::icons_only(), Hit::StyleTile);

    draw_slider(c, bright_icon_rect(), bright_track_rect(), bright_val_rect(), 0xE706, g_hw.brightness, false, Hit::None);
    const wchar_t vol_glyph = (g_hw.muted || g_hw.volume == 0) ? 0xE74F : 0xE767;
    draw_slider(c, vol_icon_rect(), vol_track_rect(), vol_val_rect(), vol_glyph, g_hw.muted ? 0 : g_hw.volume, g_hw.muted, Hit::VolIcon);

    // Subtle divider above footer.
    RECT foot = footer_rect();
    c.fill({0, foot.top, g_width, foot.top + 1}, ui::kBorder);

    // Battery status on the left of footer.
    const Battery b = battery();
    if (b.present) {
        draw_battery_icon(c, {px(14), foot.top, px(42), foot.bottom}, b, ui::kText);
        wchar_t label[64];
        if (b.charging) wsprintfW(label, L"%d%% · %s", b.percent, text_of(Text::Charging));
        else wsprintfW(label, L"%d%%", b.percent);
        c.text(label, {px(44), foot.top, g_width - px(96), foot.bottom}, ui::kText, ui::font(12));
    } else if (!g_hw.bridge_ready) {
        c.text(text_of(Text::NeedsBridge), {px(16), foot.top, g_width - px(96), foot.bottom}, ui::kFaint, ui::font(11));
    }

    // Notifications & Settings buttons on the right of footer.
    RECT nr = notif_btn_rect();
    if (g_hover == Hit::Notifications) c.round(nr, px(4), ui::kHover);
    c.symbol(0xEA8F, nr, ui::kText, 14);
    if (tray::unread() > 0) c.round({nr.right - px(10), nr.top + px(6), nr.right - px(4), nr.top + px(12)}, px(3), ui::kAccent);

    RECT sr = settings_btn_rect();
    if (g_hover == Hit::Settings) c.round(sr, px(4), ui::kHover);
    c.symbol(0xE713, sr, ui::kText, 14);

    c.panel(px(8), ui::kBorder);
    c.show(g_window, work.right - px(12) - g_width, work.bottom - px(12) - g_height);
}

static void send_slider(Drag d) {
    if (!g_hw.bridge_ready) return;
    if (d == Drag::Brightness) {
        ui::to_android(L"brightness", std::to_wstring(g_hw.brightness).c_str());
    } else if (d == Drag::Volume) {
        ui::to_android(L"volume", std::to_wstring(g_hw.muted ? 0 : g_hw.volume).c_str());
    }
}

void hide() {
    if (!g_shown) return;
    g_shown = false;
    g_drag = Drag::None;
    g_hover = Hit::None;
    g_wheel_bri = 0;
    g_wheel_vol = 0;
    ShowWindow(g_window, SW_HIDE);
    taskbar::changed();
}

static void step_brightness(int steps) {
    if (!steps) return;
    const int next = std::clamp(g_hw.brightness + steps * 5, 0, 100);
    if (next == g_hw.brightness) return;
    g_hw.brightness = next;
    if (g_shown) draw();
    send_slider(Drag::Brightness);
    taskbar::changed();
}

static void step_volume(int steps) {
    if (!steps) return;
    const bool was_muted = g_hw.muted;
    int base = g_hw.muted ? 0 : g_hw.volume;
    const int next = std::clamp(base + steps * 5, 0, 100);
    const bool now_muted = next == 0;
    if (next == g_hw.volume && now_muted == was_muted) return;
    g_hw.volume = next;
    g_hw.muted = now_muted;
    if (g_shown) draw();
    if (g_hw.bridge_ready && was_muted != now_muted)
        ui::to_android(L"mute", now_muted ? L"1" : L"0");
    send_slider(Drag::Volume);
    taskbar::changed();
}

void scroll_volume(int wheel_delta) {
    g_wheel_vol += wheel_delta;
    int steps = g_wheel_vol / WHEEL_DELTA;
    if (steps != 0) {
        g_wheel_vol -= steps * WHEEL_DELTA;
        step_volume(steps);
    }
}

bool shown() { return g_shown; }

static uint32_t g_hw_seq = 0;

struct AndroidHardwareWire {
    uint32_t seq;
    uint32_t flags;
    uint32_t volume;
    uint32_t brightness;
    char ssid[64];
};

bool poll_android() {
    HANDLE h = CreateFileW(L"\\\\.\\PntAndroid", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    AndroidHardwareWire wire{};
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, 0x222004, nullptr, 0, &wire, sizeof(wire), &got, nullptr);
    CloseHandle(h);
    if (!ok || got < sizeof(wire) || wire.seq == 0 || wire.seq == g_hw_seq) return false;
    g_hw_seq = wire.seq;
    HardwareState s;
    s.bridge_ready = (wire.flags & 1u) != 0;
    s.wifi_on = (wire.flags & (1u << 1)) != 0;
    s.wifi_connected = (wire.flags & (1u << 2)) != 0;
    s.bt_on = (wire.flags & (1u << 3)) != 0;
    s.bt_connected = (wire.flags & (1u << 4)) != 0;
    s.muted = (wire.flags & (1u << 5)) != 0;
    s.mobile_connected = (wire.flags & (1u << 6)) != 0;
    s.ethernet_connected = (wire.flags & (1u << 7)) != 0;
    s.volume = std::clamp(static_cast<int>(wire.volume), 0, 100);
    s.brightness = std::clamp(static_cast<int>(wire.brightness), 0, 100);
    wire.ssid[sizeof(wire.ssid) - 1] = 0;
    MultiByteToWideChar(CP_UTF8, 0, wire.ssid, -1, s.wifi_name, ARRAYSIZE(s.wifi_name));
    g_hw = s;
    if (g_shown) draw();
    return true;
}

void toggle() {
    if (g_shown) return hide();
    g_shown = true;
    ui::to_android(L"hw_sync", L"");
    poll_android();
    draw();
    ShowWindow(g_window, SW_SHOW);
    SetForegroundWindow(g_window);
    taskbar::changed();
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    const POINT p = Canvas::pointer(w, lp);
    switch (msg) {
        case WM_APP + 1:
            draw();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && g_drag == Drag::None) hide();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) hide();
            return 0;
        case WM_LBUTTONDOWN: {
            const Hit h = hit_at(p);
            if (h == Hit::BrightSlider) {
                g_drag = Drag::Brightness;
                g_hw.brightness = slider_value(bright_track_rect(), p.x);
                SetCapture(w);
                draw();
                return 0;
            }
            if (h == Hit::VolSlider) {
                g_drag = Drag::Volume;
                g_hw.muted = false;
                g_hw.volume = slider_value(vol_track_rect(), p.x);
                SetCapture(w);
                draw();
                return 0;
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (g_drag == Drag::Brightness) {
                int v = slider_value(bright_track_rect(), p.x);
                if (v != g_hw.brightness) {
                    g_hw.brightness = v;
                    draw();
                    send_slider(g_drag);
                }
                return 0;
            }
            if (g_drag == Drag::Volume) {
                int v = slider_value(vol_track_rect(), p.x);
                if (v != g_hw.volume || g_hw.muted) {
                    g_hw.muted = false;
                    g_hw.volume = v;
                    draw();
                    send_slider(g_drag);
                }
                return 0;
            }
            Hit h = hit_at(p);
            if (h != g_hover) {
                g_hover = h;
                draw();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (g_drag != Drag::None) {
                Drag done = g_drag;
                g_drag = Drag::None;
                ReleaseCapture();
                send_slider(done);
                draw();
                return 0;
            }
            switch (hit_at(p)) {
                case Hit::WifiTile:
                    if (g_hw.bridge_ready) ui::to_android(L"wifi_panel", L"");
                    else g_hw.wifi_on = !g_hw.wifi_on;
                    draw();
                    taskbar::changed();
                    break;
                case Hit::BtTile:
                    if (g_hw.bridge_ready) ui::to_android(L"bluetooth_panel", L"");
                    else g_hw.bt_on = !g_hw.bt_on;
                    draw();
                    taskbar::changed();
                    break;
                case Hit::StyleTile:
                    taskbar::toggle_icons_only();
                    draw();
                    break;
                case Hit::VolIcon:
                    g_hw.muted = !g_hw.muted;
                    if (g_hw.bridge_ready) ui::to_android(L"mute", g_hw.muted ? L"1" : L"0");
                    draw();
                    taskbar::changed();
                    break;
                case Hit::Notifications:
                    hide();
                    tray::toggle_list();
                    break;
                case Hit::Settings:
                    hide();
                    ui::to_android(L"menu", L"");
                    break;
                default:
                    break;
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT sp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(w, &sp);
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            const RECT bri_r = bright_row_rect();
            const RECT vol_r = vol_row_rect();
            if (PtInRect(&bri_r, sp)) {
                g_wheel_vol = 0;
                g_wheel_bri += delta;
                const int steps = g_wheel_bri / WHEEL_DELTA;
                if (steps != 0) {
                    g_wheel_bri -= steps * WHEEL_DELTA;
                    step_brightness(steps);
                }
            } else if (PtInRect(&vol_r, sp)) {
                g_wheel_bri = 0;
                scroll_volume(delta);
            }
            return 0;
        }
        case WM_CLOSE:
            hide();
            return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void init() {
    g_window = ui::popup(L"PntQuick", proc);
    ui::to_android(L"hw_sync", L"");
    poll_android();
}

}
