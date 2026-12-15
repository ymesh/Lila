#include "ui/WindowFrame.h"

#include <QMainWindow>
#include <QPointer>
#include <QStyle>
#include <QWindow>
#include <QtMath>

#ifdef _WIN32
#include <QtGui/qpa/qplatformwindow_p.h>

#include <windows.h>
#include <windowsx.h>
#endif

namespace lila::ui::windowFrame
{
#ifdef _WIN32
namespace
{
struct State
{
    QPointer<QMainWindow> window;
    bool custom = false;
    Hooks hooks;
    bool maxHover = false;
    bool maxPressed = false;
};

State& state()
{
    static State s;
    return s;
}

/** The sizing border's thickness in physical pixels: the band at the top that still resizes the window. */
int frameThickness(HWND hwnd)
{
    const UINT dpi = GetDpiForWindow(hwnd);
    return GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

int captionHeight(HWND hwnd)
{
    return GetSystemMetricsForDpi(SM_CYCAPTION, GetDpiForWindow(hwnd));
}

void setMaxState(bool hover, bool pressed)
{
    State& s = state();
    if (s.maxHover == hover && s.maxPressed == pressed)
        return;
    s.maxHover = hover;
    s.maxPressed = pressed;
    if (QWidget* b = s.hooks.maximizeButton ? s.hooks.maximizeButton() : nullptr)
    {
        b->setProperty("ncHover", hover);
        b->setProperty("ncPressed", pressed);
        b->style()->unpolish(b);
        b->style()->polish(b);
        b->update();
    }
}

/** Screen point in physical pixels to the window's logical coordinates. */
QPoint toLocal(QMainWindow* window, HWND hwnd, LPARAM lParam)
{
    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    ScreenToClient(hwnd, &pt);
    const qreal dpr = window->devicePixelRatioF();
    return QPoint(qRound(pt.x / dpr), qRound(pt.y / dpr));
}

bool overMaximize(QMainWindow* window, QPoint local)
{
    const State& s = state();
    QWidget* b = s.hooks.maximizeButton ? s.hooks.maximizeButton() : nullptr;
    return b && b->isVisible() && b->rect().contains(b->mapFrom(window, local));
}

LRESULT hitTest(QMainWindow* window, HWND hwnd, LPARAM lParam)
{
    const QPoint local = toLocal(window, hwnd, lParam);
    if (!window->isMaximized() && !window->isFullScreen())
    {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        RECT r;
        GetWindowRect(hwnd, &r);
        const int border = frameThickness(hwnd);
        if (pt.y < r.top + border)
        {
            if (pt.x < r.left + 2 * border)
                return HTTOPLEFT;
            if (pt.x >= r.right - 2 * border)
                return HTTOPRIGHT;
            return HTTOP;
        }
    }
    if (overMaximize(window, local))
        return HTMAXBUTTON;
    const State& s = state();
    if (s.hooks.isCaption && s.hooks.isCaption(local))
        return HTCAPTION;
    return HTCLIENT;
}
} // namespace

bool supported()
{
    return true;
}

void apply(QMainWindow* window, bool custom, Hooks hooks)
{
    State& s = state();
    s.window = window;
    s.custom = custom;
    s.hooks = std::move(hooks);
    const HWND hwnd = HWND(window->winId());
    QWindow* qw = window->windowHandle();
    auto* native = qw ? qw->nativeInterface<QNativeInterface::Private::QWindowsWindow>() : nullptr;
    if (!native)
        return;
    // The client area starts at the window's top edge: the caption and the top sizing border become Lila's.
    const QMargins margins = custom ? QMargins(0, -(captionHeight(hwnd) + frameThickness(hwnd)), 0, 0) : QMargins();
    if (native->customMargins() != margins)
    {
        // Qt resizes the frame to keep the client size; a maximized window keeps its frame instead.
        const bool keepFrame = window->isMaximized() || window->isFullScreen();
        RECT frame;
        GetWindowRect(hwnd, &frame);
        native->setCustomMargins(margins);
        if (keepFrame)
            SetWindowPos(hwnd, nullptr, frame.left, frame.top, frame.right - frame.left, frame.bottom - frame.top,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    // A maximized window overhangs the screen by its sizing border, so the top of the client area is off screen.
    const int overhang = custom && window->isMaximized() ? qCeil(frameThickness(hwnd) / window->devicePixelRatioF()) : 0;
    window->setContentsMargins(0, overhang, 0, 0);
}

bool active(const QMainWindow* window)
{
    const State& s = state();
    return s.window == window && s.custom;
}

bool nativeEvent(QMainWindow* window, const QByteArray&, void* message, qintptr* result)
{
    const State& s = state();
    if (s.window != window || !s.custom)
        return false;
    MSG* msg = static_cast<MSG*>(message);
    switch (msg->message)
    {
    case WM_NCHITTEST:
    {
        // The side and bottom borders are still the system's.
        const LRESULT def = DefWindowProcW(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        *result = def == HTCLIENT ? hitTest(window, msg->hwnd, msg->lParam) : def;
        return true;
    }
    // Over the maximize button the mouse is non-client: Windows shows Snap Layouts, and the button's look and click are handled here.
    case WM_NCMOUSEMOVE:
        if (msg->wParam == HTMAXBUTTON)
        {
            TRACKMOUSEEVENT track{sizeof(TRACKMOUSEEVENT), TME_LEAVE | TME_NONCLIENT, msg->hwnd, 0};
            TrackMouseEvent(&track);
            setMaxState(true, s.maxPressed);
            *result = 0;
            return true;
        }
        setMaxState(false, false);
        return false;
    case WM_NCMOUSELEAVE:
        setMaxState(false, false);
        return false;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
        if (msg->wParam == HTMAXBUTTON)
        {
            setMaxState(true, true);
            *result = 0;
            return true;
        }
        return false;
    case WM_NCLBUTTONUP:
        if (msg->wParam == HTMAXBUTTON)
        {
            const bool click = s.maxPressed;
            setMaxState(true, false);
            if (click)
                window->isMaximized() ? window->showNormal() : window->showMaximized();
            *result = 0;
            return true;
        }
        return false;
    case WM_MOUSEMOVE:
        setMaxState(false, false);
        return false;
    default:
        return false;
    }
}
#else
bool supported()
{
    return false;
}

void apply(QMainWindow*, bool, Hooks)
{
}

bool active(const QMainWindow*)
{
    return false;
}

bool nativeEvent(QMainWindow*, const QByteArray&, void*, qintptr*)
{
    return false;
}
#endif
} // namespace lila::ui::windowFrame
