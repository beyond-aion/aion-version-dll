#include "module_load.h"
#include "mods.h"

// With the Windows 11 setting "Use the Print screen key to open screen capture", PrintScreen opens the Snipping Tool over the client on top
// of the client's own screenshot. Windows leaves the key alone while a program holds it as a hot key, so the client window holds it while it
// is in the foreground, and gets the hot key as the key up it takes its screenshots on. The hot key also keeps Windows from copying the screen
// to the clipboard, so the fix puts the screenshot there itself, or else copies the client area.

static const int HOT_KEY_ID = 0x5C01;

/// From the screenshot fix: whether it takes over the next screenshot and puts that picture on the clipboard.
bool CopyNextScreenshot();
static HWND s_holder;
static HWND s_refused; // another program already holds the key

/// Called from the client's message loop, on the window's thread.
void UpdatePrintScreenHotKey(HWND window, bool foreground) {
    if (foreground) {
        if (!s_holder && s_refused != window) {
            if (RegisterHotKey(window, HOT_KEY_ID, MOD_NOREPEAT, VK_SNAPSHOT)) {
                s_holder = window;
            } else {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    MODULE_LOG("print screen fix: another program holds the key (error %lu)", GetLastError());
                }
                s_refused = window;
            }
        }
    } else {
        if (s_holder) {
            UnregisterHotKey(s_holder, HOT_KEY_ID);
            s_holder = nullptr;
        }
        s_refused = nullptr;
    }
}

static void CopyToClipboard(HWND window) {
    DWORD sequence = GetClipboardSequenceNumber();
    RECT rect;
    if (!GetClientRect(window, &rect)) {
        return;
    }
    MapWindowPoints(window, nullptr, (POINT*)&rect, 2);
    int width = rect.right - rect.left, height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return;
    }
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
    HGDIOBJ old = SelectObject(memory, bitmap);
    BOOL captured = old && BitBlt(memory, 0, 0, width, height, screen, rect.left, rect.top, SRCCOPY);
    SelectObject(memory, old);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    // a null handle would be a promise to render the format later, which the client window does not keep
    if (bitmap && captured && OpenClipboard(window)) {
        if (GetClipboardSequenceNumber() == sequence && EmptyClipboard() && SetClipboardData(CF_BITMAP, bitmap)) {
            bitmap = nullptr; // the clipboard owns it now
        }
        CloseClipboard();
    }
    if (bitmap) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            MODULE_LOG("print screen fix: could not copy the screenshot to the clipboard (error %lu)", GetLastError());
        }
        DeleteObject(bitmap);
    }
}

/// Turns the hot key into the key up the client expects and drops a real key up meanwhile, so that a press takes one screenshot. False for a
/// message to drop. Removed is false for a message left in the queue, which comes back.
bool TranslatePrintScreen(MSG* msg, bool removed) {
    if (!s_holder || msg->hwnd != s_holder) {
        return true;
    }
    if (msg->message == WM_HOTKEY && msg->wParam == HOT_KEY_ID) {
        // the picture of the screenshot itself, when the screenshot fix can give it; otherwise the screen as it is now
        if (removed && g_modsConfig.screenshotClipboard && !CopyNextScreenshot()) {
            CopyToClipboard(s_holder);
        }
        msg->message = WM_KEYUP;
        msg->wParam = VK_SNAPSHOT;
        msg->lParam = 0xC1370001; // scan code 37h, extended, released
        return true;
    }
    return !((msg->message == WM_KEYUP || msg->message == WM_SYSKEYUP) && msg->wParam == VK_SNAPSHOT);
}
