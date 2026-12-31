#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sidecar::input {

// Normalized Apple Pencil / Stylus state received from iPad HIDRelay uplink
struct PencilSample {
    float norm_x = 0.0f;       // [0.0, 1.0] across iPad display width
    float norm_y = 0.0f;       // [0.0, 1.0] across iPad display height
    float pressure = 0.0f;     // [0.0, 1.0] -> mapped to Windows Ink [0, 1024]
    int32_t tilt_x_deg = 0;    // [-90, +90] degrees
    int32_t tilt_y_deg = 0;    // [-90, +90] degrees
    uint32_t rotation_deg = 0; // [0, 359] degrees (azimuth)
    bool in_range = false;     // Stylus hovering or touching
    bool in_contact = false;   // Tip touching glass
    bool barrel_pressed = false;
    bool eraser = false;
};

// Single finger contact for Multi-Touch (up to 10 simultaneous fingers)
struct TouchContact {
    uint32_t pointer_id = 0;
    float norm_x = 0.0f;
    float norm_y = 0.0f;
    float radius_px = 12.0f;
    bool down = false;
    bool active = false;
    bool up = false;
};

// Injects native Windows Ink Pen (Apple Pencil 2) and Multi-Touch events directly into
// the target virtual monitor rectangle using Windows 10/11 Synthetic Pointer Input APIs.
class WindowsInkInjector {
public:
    WindowsInkInjector() = default;
    ~WindowsInkInjector();

    WindowsInkInjector(const WindowsInkInjector&) = delete;
    WindowsInkInjector& operator=(const WindowsInkInjector&) = delete;

    // Initializes synthetic pen (1 contact) and multi-touch (up to 10 contacts) devices.
    // target_monitor_rect: virtual desktop coordinates of the iPad secondary display.
    bool Initialize(RECT target_monitor_rect, std::string& out_error);

    void UpdateMonitorRect(RECT target_monitor_rect) { monitor_rect_ = target_monitor_rect; }

    bool InjectPencil(const PencilSample& sample, std::string& out_error);
    bool InjectTouch(const std::vector<TouchContact>& contacts, std::string& out_error);

    void Shutdown();

private:
    POINT MapNormalizedToDesktop(float nx, float ny) const;

    HSYNTHETICPOINTERDEVICE pen_device_ = nullptr;
    HSYNTHETICPOINTERDEVICE touch_device_ = nullptr;
    RECT monitor_rect_{0, 0, 2388, 1668};
    bool prev_pen_contact_ = false;
    bool prev_pen_range_ = false;
};

}  // namespace sidecar::input
