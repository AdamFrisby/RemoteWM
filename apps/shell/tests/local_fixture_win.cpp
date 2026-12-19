// A disposable cooperating Win32 app. Only its own EDIT receives input. No desktop capture,
// foreground changes, global input or access to any other window.
#include <windows.h>

#include <QCoreApplication>
#include <QTcpSocket>
#include <cstdio>

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const auto port = app.arguments().value(1).toUShort();
    if (!port)
        return 1;
    QTcpSocket link;
    link.connectToHost(QHostAddress::LocalHost, port);
    if (!link.waitForConnected(3000))
        return 2;
    std::printf("%u\n", unsigned(link.localPort()));
    std::fflush(stdout);

    constexpr int w = 760, h = 480;
    HWND edit = CreateWindowExW(WS_EX_NOACTIVATE, L"EDIT", L"sample", WS_POPUP | ES_MULTILINE, 0, 0, w, h, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!edit)
        return 3;
    const RECT bounds{0, 0, w, h};
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !dc)
        return 4;
    auto old = SelectObject(dc, bitmap);
    while (link.state() == QAbstractSocket::ConnectedState) {
        if (!link.canReadLine() && !link.waitForReadyRead(10000))
            break;
        if (!link.canReadLine())
            continue;
        const auto cmd = link.readLine(64).trimmed().split(' ');
        if (cmd.size() == 3 && cmd[0] == "click") {
            const int x = cmd[1].toInt(), y = cmd[2].toInt();
            if (x < 0 || x >= w || y < 0 || y >= h)
                break;
            const auto at = SendMessageW(edit, EM_CHARFROMPOS, 0, MAKELPARAM(x, y));
            SendMessageW(edit, EM_SETSEL, LOWORD(at), LOWORD(at));
        } else if (cmd.size() == 2 && cmd[0] == "type") {
            const auto c = cmd[1].toUInt();
            if (c < 32 || c > 126)
                break;
            SendMessageW(edit, WM_CHAR, c, 1);
        } else if (cmd[0] != "frame") {
            break;
        }
        if (IsWindowVisible(edit) || GetForegroundWindow() == edit)
            return 5;
        FillRect(dc, &bounds, GetSysColorBrush(COLOR_WINDOW));
        SendMessageW(edit, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
        GdiFlush();
        wchar_t text[128]{};
        GetWindowTextW(edit, text, 128);
        link.write(QString::fromWCharArray(text).toLatin1() + '\n');
        link.write(static_cast<const char*>(bits), w * h * 4);
        while (link.bytesToWrite() && link.waitForBytesWritten(3000)) {
        }
    }
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    DestroyWindow(edit);
    return 0;
}
