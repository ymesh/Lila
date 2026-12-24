#include "ui/DragWheel.h"

#include <utility>

#ifdef _WIN32
#include <windows.h>
#pragma comment(lib, "user32.lib")
#endif

namespace lila::ui
{
#ifdef _WIN32
namespace
{
HHOOK gWheelHook = nullptr;
std::function<bool(int)> gOnWheel;
WPARAM gReleaseMessage = WM_MBUTTONUP;

void removeWheelHook()
{
    if (gWheelHook)
        UnhookWindowsHookEx(std::exchange(gWheelHook, nullptr));
}

LRESULT CALLBACK wheelHook(int code, WPARAM message, LPARAM data)
{
    if (code == HC_ACTION)
    {
        // The drop runs inside the drag loop, and a slow one would hold up the mouse for the whole system.
        if (message == gReleaseMessage)
            removeWheelHook();
        else if (message == WM_MOUSEWHEEL &&
                 gOnWheel(static_cast<short>(HIWORD(reinterpret_cast<const MSLLHOOKSTRUCT*>(data)->mouseData))))
            return 1;
    }
    return CallNextHookEx(nullptr, code, message, data);
}
} // namespace

DragWheel::DragWheel(std::function<bool(int)> onWheel, Qt::MouseButton button)
{
    removeWheelHook();
    // The hook hears physical buttons, so a left-handed mouse's primary button is the right one.
    gReleaseMessage = button == Qt::MiddleButton ? WM_MBUTTONUP : GetSystemMetrics(SM_SWAPBUTTON) ? WM_RBUTTONUP : WM_LBUTTONUP;
    gOnWheel = std::move(onWheel);
    gWheelHook = SetWindowsHookExW(WH_MOUSE_LL, wheelHook, GetModuleHandleW(nullptr), 0);
}

DragWheel::~DragWheel()
{
    removeWheelHook();
    gOnWheel = nullptr;
}
#else
DragWheel::DragWheel(std::function<bool(int)>, Qt::MouseButton) {}
DragWheel::~DragWheel() = default;
#endif
} // namespace lila::ui
