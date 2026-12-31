#include "input/windows_ink_injector.h"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace sidecar::input {

namespace {

std::string LastErrStr(const char* fn) {
    std::ostringstream oss;
    oss << fn << " failed (Win32 err=" << GetLastError() << ")";
    return oss.str();
}

}  // namespace

WindowsInkInjector::~WindowsInkInjector() {
    Shutdown();
}

void WindowsInkInjector::Shutdown() {
    if (pen_device_) {
        DestroySyntheticPointerDevice(pen_device_);
        pen_device_ = nullptr;
    }
    if (touch_device_) {
        DestroySyntheticPointerDevice(touch_device_);
        touch_device_ = nullptr;
    }
    prev_pen_contact_ = false;
    prev_pen_range_ = false;
}

bool WindowsInkInjector::Initialize(RECT target_monitor_rect, std::string& out_error) {
    Shutdown();
    monitor_rect_ = target_monitor_rect;

    pen_device_ = CreateSyntheticPointerDevice(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
    if (!pen_device_) {
        out_error = LastErrStr("CreateSyntheticPointerDevice(PT_PEN)");
        return false;
    }

    touch_device_ = CreateSyntheticPointerDevice(PT_TOUCH, 10, POINTER_FEEDBACK_DEFAULT);
    if (!touch_device_) {
        out_error = LastErrStr("CreateSyntheticPointerDevice(PT_TOUCH)");
        Shutdown();
        return false;
    }

    return true;
}

POINT WindowsInkInjector::MapNormalizedToDesktop(float nx, float ny) const {
    float cx = std::clamp(nx, 0.0f, 1.0f);
    float cy = std::clamp(ny, 0.0f, 1.0f);
    LONG w = monitor_rect_.right - monitor_rect_.left;
    LONG h = monitor_rect_.bottom - monitor_rect_.top;
    POINT pt{};
    pt.x = monitor_rect_.left + static_cast<LONG>(std::lround(cx * static_cast<float>(w)));
    pt.y = monitor_rect_.top + static_cast<LONG>(std::lround(cy * static_cast<float>(h)));
    return pt;
}

bool WindowsInkInjector::InjectPencil(const PencilSample& sample, std::string& out_error) {
    if (!pen_device_) {
        out_error = "Pen synthetic device not initialized.";
        return false;
    }

    POINTER_TYPE_INFO info{};
    info.type = PT_PEN;

    auto& pen = info.penInfo;
    auto& pi = pen.pointerInfo;
    pi.pointerType = PT_PEN;
    pi.pointerId = 1;
    pi.ptPixelLocation = MapNormalizedToDesktop(sample.norm_x, sample.norm_y);

    POINTER_FLAGS flags = POINTER_FLAG_NONE;
    if (sample.in_contact) {
        if (!prev_pen_contact_) {
            flags = POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        } else {
            flags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        }
    } else if (prev_pen_contact_) {
        flags = POINTER_FLAG_UP | (sample.in_range ? POINTER_FLAG_INRANGE : POINTER_FLAG_NONE);
    } else if (sample.in_range) {
        flags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE;
    } else if (prev_pen_range_) {
        flags = POINTER_FLAG_UPDATE;  // Leaving hover range
    } else {
        return true;  // Nothing changed while out of range
    }
    pi.pointerFlags = flags;

    pen.penFlags = PEN_FLAG_NONE;
    if (sample.barrel_pressed) pen.penFlags |= PEN_FLAG_BARREL;
    if (sample.eraser) pen.penFlags |= PEN_FLAG_ERASER;

    pen.penMask = PEN_MASK_PRESSURE | PEN_MASK_ROTATION | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
    float clamped_p = std::clamp(sample.pressure, 0.0f, 1.0f);
    pen.pressure = sample.in_contact
                       ? static_cast<UINT32>(std::clamp(std::lround(clamped_p * 1024.0f), 1L, 1024L))
                       : 0;
    pen.rotation = sample.rotation_deg % 360;
    pen.tiltX = std::clamp(sample.tilt_x_deg, -90, 90);
    pen.tiltY = std::clamp(sample.tilt_y_deg, -90, 90);

    prev_pen_contact_ = sample.in_contact;
    prev_pen_range_ = sample.in_range || sample.in_contact;

    if (!InjectSyntheticPointerInput(pen_device_, &info, 1)) {
        out_error = LastErrStr("InjectSyntheticPointerInput(PT_PEN)");
        return false;
    }
    return true;
}

bool WindowsInkInjector::InjectTouch(const std::vector<TouchContact>& contacts, std::string& out_error) {
    if (!touch_device_) {
        out_error = "Touch synthetic device not initialized.";
        return false;
    }
    if (contacts.empty()) return true;

    const size_t count = std::min<size_t>(contacts.size(), 10);
    std::vector<POINTER_TYPE_INFO> infos(count);

    for (size_t i = 0; i < count; ++i) {
        const auto& c = contacts[i];
        auto& info = infos[i];
        info.type = PT_TOUCH;

        auto& t = info.touchInfo;
        auto& pi = t.pointerInfo;
        pi.pointerType = PT_TOUCH;
        pi.pointerId = c.pointer_id;
        pi.ptPixelLocation = MapNormalizedToDesktop(c.norm_x, c.norm_y);

        if (c.down) {
            pi.pointerFlags = POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        } else if (c.up) {
            pi.pointerFlags = POINTER_FLAG_UP;
        } else if (c.active) {
            pi.pointerFlags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        } else {
            pi.pointerFlags = POINTER_FLAG_UPDATE;
        }

        LONG r = static_cast<LONG>(std::max(2.0f, c.radius_px));
        t.touchFlags = TOUCH_FLAG_NONE;
        t.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
        t.rcContact = {
            pi.ptPixelLocation.x - r,
            pi.ptPixelLocation.y - r,
            pi.ptPixelLocation.x + r,
            pi.ptPixelLocation.y + r,
        };
        t.pressure = c.up ? 0 : 512;
    }

    if (!InjectSyntheticPointerInput(touch_device_, infos.data(), static_cast<UINT32>(count))) {
        out_error = LastErrStr("InjectSyntheticPointerInput(PT_TOUCH)");
        return false;
    }
    return true;
}

}  // namespace sidecar::input
