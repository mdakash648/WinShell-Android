#pragma once
#include "ui.hpp"

// Quick Settings (Control Center) popup and shared battery/hardware status helpers.
namespace quick {

struct Battery {
    bool present = false;
    bool charging = false;
    bool ac_online = false;
    int percent = -1;  // 0..100, or -1 if unknown
};

struct HardwareState {
    bool bridge_ready = false;  // set true in Phase 2 when Android sends live state
    bool wifi_on = true;
    bool wifi_connected = false;
    bool mobile_connected = false;
    bool ethernet_connected = false;
    wchar_t wifi_name[64] = L"";
    bool bt_on = false;
    bool bt_connected = false;
    int volume = 70;
    bool muted = false;
    int brightness = 70;
};

void init();   // on the taskbar's thread
void toggle();
void hide();
bool shown();

Battery battery();
void draw_battery_icon(Canvas &c, RECT box, const Battery &b, COLORREF color);
void draw_signal_icon(Canvas &c, RECT box, COLORREF color);

// Adjusts volume from a mouse wheel delta (e.g. scrolling over the taskbar Status pill).
void scroll_volume(int wheel_delta);

// Called by Phase 2 Android bridge whenever hardware state changes.
void set_hardware_state(const HardwareState &state);
const HardwareState &state();
bool poll_android();  // reads live Android state via \\.\PntAndroid IOCTL 0x222004; true if changed

}
