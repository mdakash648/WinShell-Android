// The taskbar: Start, the task switcher, the app's menu, a button for each window, the notification area, and the
// clock. It also has the shell's keys.
#include "taskbar.hpp"
#include "files.hpp"
#include "programs.hpp"
#include "quick.hpp"
#include "start.hpp"
#include "switcher.hpp"
#include "texts.hpp"
#include "tray.hpp"
#include "wallpaper.hpp"

#include <objbase.h>

#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windowsx.h>

#include <algorithm>
#include <string>
#include <vector>

using ui::px;

namespace taskbar {

static constexpr UINT_PTR kClock = 1;

struct Button {
    HWND window;
    bool alert;  // it wants to be looked at
    std::wstring exe;
};
struct Pin {
    std::wstring path;    // shortcut (.lnk) or exe path
    std::wstring target;  // resolved executable path for matching running windows
    std::wstring name;    // tooltip display name
    HICON icon = nullptr; // owned icon from SHGetFileInfoW (may be null)
};
struct Item {
    bool is_pin = false;
    int pin_index = -1;
    HWND window = nullptr;
    bool alert = false;
};
static HWND g_window, g_desktop, g_active, g_tip;
static std::vector<Button> g_buttons;
static std::vector<Pin> g_pins;
static std::vector<Item> g_items;
struct PutAway {
    HWND window;
    bool gone;  // seen minimized since: a program that hangs does it later, or never
};
static std::vector<PutAway> g_put_away;  // by Show desktop, to come back
static HWND g_put_away_active;           // window that had focus before Win+D
static HANDLE g_ready;
static UINT g_shell_hook;
static int g_edge;  // left free at both sides

// What is where, from the left; the last ones from the right.
enum class Part { None, Start, Tasks, Menu, Window, Overflow, Tray, Status, Clock, Desktop };
struct Place {
    Part part = Part::None;
    int index = 0;
    bool operator==(const Place &o) const { return part == o.part && index == o.index; }
};
static Place g_hover;

static RECT bar() {
    RECT r;
    GetClientRect(g_window, &r);
    return r;
}

// Where Windows keeps whether its own taskbar has the icons at the left (0, ours unless told otherwise) or in the middle (1).
static constexpr wchar_t kAdvanced[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", kAlign[] = L"TaskbarAl";
static constexpr wchar_t kIconsOnly[] = L"TaskbarIconsOnly";
static bool g_middle;
static bool g_icons_only = true;

bool in_the_middle() { return g_middle; }
bool icons_only() { return g_icons_only; }

static void read_align() {
    DWORD v = 0, size = sizeof v;
    g_middle = !RegGetValueW(HKEY_CURRENT_USER, kAdvanced, kAlign, RRF_RT_REG_DWORD, nullptr, &v, &size) && v == 1;
}

static void read_icons_only() {
    DWORD v = 1, size = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, ui::kKey, kIconsOnly, RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS)
        g_icons_only = v != 0;
    else
        g_icons_only = true;
}

static std::wstring pin_display_name(const std::wstring &path) {
    std::wstring name = PathFindFileNameW(path.c_str());
    size_t dot = name.rfind(L'.');
    if (dot != std::wstring::npos) name.resize(dot);
    return name;
}

static void load_pins() {
    for (Pin &p : g_pins)
        if (p.icon) DestroyIcon(p.icon);
    g_pins.clear();
    for (const std::wstring &path : programs::taskbar_pins()) {
        Pin p;
        p.path = path;
        p.target = programs::resolve_target(path);
        p.name = pin_display_name(path);
        p.icon = programs::small_icon(path);
        g_pins.push_back(std::move(p));
    }
}

static void rebuild_items() {
    g_items.clear();
    std::vector<bool> used(g_buttons.size(), false);
    for (size_t pi = 0; pi < g_pins.size(); pi++) {
        const Pin &pin = g_pins[pi];
        int match = -1;
        // Prefer the active window if multiple windows share the same pinned app.
        for (size_t bi = 0; bi < g_buttons.size(); bi++) {
            if (used[bi] || pin.target.empty() || g_buttons[bi].exe.empty()) continue;
            if (lstrcmpiW(pin.target.c_str(), g_buttons[bi].exe.c_str()) == 0) {
                if (g_buttons[bi].window == g_active) {
                    match = static_cast<int>(bi);
                    break;
                }
                if (match < 0) match = static_cast<int>(bi);
            }
        }
        Item it;
        it.is_pin = true;
        it.pin_index = static_cast<int>(pi);
        if (match >= 0) {
            used[match] = true;
            it.window = g_buttons[match].window;
            it.alert = g_buttons[match].alert;
        }
        g_items.push_back(it);
    }
    for (size_t bi = 0; bi < g_buttons.size(); bi++) {
        if (used[bi]) continue;
        g_items.push_back({false, -1, g_buttons[bi].window, g_buttons[bi].alert});
    }
}

static int status_width() {
    const quick::Battery b = quick::battery();
    return b.present ? px(108) : px(48);
}

static int button_width(int index, int label_each) {
    if (index < 0 || index >= static_cast<int>(g_items.size())) return px(42);
    const Item &it = g_items[index];
    if (g_icons_only || (it.is_pin && !it.window)) return px(42);
    return label_each;
}

struct BarLayout {
    int first = 0, button = 0, end = 0, clock = 0, status = 0, icon = 0, tray = 0, arrow = 0;
    int left_items = 0, right_limit = 0, label_each = 0;
    std::vector<int> xs, ws;
};

static BarLayout compute_layout() {
    BarLayout L;
    RECT all = bar();
    L.button = px(44);
    L.end = px(10);
    L.clock = px(72);
    L.status = status_width();
    L.icon = px(28);
    L.tray = tray::on_bar() * L.icon;
    const int avail_right = all.right - g_edge;
    L.arrow = tray::count() > tray::on_bar() ? L.icon : 0;
    L.right_limit = avail_right - L.end - L.clock - L.status - L.tray - L.arrow - px(4);
    L.first = g_edge;

    const int n = static_cast<int>(g_items.size());
    const int compact = px(42);
    int fixed_total = 0, label_count = 0;
    for (int i = 0; i < n; i++) {
        const Item &it = g_items[i];
        if (g_icons_only || (it.is_pin && !it.window)) fixed_total += compact;
        else label_count++;
    }
    const int room = std::max(0, L.right_limit - L.first - 3 * L.button - px(4));
    const int label_room = std::max(0, room - fixed_total);
    L.label_each = label_count ? std::clamp(label_room / label_count, compact, px(172)) : compact;

    int total_items = 0;
    L.xs.resize(n);
    L.ws.resize(n);
    for (int i = 0; i < n; i++) {
        L.ws[i] = button_width(i, L.label_each);
        total_items += L.ws[i];
    }

    if (g_middle) {
        const int wide = 3 * L.button + (n ? px(4) + total_items : 0);
        L.first = std::max(L.first, std::min<int>((avail_right + g_edge - wide) / 2, L.right_limit - wide));
    }

    L.left_items = L.first + 3 * L.button + px(4);
    int cur = L.left_items;
    for (int i = 0; i < n; i++) {
        L.xs[i] = cur;
        cur += L.ws[i];
    }
    return L;
}

static RECT rect_of(Place p) {
    RECT all = bar();
    const int right_edge = all.right - g_edge;
    const BarLayout L = compute_layout();
    const int clock_right = right_edge - L.end;
    const int clock_left = clock_right - L.clock;
    const int status_left = clock_left - L.status;
    const int tray_left = status_left - L.tray;
    switch (p.part) {
        case Part::Start: return {L.first, 0, L.first + L.button, all.bottom};
        case Part::Tasks: return {L.first + L.button, 0, L.first + 2 * L.button, all.bottom};
        case Part::Menu: return {L.first + 2 * L.button, 0, L.first + 3 * L.button, all.bottom};
        case Part::Desktop: return {clock_right, 0, right_edge, all.bottom};
        case Part::Clock: return {clock_left, 0, clock_right, all.bottom};
        case Part::Status: return {status_left, 0, clock_left, all.bottom};
        case Part::Overflow: return {tray_left - L.arrow, 0, tray_left, all.bottom};
        case Part::Tray: {
            int x = tray_left + p.index * L.icon;
            return {x, 0, x + L.icon, all.bottom};
        }
        case Part::Window: {
            if (p.index < 0 || p.index >= static_cast<int>(L.xs.size())) return {};
            return {L.xs[p.index], 0, L.xs[p.index] + L.ws[p.index], all.bottom};
        }
        default: return {};
    }
}

static Place place_at(int x) {
    x = std::clamp<int>(x, g_edge, std::max<int>(g_edge, bar().right - g_edge - 1));  // the very corners count too
    auto in = [&](Place p) {
        RECT r = rect_of(p);
        return x >= r.left && x < r.right;
    };
    for (Part p : {Part::Start, Part::Tasks, Part::Menu, Part::Desktop, Part::Clock, Part::Status, Part::Overflow})
        if (in({p})) return {p};
    for (int i = 0; i < tray::on_bar(); i++)
        if (in({Part::Tray, i})) return {Part::Tray, i};
    for (int i = 0; i < static_cast<int>(g_items.size()); i++)
        if (in({Part::Window, i})) return {Part::Window, i};
    return {};
}

static RECT on_screen(Place p) {
    RECT r = rect_of(p);
    if (Canvas::from_right) r = {bar().right - r.right, r.top, bar().right - r.left, r.bottom};
    MapWindowPoints(g_window, nullptr, reinterpret_cast<POINT *>(&r), 2);
    return r;
}

RECT tray_rect(int i) { return on_screen(i < tray::on_bar() ? Place{Part::Tray, i} : Place{Part::Overflow}); }

void changed() { InvalidateRect(g_window, nullptr, FALSE); }

bool on_taskbar(HWND w) {
    if (!IsWindowVisible(w) || w == g_window || w == g_desktop) return false;
    LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if (ex & WS_EX_APPWINDOW) return true;
    return !(ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && !GetWindow(w, GW_OWNER) && GetWindowTextLengthW(w) > 0;
}

// A window that covers the whole screen, as a video or a game does, has it to itself.
static bool whole_screen(HWND w) {
    if (!w || w == g_desktop || !IsWindowVisible(w) || GetWindowThreadProcessId(w, nullptr) == GetCurrentThreadId()) return false;
    RECT r;
    GetWindowRect(w, &r);
    return r.left <= 0 && r.top <= 0 && r.right >= GetSystemMetrics(SM_CXSCREEN) && r.bottom >= GetSystemMetrics(SM_CYSCREEN);
}

static void place();

// Another shell with a taskbar of its own hides this one, as it does with Explorer's. It stays hidden then: showing it again
// and again would have the two flicker. It comes back when those that may have hidden it, who have a window on top, are gone.
static bool g_away;                    // hidden by ourselves
static std::vector<HANDLE> g_hiders;  // processes

static bool hidden_by_others() {
    static ULONGLONG since;  // when nobody was seen; one that starts gets a little time for its window
    if (g_away) return false;
    if (IsWindowVisible(g_window)) {
        since = 0;
        for (HANDLE h : g_hiders) CloseHandle(h);
        g_hiders.clear();
        const RECT work = ui::work_area();
        if (work.top || work.bottom < GetSystemMetrics(SM_CYSCREEN)) return false;
        place();  // who hid it has given back the whole screen
        return true;
    }
    if (g_hiders.empty()) {
        std::vector<DWORD> ids;
        EnumWindows([](HWND w, LPARAM p) -> BOOL {
            auto &ids = *reinterpret_cast<std::vector<DWORD> *>(p);
            DWORD id = 0;
            GetWindowThreadProcessId(w, &id);
            if (IsWindowVisible(w) && (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOPMOST) && id != GetCurrentProcessId() && std::find(ids.begin(), ids.end(), id) == ids.end())
                ids.push_back(id);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ids));
        for (DWORD id : ids)
            if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, id)) g_hiders.push_back(h);
    }
    if (std::any_of(g_hiders.begin(), g_hiders.end(), [](HANDLE h) { return WaitForSingleObject(h, 0) == WAIT_TIMEOUT; })) return true;
    for (HANDLE h : g_hiders) CloseHandle(h);
    g_hiders.clear();
    if (!since) since = GetTickCount64();
    if (GetTickCount64() - since < 3000) return true;
    place();
    return false;
}

// Brings the list up to date; windows keep their places and new ones go last.
static void refresh() {
    std::vector<HWND> now;
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        if (on_taskbar(w)) reinterpret_cast<std::vector<HWND> *>(p)->push_back(w);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&now));
    std::erase_if(g_buttons, [&](const Button &b) { return std::find(now.begin(), now.end(), b.window) == now.end(); });
    for (size_t i = now.size(); i-- > 0;)
        if (std::none_of(g_buttons.begin(), g_buttons.end(), [&](const Button &b) { return b.window == now[i]; }))
            g_buttons.push_back({now[i], false, programs::executable_path(now[i])});
    for (PutAway &p : g_put_away) p.gone |= IsIconic(p.window) != 0;
    HWND front = GetForegroundWindow();
    // The window in front stays marked under the shell's own popups.
    DWORD process = 0;
    GetWindowThreadProcessId(front, &process);
    if (HWND top = front ? GetAncestor(front, GA_ROOTOWNER) : nullptr; top && on_taskbar(top)) g_active = top;
    else if (process != GetCurrentProcessId() || front == g_desktop) g_active = nullptr;
    for (Button &b : g_buttons)
        if (b.window == g_active) b.alert = false;
    rebuild_items();
    const bool away = whole_screen(front ? GetAncestor(front, GA_ROOT) : nullptr);
    if (!hidden_by_others() && away != g_away) {
        g_away = away;
        ShowWindow(g_window, away ? SW_HIDE : SW_SHOWNOACTIVATE);
    }
}

// The app has a handle at the edge for the same menu as our button. It shows it only while the button cannot be reached: under a
// program with the whole screen, or another taskbar. What is told is where the button is, in thousandths of the screen's width.
static void tell_reach() {
    static int told = -1;
    int at = 0;
    if (IsWindowVisible(g_window)) {
        const RECT r = on_screen({Part::Menu});
        const POINT middle{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        DWORD process = 0;
        if (HWND there = WindowFromPoint(middle)) GetWindowThreadProcessId(there, &process);
        if (process == GetCurrentProcessId()) at = std::max(1, static_cast<int>(middle.x * 1000 / std::max(1, GetSystemMetrics(SM_CXSCREEN))));
    }
    if (at != told && ui::to_android(L"taskbar", std::to_wstring(at).c_str())) told = at;
}

HICON icon_of(HWND w) {
    DWORD_PTR icon = 0;
    static const WPARAM kinds[] = {ICON_SMALL2, ICON_SMALL, ICON_BIG};
    for (WPARAM kind : kinds)
        if (SendMessageTimeoutW(w, WM_GETICON, kind, 0, SMTO_ABORTIFHUNG, 50, &icon) && icon)
            return reinterpret_cast<HICON>(icon);
    if (ULONG_PTR c = GetClassLongPtrW(w, GCLP_HICONSM)) return reinterpret_cast<HICON>(c);
    if (ULONG_PTR c = GetClassLongPtrW(w, GCLP_HICON)) return reinterpret_cast<HICON>(c);
    return LoadIconW(nullptr, IDI_APPLICATION);
}

static void title_of(HWND w, wchar_t (&title)[128]) {
    title[0] = 0;
    InternalGetWindowText(w, title, 128);
}

// Once a second: draws again only if something looks different. Nothing else would let the phone rest.
static void look_again() {
    static std::wstring last;
    static int count;
    static std::vector<HICON> icons;
    refresh();
    wchar_t text[128];
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, nullptr, nullptr, text, 128);
    std::wstring now = text;
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, nullptr, nullptr, text, 128, nullptr);
    now += text;
    if (count++ % 5 == 0) {  // asks the programs
        icons.clear();
        for (const Button &b : g_buttons) icons.push_back(icon_of(b.window));
    }
    quick::poll_android();
    for (const Button &b : g_buttons) {
        title_of(b.window, text);
        now += L'\n';
        now += text;
        wsprintfW(text, L"\t%p %d %d %d", b.window, b.alert, b.window == g_active, IsIconic(b.window));
        now += text;
    }
    for (HICON i : icons) {
        wsprintfW(text, L" %p", i);
        now += text;
    }
    const quick::Battery bat = quick::battery();
    const quick::HardwareState &hw = quick::state();
    wsprintfW(text, L"\tbat=%d,%d,%d opt=%d,%d pins=%d qs=%d hw=%d,%d,%d,%d,%d,%d,%d,%d,%d",
              bat.present, bat.percent, bat.charging, g_icons_only, g_middle,
              static_cast<int>(g_pins.size()), quick::shown(),
              hw.wifi_on, hw.wifi_connected, hw.mobile_connected, hw.ethernet_connected,
              hw.bt_on, hw.bt_connected, hw.muted, hw.volume, hw.brightness);
    now += text;
    if (hw.wifi_name[0]) {
        now += L'|';
        now += hw.wifi_name;
    }
    if (now == last) return;
    last = now;
    changed();
}

// ---- drawing ------------------------------------------------------------------------------------

static void draw(HDC to) {
    RECT all = bar();
    if (all.right <= 0) return;
    Canvas c(all.right, all.bottom);
    c.fill(all, ui::kBar);
    c.fill({0, 0, all.right, 1}, ui::kBorder);
    auto back = [&](const RECT &r, COLORREF color) {
        c.round({r.left + px(2), r.top + px(3), r.right - px(2), r.bottom - px(3)}, px(4), color);
    };
    if (g_hover.part != Part::None && g_hover.part != Part::Desktop && g_hover.part != Part::Window &&
        g_hover.part != Part::Clock && g_hover.part != Part::Status)
        back(rect_of(g_hover), ui::kHover);

    RECT start = rect_of({Part::Start});
    if (start::shown()) back(start, ui::kActive);
    int pane = px(9), gap = px(1), cx = (start.left + start.right) / 2, cy = all.bottom / 2;
    for (int row = 0; row < 2; row++)
        for (int col = 0; col < 2; col++) {
            int x = col ? cx + gap : cx - gap - pane, y = row ? cy + gap : cy - gap - pane;
            c.round({x, y, x + pane, y + pane}, px(1), ui::kAccent);
        }
    c.symbol(0xE7C4, rect_of({Part::Tasks}), ui::kText, 16);
    c.symbol(0xE700, rect_of({Part::Menu}), ui::kText, 16);

    for (int i = 0; i < static_cast<int>(g_items.size()); i++) {
        const Item &it = g_items[i];
        RECT r = rect_of({Part::Window, i});
        const bool running = it.window != nullptr;
        const bool active = running && it.window == g_active && !IsIconic(it.window);
        const bool hover = g_hover == Place{Part::Window, i};
        if (active || hover || it.alert) back(r, it.alert ? ui::kAlert : active ? ui::kActive : ui::kHover);

        const bool compact = g_icons_only || (it.is_pin && !running);
        HICON ico = running ? icon_of(it.window) : (it.pin_index >= 0 && g_pins[it.pin_index].icon ? g_pins[it.pin_index].icon : LoadIconW(nullptr, IDI_APPLICATION));
        if (compact) {
            const int side = px(20);
            c.icon(ico, (r.left + r.right - side) / 2, (r.bottom - side) / 2, side);
        } else {
            const int side = px(16), x = r.left + px(10);
            c.icon(ico, x, (r.bottom - side) / 2, side);
            wchar_t title[128];
            title_of(it.window, title);
            c.text(title, {x + side + px(8), r.top, r.right - px(8), r.bottom - px(1)}, ui::kText, ui::font(12));
        }
        if (running) {
            const int len = active ? px(16) : px(6), mid = (r.left + r.right) / 2;
            c.round({mid - len / 2, r.bottom - px(5), mid + len / 2, r.bottom - px(2)}, px(1), active ? ui::kAccent : ui::kFaint);
        }
    }

    if (tray::count() > tray::on_bar()) {
        RECT r = rect_of({Part::Overflow});
        if (tray::overflow_shown()) back(r, ui::kActive);
        c.symbol(tray::overflow_shown() ? 0xE70D : 0xE70E, r, ui::kText, 10);
    }
    for (int i = 0; i < tray::on_bar(); i++) {
        RECT r = rect_of({Part::Tray, i});
        int side = px(16);
        c.icon(tray::icon(i), (r.left + r.right - side) / 2, (r.bottom - side) / 2, side);
    }

    // Unified right-side Quick Settings pill (Status + Clock), just like Windows 11.
    RECT status = rect_of({Part::Status});
    RECT clock = rect_of({Part::Clock});
    RECT quick_box{status.left, 0, clock.right, all.bottom};
    const bool quick_hot = g_hover.part == Part::Status || g_hover.part == Part::Clock;
    if (quick::shown()) back(quick_box, ui::kActive);
    else if (quick_hot) back(quick_box, ui::kHover);

    const quick::HardwareState &hw = quick::state();
    const quick::Battery bat = quick::battery();
    int sx = status.left + px(4);
    const RECT net_box{sx, 0, sx + px(18), all.bottom};
    if (hw.wifi_connected) {
        c.symbol(0xE701, net_box, ui::kText, 12);
    } else if (hw.mobile_connected) {
        quick::draw_signal_icon(c, net_box, ui::kText);
    } else if (hw.ethernet_connected) {
        c.symbol(0xE839, net_box, ui::kText, 12);
    } else if (hw.wifi_on) {
        c.symbol(0xE701, net_box, ui::kFaint, 12);
    } else {
        c.symbol(0xEB55, net_box, ui::kFaint, 12);
    }
    sx += px(20);
    const wchar_t vol_glyph = (hw.muted || hw.volume == 0) ? 0xE74F : 0xE767;
    c.symbol(vol_glyph, {sx, 0, sx + px(18), all.bottom}, hw.muted ? ui::kFaint : ui::kText, 12);
    sx += px(20);
    if (bat.present) {
        quick::draw_battery_icon(c, {sx, 0, sx + px(24), all.bottom}, bat, ui::kText);
        sx += px(24);
        wchar_t pct[16];
        wsprintfW(pct, L"%d%%", bat.percent);
        c.text(pct, {sx, 0, status.right - px(2), all.bottom}, ui::kText, ui::font(11));
    }

    wchar_t time[40], date[40];
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, nullptr, nullptr, time, 40);
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, nullptr, nullptr, date, 40, nullptr);
    c.text(time, {clock.left, px(4), clock.right - px(10), all.bottom / 2}, ui::kText, ui::font(12), DT_RIGHT);
    c.text(date, {clock.left, all.bottom / 2, clock.right - px(10), all.bottom - px(4)}, ui::kText, ui::font(12), DT_RIGHT);
    if (tray::unread()) c.round({clock.right - px(8), px(8), clock.right - px(2), px(14)}, px(3), ui::kAccent);
    RECT edge = rect_of({Part::Desktop});
    c.fill({edge.left, px(10), edge.left + 1, all.bottom - px(10)}, g_hover.part == Part::Desktop ? ui::kText : ui::kBorder);
    BitBlt(to, 0, 0, all.right, all.bottom, c.dc, 0, 0, SRCCOPY);
}

// ---- tips ---------------------------------------------------------------------------------------

// After a click the pointer may rest on the button, and with touch it always does.
static bool g_clicked;

static void show_tip_here() {
    if (g_clicked) return;
    wchar_t text[128] = L"";
    switch (g_hover.part) {
        case Part::Start: lstrcpynW(text, ui::word(ui::Word::Start), 128); break;
        case Part::Tasks: lstrcpynW(text, ui::word(ui::Word::TaskView), 128); break;
        case Part::Menu: lstrcpynW(text, ui::word(ui::Word::AppMenu), 128); break;
        case Part::Desktop: lstrcpynW(text, ui::word(ui::Word::ShowDesktop), 128); break;
        case Part::Window: {
            if (g_hover.index >= 0 && g_hover.index < static_cast<int>(g_items.size())) {
                const Item &it = g_items[g_hover.index];
                if (it.window) title_of(it.window, text);
                else if (it.pin_index >= 0) lstrcpynW(text, g_pins[it.pin_index].name.c_str(), 128);
            }
            break;
        }
        case Part::Overflow: lstrcpynW(text, ui::word(ui::Word::HiddenIcons), 128); break;
        case Part::Tray: lstrcpynW(text, tray::tip(g_hover.index), 128); break;
        case Part::Status: {
            const quick::HardwareState &hw = quick::state();
            const quick::Battery b = quick::battery();
            wchar_t net[80] = L"";
            if (hw.wifi_connected) {
                if (hw.wifi_name[0]) wsprintfW(net, L"%s: %s", text_of(Text::WiFi), hw.wifi_name);
                else lstrcpynW(net, text_of(Text::WiFi), 80);
            } else if (hw.mobile_connected) {
                lstrcpynW(net, text_of(Text::MobileData), 80);
            } else if (hw.ethernet_connected) {
                lstrcpynW(net, text_of(Text::Ethernet), 80);
            } else {
                lstrcpynW(net, text_of(Text::Offline), 80);
            }
            if (b.present) {
                if (b.charging) wsprintfW(text, L"%s · %s: %d%% (%s)", net, text_of(Text::Battery), b.percent, text_of(Text::Charging));
                else wsprintfW(text, L"%s · %s: %d%%", net, text_of(Text::Battery), b.percent);
            } else {
                lstrcpynW(text, net, 128);
            }
            break;
        }
        case Part::Clock: GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_LONGDATE, nullptr, nullptr, text, 128, nullptr); break;
        default: break;
    }
    const RECT at = rect_of(g_hover);
    RECT all;
    GetWindowRect(g_window, &all);
    show_tip(text, all.left + (at.left + at.right) / 2, all.top);
}

void show_tip(const wchar_t *text, int middle, int bottom) {
    if (!text[0]) return;
    HDC dc = GetDC(nullptr);
    HGDIOBJ old = SelectObject(dc, ui::font(12));
    RECT size{0, 0, px(360), 0};
    DrawTextW(dc, text, -1, &size, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    int w = size.right + px(20), h = size.bottom + px(12);
    Canvas c(w, h);
    c.fill({0, 0, w, h}, ui::kPanel);
    c.text(text, {px(10), px(6), w - px(10) + 1, h}, ui::kText, ui::font(12), DT_WORDBREAK);
    c.panel(px(4), ui::kBorder);
    RECT all;
    GetWindowRect(g_window, &all);
    c.show(g_tip, std::clamp<int>(middle - w / 2, all.left + px(4), all.right - w - px(4)), bottom - h - px(6));
    ShowWindow(g_tip, SW_SHOWNOACTIVATE);
}

void hide_tip() { ShowWindow(g_tip, SW_HIDE); }

// ---- windows ------------------------------------------------------------------------------------

// Along the bottom of the screen; maximized windows stay above it, and off the round corners.
static void place() {
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN), tall = px(44);
    RECT work{g_edge, 0, w - g_edge, h - tall};
    const bool theirs = !g_hiders.empty();  // the work area is, too
    if (!theirs) SystemParametersInfoW(SPI_SETWORKAREA, 0, &work, SPIF_SENDCHANGE);
    SetWindowPos(g_window, HWND_TOPMOST, 0, h - tall, w, tall, SWP_NOACTIVATE | (theirs || g_away ? 0 : SWP_SHOWWINDOW));
}

void set_edge(int edge) { g_edge = edge; }

UINT look_message() {
    static const UINT message = RegisterWindowMessageW(L"PntLook");
    return message;
}

void bring(HWND w) {
    if (IsIconic(w)) ShowWindowAsync(w, SW_RESTORE);
    SetForegroundWindow(GetLastActivePopup(w));
    g_active = w;
    for (Button &b : g_buttons)
        if (b.window == w) b.alert = false;
    rebuild_items();
    changed();
}

static void show_desktop() {
    refresh();
    auto asked = [](HWND w) { return std::any_of(g_put_away.begin(), g_put_away.end(), [&](const PutAway &p) { return p.window == w && !p.gone; }); };
    std::vector<PutAway> open;
    for (const Button &b : g_buttons)
        if (!IsIconic(b.window) && !asked(b.window)) open.push_back({b.window, false});
    if (!open.empty()) {
        g_put_away_active = g_active;
        for (const PutAway &p : open) ShowWindowAsync(p.window, SW_SHOWMINNOACTIVE);  // each at its own time: none may bring the next one to the front
        g_put_away = open;
        g_active = nullptr;
        if (g_desktop) SetForegroundWindow(g_desktop);
    } else {
        HWND focus_back = nullptr;
        for (const PutAway &p : g_put_away) {
            if (!IsWindow(p.window)) continue;
            if (IsIconic(p.window) || !p.gone) {
                ShowWindowAsync(p.window, SW_RESTORE);
                if (p.window == g_put_away_active) focus_back = p.window;
                else if (!focus_back) focus_back = p.window;
            }
        }
        g_put_away.clear();
        g_put_away_active = nullptr;
        if (focus_back) {
            SetForegroundWindow(GetLastActivePopup(focus_back));
            g_active = focus_back;
        }
    }
    changed();
}

static void minimize_all() {
    refresh();
    for (const Button &b : g_buttons)
        if (!IsIconic(b.window)) ShowWindowAsync(b.window, SW_SHOWMINNOACTIVE);
    g_active = nullptr;
    if (g_desktop) SetForegroundWindow(g_desktop);
    changed();
}

static void restore_minimized() {
    refresh();
    HWND focus_back = nullptr;
    for (const Button &b : g_buttons) {
        if (IsIconic(b.window)) {
            ShowWindowAsync(b.window, SW_RESTORE);
            focus_back = b.window;
        }
    }
    if (focus_back) {
        SetForegroundWindow(GetLastActivePopup(focus_back));
        g_active = focus_back;
    }
    changed();
}

// The window in front, to a half of the screen or all of it.
static void snap(int key) {
    HWND w = GetForegroundWindow();
    w = w ? GetAncestor(w, GA_ROOTOWNER) : nullptr;
    if (!w || !on_taskbar(w)) return;
    LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
    if (key == VK_DOWN) ShowWindowAsync(w, IsZoomed(w) ? SW_RESTORE : SW_MINIMIZE);
    if (key == VK_UP && (style & WS_MAXIMIZEBOX)) ShowWindowAsync(w, SW_MAXIMIZE);
    if ((key == VK_LEFT || key == VK_RIGHT) && (style & WS_THICKFRAME)) {
        if (IsZoomed(w)) ShowWindowAsync(w, SW_RESTORE);
        RECT r = ui::work_area();
        int half = (r.right - r.left) / 2, edge = 7;  // the frame's part that cannot be seen
        SetWindowPos(w, nullptr, (key == VK_LEFT ? r.left : r.left + half) - edge, r.top, half + 2 * edge, r.bottom - r.top + edge,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
}

// ---- commands -----------------------------------------------------------------------------------

static void explorer() { ui::open(L"explorer.exe", L"C:\\"); }

void toggle_icons_only() {
    g_icons_only = !g_icons_only;
    const DWORD v = g_icons_only ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, ui::kKey, kIconsOnly, REG_DWORD, &v, sizeof v);
    changed();
    tell_reach();
}

static void item_context_menu(int index, POINT at) {
    if (index < 0 || index >= static_cast<int>(g_items.size())) return;
    const Item it = g_items[index];
    enum { kOpen = 1, kPinToggle, kWindowMenu, kClose };
    HMENU m = ui::popup_menu();
    if (it.is_pin && it.pin_index >= 0) {
        AppendMenuW(m, MF_STRING, kOpen, text_of(Text::Open));
        AppendMenuW(m, MF_STRING, kPinToggle, text_of(Text::UnpinTaskbar));
        if (it.window) {
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, kWindowMenu, text_of(Text::WindowMenu));
            AppendMenuW(m, MF_STRING, kClose, text_of(Text::CloseWindow));
        }
    } else if (it.window) {
        const std::wstring exe = programs::executable_path(it.window);
        if (!exe.empty()) {
            const bool pinned = programs::is_taskbar_pinned(exe);
            AppendMenuW(m, MF_STRING, kPinToggle, text_of(pinned ? Text::UnpinTaskbar : Text::PinTaskbar));
        }
        AppendMenuW(m, MF_STRING, kWindowMenu, text_of(Text::WindowMenu));
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, kClose, text_of(Text::CloseWindow));
    }
    SetForegroundWindow(g_window);
    UINT cmd = TrackPopupMenu(m, Canvas::menu(TPM_RETURNCMD | TPM_BOTTOMALIGN), at.x, at.y, 0, g_window, nullptr);
    DestroyMenu(m);
    switch (cmd) {
        case kOpen:
            if (it.pin_index >= 0 && it.pin_index < static_cast<int>(g_pins.size()))
                ui::open(g_pins[it.pin_index].path.c_str());
            break;
        case kPinToggle:
            if (it.is_pin && it.pin_index >= 0 && it.pin_index < static_cast<int>(g_pins.size()))
                programs::toggle_taskbar_pin(g_pins[it.pin_index].path);
            else if (it.window)
                programs::toggle_taskbar_pin(programs::executable_path(it.window));
            break;
        case kWindowMenu:
            if (it.window) PostMessageW(it.window, 0x313, 0, MAKELPARAM(at.x, at.y));
            break;
        case kClose:
            if (it.window) PostMessageW(it.window, WM_CLOSE, 0, 0);
            break;
    }
}

static void menu(POINT at) {
    enum { kExplorer = 1, kTasks, kRun, kDesktop, kMiddle, kIconsOnlyCmd, kOff, kRestart };
    HMENU m = ui::popup_menu();
    AppendMenuW(m, MF_STRING, kExplorer, ui::word(ui::Word::FileExplorer));
    AppendMenuW(m, MF_STRING, kTasks, ui::word(ui::Word::TaskManager));
    AppendMenuW(m, MF_STRING, kRun, ui::word(ui::Word::Run));
    AppendMenuW(m, MF_STRING, kDesktop, ui::word(ui::Word::ShowDesktop));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_middle ? MF_CHECKED : 0), kMiddle, text_of(Text::Middle));
    AppendMenuW(m, MF_STRING | (g_icons_only ? MF_CHECKED : 0), kIconsOnlyCmd, text_of(Text::IconsOnly));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kOff, ui::word(ui::Word::ShutDown));
    AppendMenuW(m, MF_STRING, kRestart, ui::word(ui::Word::Restart));
    SetForegroundWindow(g_window);
    UINT command = TrackPopupMenu(m, Canvas::menu(TPM_RETURNCMD | TPM_BOTTOMALIGN), at.x, at.y, 0, g_window, nullptr);
    DestroyMenu(m);
    switch (command) {
        case kExplorer: explorer(); break;
        case kTasks: ui::open(L"taskmgr.exe"); break;
        case kRun: ui::run_dialog(g_window); break;
        case kDesktop: show_desktop(); break;
        case kMiddle: {
            const DWORD v = !g_middle;
            RegSetKeyValueW(HKEY_CURRENT_USER, kAdvanced, kAlign, REG_DWORD, &v, sizeof v);
            read_align();
            changed();
            tell_reach();
            break;
        }
        case kIconsOnlyCmd:
            toggle_icons_only();
            break;
        case kOff: CloseHandle(ui::end_session(false)); break;
        case kRestart: CloseHandle(ui::end_session(true)); break;
    }
}

struct Key { UINT modifiers, vk; };
static const Key kKeys[] = {
    {MOD_ALT, VK_TAB}, {MOD_ALT | MOD_SHIFT, VK_TAB}, {MOD_WIN, VK_TAB}, {MOD_WIN, 'E'}, {MOD_WIN, 'R'}, {MOD_WIN, 'D'},
    {MOD_WIN, 'M'}, {MOD_WIN | MOD_SHIFT, 'M'}, {MOD_WIN, 'S'}, {MOD_WIN, 'N'}, {MOD_WIN, 'A'}, {MOD_WIN, 'I'},
    {MOD_WIN, 'K'}, {MOD_WIN, 'X'}, {MOD_WIN, VK_LEFT}, {MOD_WIN, VK_RIGHT}, {MOD_WIN, VK_UP}, {MOD_WIN, VK_DOWN},
    {MOD_CONTROL | MOD_SHIFT, VK_ESCAPE},
};

static void key(const Key &k) {
    if (k.vk == VK_TAB) {
        quick::hide();
        start::hide();
        return k.modifiers & MOD_WIN ? switcher::toggle() : switcher::step(k.modifiers & MOD_SHIFT);
    }
    switch (k.vk) {
        case 'E': quick::hide(); start::hide(); explorer(); break;
        case 'R': quick::hide(); start::hide(); ui::run_dialog(g_window); break;
        case 'D': quick::hide(); start::hide(); show_desktop(); break;
        case 'M':
            quick::hide();
            start::hide();
            if (k.modifiers & MOD_SHIFT) restore_minimized();
            else minimize_all();
            break;
        case 'S': quick::hide(); start::toggle(); break;
        case 'N': quick::hide(); start::hide(); tray::toggle_list(); break;
        case 'A': start::hide(); quick::toggle(); break;
        case 'I': quick::hide(); start::hide(); ui::to_android(L"menu", L""); break;
        case 'K': quick::hide(); start::hide(); ui::to_android(L"bluetooth_panel", L""); break;
        case 'X': {
            quick::hide();
            start::hide();
            const RECT r = on_screen({Part::Start});
            menu({r.left, r.top});
            break;
        }
        case VK_ESCAPE: quick::hide(); start::hide(); ui::open(L"taskmgr.exe"); break;
        default: snap(k.vk);
    }
}

static void click(Place p, POINT at) {
    switch (p.part) {
        case Part::Start: quick::hide(); start::toggle(); break;
        case Part::Tasks: quick::hide(); start::hide(); switcher::toggle(); break;
        case Part::Menu: quick::hide(); start::hide(); ui::to_android(L"menu", L""); break;
        case Part::Desktop: quick::hide(); start::hide(); show_desktop(); break;
        case Part::Status:
        case Part::Clock: start::hide(); quick::toggle(); break;
        case Part::Overflow: {
            const RECT r = rect_of(p);
            tray::toggle_overflow((r.left + r.right) / 2);
            break;
        }
        case Part::Tray: tray::mouse(p.index, WM_LBUTTONUP, at); break;
        case Part::Window: {
            if (p.index < 0 || p.index >= static_cast<int>(g_items.size())) break;
            const Item &it = g_items[p.index];
            if (!it.window) {
                if (it.is_pin && it.pin_index >= 0 && it.pin_index < static_cast<int>(g_pins.size()))
                    ui::open(g_pins[it.pin_index].path.c_str());
                break;
            }
            // The active window's button minimizes it.
            HWND w = it.window;
            if (w == g_active && !IsIconic(w)) {
                ShowWindowAsync(w, SW_MINIMIZE);
                g_active = nullptr;
            } else {
                bring(w);
            }
            break;
        }
        default: break;
    }
    changed();
}

// ---- messages -----------------------------------------------------------------------------------

// SHAppBarMessage: where the taskbar is. Docking other bars is not possible.
static LRESULT app_bar(const COPYDATASTRUCT &data) {
    struct Request {
        DWORD size, window;
        UINT callback, edge;
        RECT rect;
        LONGLONG param;
        DWORD message, above_message;  // a 32-bit program leaves what it had in memory above each of the three
        DWORD shared, above_shared;
        DWORD process, above_process;
    };
    if (data.cbData < sizeof(Request)) return FALSE;
    const auto &q = *static_cast<const Request *>(data.lpData);
    if (q.message != ABM_GETTASKBARPOS || !q.shared) return FALSE;
    // shlwapi exports these two without names.
    using Lock = void *(WINAPI *)(HANDLE, DWORD);
    using Unlock = BOOL(WINAPI *)(void *);
    HMODULE m = GetModuleHandleW(L"shlwapi.dll");
    auto lock = m ? reinterpret_cast<Lock>(reinterpret_cast<void *>(GetProcAddress(m, MAKEINTRESOURCEA(8)))) : nullptr;
    auto unlock = m ? reinterpret_cast<Unlock>(reinterpret_cast<void *>(GetProcAddress(m, MAKEINTRESOURCEA(9)))) : nullptr;
    if (!lock || !unlock) return FALSE;
    auto *out = static_cast<Request *>(lock(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(q.shared)), q.process));
    if (!out) return FALSE;
    GetWindowRect(g_window, &out->rect);
    out->edge = ABE_BOTTOM;
    unlock(out);
    return TRUE;
}

// Start and the other popups are drawn as they open. One that is open closes, as when another window comes to the front.
static void close_popup() {
    HWND front = GetForegroundWindow();
    if (GetWindowThreadProcessId(front, nullptr) == GetCurrentThreadId()) {
        EndMenu();  // opened from it, such as the one of the power button
        SendMessageW(front, WM_ACTIVATE, WA_INACTIVE, 0);
    }
    start::hide();  // while the desktop starts, it would come to the front again
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_shell_hook && msg) {
        if (wp == HSHELL_TASKMAN) {
            quick::hide();
            start::toggle();
        } else if (wp == HSHELL_FLASH) {
            for (Button &b : g_buttons)
                if (b.window == reinterpret_cast<HWND>(lp) && b.window != g_active) b.alert = true;
        }
        refresh();
        changed();
        return 0;
    }
    if (msg == look_message()) {
        ui::load_theme();
        close_popup();
        if (g_edge != static_cast<int>(wp)) {  // all programs hear of another work area
            g_edge = static_cast<int>(wp);
            place();
        }
        changed();
        return 0;
    }
    if (msg == kReloadPins) {
        load_pins();
        rebuild_items();
        changed();
        tell_reach();
        return 0;
    }
    POINT p = Canvas::pointer(w, lp);
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            draw(BeginPaint(w, &ps));
            EndPaint(w, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_TIMER:
            if (tray::tidy()) changed();
            look_again();
            tell_reach();
            files::look_at_drives();
            return 0;
        case WM_DISPLAYCHANGE: {
            const int before = px(96);
            ui::refresh_dpi();
            if (px(96) != before) close_popup();
            place();
            changed();
            wallpaper::fit(lp);
            return 0;
        }
        case WM_SETTINGCHANGE:
            // Programs started from now on get the variables an installer has added.
            if (lp && !lstrcmpiW(reinterpret_cast<const wchar_t*>(lp), L"Environment")) {
                using Regenerate = BOOL(WINAPI*)(void**, BOOL);
                void* env = nullptr;
                if (auto f = reinterpret_cast<Regenerate>(GetProcAddress(GetModuleHandleW(L"shell32.dll"), "RegenerateUserEnvironment")))
                    f(&env, TRUE);
            }
            if (wp == SPI_SETDESKWALLPAPER) wallpaper::paint();
            return 0;
        case WM_HOTKEY:
            if (wp < ARRAYSIZE(kKeys)) key(kKeys[wp]);
            return 0;
        case WM_COPYDATA: {
            const auto &data = *reinterpret_cast<COPYDATASTRUCT *>(lp);
            if (data.dwData == kStartProgram && data.lpData) {  // from the list in Android; does not wait for it
                programs::Program chosen{};
                chosen.path.assign(static_cast<const wchar_t *>(data.lpData), data.cbData / sizeof(wchar_t));
                programs::start(chosen);
                return TRUE;
            }
            return data.dwData == 0 ? app_bar(data) : tray::message(data);
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: {
            hide_tip();
            g_clicked = true;
            Place at = place_at(p.x);
            p = Canvas::on_screen(w, p);
            if (at.part == Part::Tray) tray::mouse(at.index, msg, p);
            return 0;
        }
        case WM_LBUTTONUP: {
            Place at = place_at(p.x);
            p = Canvas::on_screen(w, p);
            click(at, p);
            return 0;
        }
        case WM_RBUTTONUP: {
            Place at = place_at(p.x);
            p = Canvas::on_screen(w, p);
            if (at.part == Part::Tray) tray::mouse(at.index, msg, p);
            else if (at.part == Part::Window) item_context_menu(at.index, p);
            else menu(p);
            return 0;
        }
        case WM_MOUSEMOVE: {
            Place at = place_at(p.x);
            if (at.part == Part::Tray) {
                tray::mouse(at.index, msg, Canvas::on_screen(w, p));
            }
            if (!(at == g_hover)) {
                g_hover = at;
                g_clicked = false;
                hide_tip();
                changed();
                TRACKMOUSEEVENT t{sizeof t, TME_LEAVE | TME_HOVER, w, 500};
                TrackMouseEvent(&t);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT sp{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(w, &sp);
            if (Canvas::from_right) sp.x = bar().right - 1 - sp.x;
            if (place_at(sp.x).part == Part::Status) {
                quick::scroll_volume(GET_WHEEL_DELTA_WPARAM(wp));
            }
            return 0;
        }
        case WM_MOUSEHOVER: show_tip_here(); return 0;
        case WM_MOUSELEAVE:
            g_hover = {};
            hide_tip();
            changed();
            return 0;
        case WM_CLOSE: return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static DWORD WINAPI run(void *) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ui::init();
    Canvas::from_right = right_to_left();

    // Programs look for the taskbar by this class name.
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof cls;
    cls.style = CS_DBLCLKS;
    cls.lpfnWndProc = proc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.lpszClassName = L"Shell_TrayWnd";
    RegisterClassExW(&cls);
    read_align();
    read_icons_only();
    load_pins();
    rebuild_items();
    g_window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, cls.lpszClassName, L"", WS_POPUP | WS_CLIPCHILDREN, 0,
                               0, 0, 0, nullptr, nullptr, cls.hInstance, nullptr);
    if (g_window) {
        // ITaskbarList::HrInit looks for this property, and installers with buttons on the taskbar end without it. The window takes their
        // messages and does nothing yet.
        cls.lpfnWndProc = DefWindowProcW;
        cls.lpszClassName = L"MSTaskListWClass";
        RegisterClassExW(&cls);
        SetPropW(g_window, L"TaskbandHWND", CreateWindowExW(0, cls.lpszClassName, L"", WS_CHILD, 0, 0, 0, 0, g_window, nullptr, cls.hInstance, nullptr));
        // The desktop asks on which screen the taskbar is. Without an answer Windows does not keep the places of the icons: they are lost with
        // Refresh, and go back when they are dragged.
        SetPropW(g_window, L"TaskbarMonitor", MonitorFromWindow(g_window, MONITOR_DEFAULTTOPRIMARY));
        g_tip = ui::popup(L"PntTip", DefWindowProcW, WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
        place();
        tray::init();
        quick::init();
        switcher::init();
        start::init();
        g_shell_hook = RegisterWindowMessageW(L"SHELLHOOK");
        RegisterShellHookWindow(g_window);
        for (int i = 0; i < static_cast<int>(ARRAYSIZE(kKeys)); i++)
            RegisterHotKey(g_window, i, kKeys[i].modifiers | (kKeys[i].vk == VK_TAB ? 0 : MOD_NOREPEAT), kKeys[i].vk);
        SetTimer(g_window, kClock, 1000, nullptr);
        // Programs that run already put their icons here now.
        SendNotifyMessageW(HWND_BROADCAST, RegisterWindowMessageW(L"TaskbarCreated"), 0, 0);
    }
    SetEvent(g_ready);
    MSG msg;
    while (g_window && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

bool start() {
    g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE thread = CreateThread(nullptr, 0, run, nullptr, 0, nullptr);
    if (!thread) return false;
    CloseHandle(thread);
    WaitForSingleObject(g_ready, INFINITE);
    return g_window != nullptr;
}

HWND window() { return g_window; }

void set_desktop(HWND desktop) { g_desktop = desktop; }
HWND desktop() { return g_desktop; }

}
