#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "ui/WindowFrame.h"

#include <QApplication>
#include <QMainWindow>
#include <QMenuBar>

#include <windows.h>

namespace
{
namespace wf = lila::ui::windowFrame;

class Window : public QMainWindow
{
protected:
    bool nativeEvent(const QByteArray& type, void* message, qintptr* result) override
    {
        return wf::nativeEvent(this, type, message, result) || QMainWindow::nativeEvent(type, message, result);
    }
};

LRESULT hit(HWND hwnd, int x, int y)
{
    return SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(x, y));
}

POINT clientOrigin(HWND hwnd)
{
    POINT p{0, 0};
    ClientToScreen(hwnd, &p);
    return p;
}
} // namespace

TEST_CASE("Lila's title bar takes the caption and keeps the frame")
{
    Window w;
    w.menuBar()->addMenu("File");
    w.setGeometry(200, 200, 800, 600);
    const HWND hwnd = HWND(w.winId());
    RECT before;
    GetWindowRect(hwnd, &before);
    const LONG systemTop = clientOrigin(hwnd).y;
    REQUIRE(systemTop > before.top);

    wf::apply(&w, true, {[](QPoint at) { return at.y() < 20 && at.x() > 400; }, [] { return static_cast<QWidget*>(nullptr); }});
    CHECK(wf::active(&w));
    RECT frame, client;
    GetWindowRect(hwnd, &frame);
    GetClientRect(hwnd, &client);
    const POINT origin = clientOrigin(hwnd);
    CHECK(origin.y == frame.top);
    // Qt's idea of the client area matches the window's.
    const qreal dpr = w.devicePixelRatioF();
    CHECK(qRound(w.height() * dpr) == client.bottom);
    CHECK(qRound(w.width() * dpr) == client.right);
    // The client size is kept: the frame lost the caption instead.
    CHECK(frame.bottom - frame.top < before.bottom - before.top);

    const int border = GetSystemMetricsForDpi(SM_CYFRAME, GetDpiForWindow(hwnd)) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, GetDpiForWindow(hwnd));
    const int midX = (frame.left + frame.right) / 2;
    CHECK(hit(hwnd, midX, frame.top + 1) == HTTOP);
    CHECK(hit(hwnd, frame.left + 1, frame.top + 1) == HTTOPLEFT);
    CHECK(hit(hwnd, origin.x + qRound(500 * dpr), frame.top + border + qRound(5 * dpr)) == HTCAPTION);
    CHECK(hit(hwnd, origin.x + qRound(100 * dpr), frame.top + border + qRound(5 * dpr)) == HTCLIENT);
    CHECK(hit(hwnd, midX, frame.top + (frame.bottom - frame.top) / 2) == HTCLIENT);
    CHECK(hit(hwnd, frame.left, frame.top + (frame.bottom - frame.top) / 2) == HTLEFT);

    wf::apply(&w, false, {});
    CHECK_FALSE(wf::active(&w));
    CHECK(clientOrigin(hwnd).y > frame.top);
    CHECK(hit(hwnd, origin.x + qRound(500 * dpr), clientOrigin(hwnd).y + 5) == HTCLIENT);
}

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    doctest::Context ctx(argc, argv);
    return ctx.run();
}
