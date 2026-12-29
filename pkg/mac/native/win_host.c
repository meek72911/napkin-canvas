// Native Win32 window host and CPU DIB presenter for Napkin Canvas on Windows.
// Compiled only on Windows; empty translation unit on macOS and Linux.
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <imm.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <stdint.h>
#include "win_damage.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

#define WM_NK_WAKE (WM_APP + 1)

// Event kind tags shared with pkg/mac/win.blood.
enum NkWinEventKind {
    NK_EV_NONE = 0,
    NK_EV_WOKEN = 1,
    NK_EV_REDRAW = 2,
    NK_EV_CLOSE = 3,
    NK_EV_RESIZED = 4,
    NK_EV_SCALE = 5,
    NK_EV_FOCUSED = 6,
    NK_EV_POINTER_MOVED = 7,
    NK_EV_POINTER_ENTERED = 8,
    NK_EV_POINTER_LEFT = 9,
    NK_EV_POINTER_BUTTON = 10,
    NK_EV_WHEEL = 11,
    NK_EV_KEY = 12,
    NK_EV_MODIFIERS = 13,
    NK_EV_THEME = 14,
    NK_EV_IME_PREEDIT = 15,
    NK_EV_IME_COMMIT = 16,
    NK_EV_DIALOG_CLOSED = 17,
    NK_EV_OPEN_FILE = 18,
    NK_EV_POINTER_CANCELLED = 19,
};

typedef struct NkWinEvent {
    uint32_t kind;
    uint32_t u1;       // width / button / vk / focused / dark / token_lo
    uint32_t u2;       // height / pressed / scancode / token_hi
    uint32_t u3;       // clicks / repeat / modifiers_bits / has_path
    double f1;         // x / scale / dx
    double f2;         // y / dy
    uint8_t text[512]; // UTF-8 key text, IME string, or file/folder path (NUL-terminated)
} NkWinEvent;

#define NK_QUEUE_CAP 512

static HWND g_hwnd = NULL;
static HINSTANCE g_hinst = NULL;
static int g_class_registered = 0;
static volatile LONG g_woken = 0;
static volatile LONG g_redraw_pending = 0;
static volatile LONG g_close_pending = 0;
static int g_tracking_mouse = 0;
static int g_drag_button = -1;
static int g_is_fullscreen = 0;
static DWORD g_saved_style = 0;
static RECT g_saved_rect = {0, 0, 0, 0};
static HCURSOR g_cursor = NULL;
static uint32_t g_last_mods = 0;
static uint32_t g_last_w = 0;
static uint32_t g_last_h = 0;
static double g_last_scale = 1.0;
static uint64_t g_dialog_token = 0;
static int g_ime_allowed = 0;

// Retained top-down 32-bit BGRA DIB backbuffer for flicker-free presentation and WM_PAINT.
static HDC g_memdc = NULL;
static HBITMAP g_dib = NULL;
static HBITMAP g_old_bmp = NULL;
static void *g_dib_bits = NULL;
static int g_dib_w = 0;
static int g_dib_h = 0;
static int g_dib_valid = 0;

static NkWinEvent g_queue[NK_QUEUE_CAP];
static uint32_t g_q_head = 0;
static uint32_t g_q_tail = 0;

static uint32_t q_count(void) {
    return (g_q_tail + NK_QUEUE_CAP - g_q_head) % NK_QUEUE_CAP;
}

static void q_push(const NkWinEvent *ev) {
    if (g_q_head != g_q_tail &&
        (ev->kind == NK_EV_POINTER_MOVED || ev->kind == NK_EV_RESIZED)) {
        uint32_t previous = (g_q_tail + NK_QUEUE_CAP - 1) % NK_QUEUE_CAP;
        if (g_queue[previous].kind == ev->kind) {
            g_queue[previous] = *ev;
            return;
        }
    }
    uint32_t next = (g_q_tail + 1) % NK_QUEUE_CAP;
    if (next == g_q_head) {
        // Drop oldest when full to stay bounded.
        g_q_head = (g_q_head + 1) % NK_QUEUE_CAP;
    }
    g_queue[g_q_tail] = *ev;
    g_q_tail = next;
}

static int q_pop(NkWinEvent *out) {
    if (g_q_head == g_q_tail) return 0;
    *out = g_queue[g_q_head];
    g_q_head = (g_q_head + 1) % NK_QUEUE_CAP;
    return 1;
}

static uint32_t current_mods(void) {
    uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) m |= 1;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= 2;
    if (GetKeyState(VK_MENU) & 0x8000) m |= 4;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) m |= 8;
    return m;
}

static void maybe_push_mods(void) {
    uint32_t m = current_mods();
    if (m != g_last_mods) {
        g_last_mods = m;
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_MODIFIERS;
        ev.u3 = m;
        q_push(&ev);
    }
}

static double hwnd_scale(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    return (double)dpi / 96.0;
}

static void free_backbuffer(void) {
    if (g_memdc && g_old_bmp) {
        SelectObject(g_memdc, g_old_bmp);
        g_old_bmp = NULL;
    }
    if (g_dib) {
        DeleteObject(g_dib);
        g_dib = NULL;
    }
    if (g_memdc) {
        DeleteDC(g_memdc);
        g_memdc = NULL;
    }
    g_dib_bits = NULL;
    g_dib_w = 0;
    g_dib_h = 0;
    g_dib_valid = 0;
}

static int ensure_backbuffer(HWND hwnd, int w, int h) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 ||
        (uint64_t)w * (uint64_t)h > (256ULL * 1024 * 1024) / 4) return 0;
    if (g_dib && g_dib_w == w && g_dib_h == h) return 1;
    free_backbuffer();
    HDC hdc = GetDC(hwnd);
    if (!hdc) return 0;
    g_memdc = CreateCompatibleDC(hdc);
    if (!g_memdc) {
        ReleaseDC(hwnd, hdc);
        return 0;
    }
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    g_dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &g_dib_bits, NULL, 0);
    ReleaseDC(hwnd, hdc);
    if (!g_dib || !g_dib_bits) {
        free_backbuffer();
        return 0;
    }
    g_old_bmp = (HBITMAP)SelectObject(g_memdc, g_dib);
    if (!g_old_bmp || (HGDIOBJ)g_old_bmp == HGDI_ERROR) {
        g_old_bmp = NULL;
        free_backbuffer();
        return 0;
    }
    g_dib_w = w;
    g_dib_h = h;
    return 1;
}

int nk_win_system_theme(void) {
    DWORD val = 1;
    DWORD sz = sizeof val;
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            NULL,
            &val,
            &sz) == ERROR_SUCCESS) {
        return val == 0 ? 1 : 0; // 1 = Dark, 0 = Light
    }
    return 0;
}

static void apply_dark_titlebar(HWND hwnd) {
    BOOL dark = nk_win_system_theme() ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
}

static void push_button(HWND hwnd, uint32_t button, uint32_t pressed, uint32_t clicks, LPARAM lp) {
    maybe_push_mods();
    double scale = hwnd_scale(hwnd);
    NkWinEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = NK_EV_POINTER_BUTTON;
    ev.u1 = button;
    ev.u2 = pressed;
    ev.u3 = clicks;
    ev.f1 = (double)GET_X_LPARAM(lp) / scale;
    ev.f2 = (double)GET_Y_LPARAM(lp) / scale;
    q_push(&ev);
}

static void push_composition(HIMC himc, DWORD part) {
    NkWinEvent ev = {0};
    ev.kind = part == GCS_RESULTSTR ? NK_EV_IME_COMMIT : NK_EV_IME_PREEDIT;
    LONG bytes = ImmGetCompositionStringW(himc, part, NULL, 0);
    wchar_t buf[512];
    // The event holds 511 bytes of UTF-8. Never consume a partial read.
    if (bytes > 0 && bytes <= (LONG)sizeof buf && bytes % sizeof(wchar_t) == 0 &&
        ImmGetCompositionStringW(himc, part, buf, (DWORD)bytes) == bytes) {
        int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, buf,
            (int)(bytes / sizeof(wchar_t)), (char *)ev.text, (int)sizeof ev.text - 1, NULL, NULL);
        if (n > 0) {
            ev.text[n] = 0;
            q_push(&ev);
            return;
        }
    }
    if (part == GCS_COMPSTR) {
        ev.text[0] = 0;
        q_push(&ev);
    }
}

extern int nk_d3d_win_has_swapchain(void);

static LRESULT CALLBACK nk_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
        // Closing must not be lost in a burst of input or resize notifications.
        InterlockedExchange(&g_close_pending, 1);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (nk_d3d_win_has_swapchain()) {
            // The flip-model swap chain owns the client area; do not paint a GDI
            // background over a presented GPU frame on expose.
            InterlockedExchange(&g_redraw_pending, 1);
        } else if (g_memdc && g_dib && g_dib_w > 0 && g_dib_h > 0) {
            if (!BitBlt(hdc, 0, 0, g_dib_w, g_dib_h, g_memdc, 0, 0, SRCCOPY)) {
                g_dib_valid = 0;
                InterlockedExchange(&g_redraw_pending, 1);
            }
        } else {
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(RGB(22, 24, 30));
            FillRect(hdc, &rc, br);
            DeleteObject(br);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE: {
        if (wp != SIZE_MINIMIZED) {
            uint32_t w = (uint32_t)LOWORD(lp);
            uint32_t h = (uint32_t)HIWORD(lp);
            double scale = hwnd_scale(hwnd);
            if (w > 0 && h > 0 && (w != g_last_w || h != g_last_h || scale != g_last_scale)) {
                g_last_w = w;
                g_last_h = h;
                g_last_scale = scale;
                NkWinEvent ev;
                memset(&ev, 0, sizeof ev);
                ev.kind = NK_EV_RESIZED;
                ev.u1 = w;
                ev.u2 = h;
                ev.f1 = scale;
                q_push(&ev);
                InterlockedExchange(&g_redraw_pending, 1);
            }
        }
        return 0;
    }
    case WM_DPICHANGED: {
        RECT *suggested = (RECT *)lp;
        if (suggested) {
            SetWindowPos(
                hwnd, NULL,
                suggested->left, suggested->top,
                suggested->right - suggested->left,
                suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE
            );
        }
        RECT rc;
        GetClientRect(hwnd, &rc);
        uint32_t w = (uint32_t)(rc.right - rc.left);
        uint32_t h = (uint32_t)(rc.bottom - rc.top);
        double scale = hwnd_scale(hwnd);
        g_last_w = w;
        g_last_h = h;
        g_last_scale = scale;
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_SCALE;
        ev.u1 = w;
        ev.u2 = h;
        ev.f1 = scale;
        q_push(&ev);
        InterlockedExchange(&g_redraw_pending, 1);
        return 0;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS: {
        if (msg == WM_KILLFOCUS) {
            if (GetCapture() == hwnd) ReleaseCapture();
            g_drag_button = -1;
            g_last_mods = 0;
        } else {
            maybe_push_mods();
        }
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_FOCUSED;
        ev.u1 = (msg == WM_SETFOCUS) ? 1 : 0;
        q_push(&ev);
        return 0;
    }
    case WM_MOUSEMOVE: {
        double scale = hwnd_scale(hwnd);
        double x = (double)GET_X_LPARAM(lp) / scale;
        double y = (double)GET_Y_LPARAM(lp) / scale;
        if (!g_tracking_mouse) {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof tme;
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = 0;
            TrackMouseEvent(&tme);
            g_tracking_mouse = 1;
            NkWinEvent en;
            memset(&en, 0, sizeof en);
            en.kind = NK_EV_POINTER_ENTERED;
            en.f1 = x;
            en.f2 = y;
            q_push(&en);
        }
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_POINTER_MOVED;
        ev.f1 = x;
        ev.f2 = y;
        q_push(&ev);
        return 0;
    }
    case WM_MOUSELEAVE: {
        g_tracking_mouse = 0;
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_POINTER_LEFT;
        q_push(&ev);
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        if (g_drag_button < 0) {
            g_drag_button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) ? 0 : 2;
            SetCapture(hwnd);
            push_button(hwnd, (uint32_t)g_drag_button, 1, msg == WM_LBUTTONDBLCLK ? 2 : 1, lp);
        }
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP: {
        int button = msg == WM_LBUTTONUP ? 0 : 2;
        if (g_drag_button == button) {
            // ReleaseCapture synchronously sends WM_CAPTURECHANGED even on normal release.
            g_drag_button = -1;
            if (GetCapture() == hwnd) ReleaseCapture();
            push_button(hwnd, (uint32_t)button, 0, 1, lp);
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (g_drag_button >= 0) {
            g_drag_button = -1;
            NkWinEvent ev = {0};
            ev.kind = NK_EV_POINTER_CANCELLED;
            q_push(&ev);
        }
        return 0;
    case WM_RBUTTONDOWN: push_button(hwnd, 1, 1, 1, lp); return 0;
    case WM_RBUTTONUP: push_button(hwnd, 1, 0, 1, lp); return 0;
    case WM_XBUTTONDOWN: {
        uint32_t btn = (GET_XBUTTON_WPARAM(wp) == XBUTTON1) ? 3 : 4;
        push_button(hwnd, btn, 1, 1, lp);
        return TRUE;
    }
    case WM_XBUTTONUP: {
        uint32_t btn = (GET_XBUTTON_WPARAM(wp) == XBUTTON1) ? 3 : 4;
        push_button(hwnd, btn, 0, 1, lp);
        return TRUE;
    }
    case WM_IME_COMPOSITION: {
        if (!g_ime_allowed) return DefWindowProcW(hwnd, msg, wp, lp);
        HIMC himc = ImmGetContext(hwnd);
        if (himc) {
            if (lp & GCS_RESULTSTR) push_composition(himc, GCS_RESULTSTR);
            if (lp & GCS_COMPSTR) push_composition(himc, GCS_COMPSTR);
            ImmReleaseContext(hwnd, himc);
        }
        return 0;
    }
    case WM_IME_ENDCOMPOSITION: {
        if (g_ime_allowed) {
            NkWinEvent ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = NK_EV_IME_PREEDIT;
            q_push(&ev);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_DROPFILES: {
        HDROP hdrop = (HDROP)wp;
        UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, NULL, 0);
        // Do not dispatch a truncated MAX_PATH string as a valid file. The
        // event ABI is 512 UTF-8 bytes, so reject names that do not fit.
        for (UINT i = 0; i < count && q_count() < NK_QUEUE_CAP - 32; i++) {
            UINT len = DragQueryFileW(hdrop, i, NULL, 0);
            wchar_t wpath[512];
            if (len > 0 && len < 512 && DragQueryFileW(hdrop, i, wpath, len + 1) == len) {
                NkWinEvent ev;
                memset(&ev, 0, sizeof ev);
                ev.kind = NK_EV_OPEN_FILE;
                int u8 = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wpath, -1, (char *)ev.text, (int)sizeof(ev.text), NULL, NULL);
                if (u8 > 1) q_push(&ev);
            }
        }
        DragFinish(hdrop);
        return 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        maybe_push_mods();
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        double scale = hwnd_scale(hwnd);
        double delta = (double)GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA;
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_WHEEL;
        ev.u1 = (msg == WM_MOUSEHWHEEL) ? 1 : 0;
        ev.f1 = (double)pt.x / scale;
        ev.f2 = (double)pt.y / scale;
        // Pack delta as scaled integer in u2 (signed int32 cast) * 1000
        int32_t d1000 = (int32_t)(delta * 1000.0);
        ev.u2 = (uint32_t)d1000;
        q_push(&ev);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        maybe_push_mods();
        int pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) ? 1 : 0;
        int repeat = pressed && ((lp & (1 << 30)) != 0) ? 1 : 0;
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_KEY;
        ev.u1 = (uint32_t)wp;
        ev.u2 = (uint32_t)pressed;
        ev.u3 = (uint32_t)repeat;
        if (pressed) {
            BYTE kb[256];
            if (GetKeyboardState(kb)) {
                // Leave dead-key state to TranslateMessage (Windows 10 1607 and newer).
                wchar_t wbuf[8];
                UINT sc = (UINT)((lp >> 16) & 0xFF);
                int n = ToUnicode((UINT)wp, sc, kb, wbuf, 8, 4);
                if (n > 0 && wbuf[0] >= 32 && wbuf[0] != 127) {
                    int u8 = WideCharToMultiByte(CP_UTF8, 0, wbuf, n, (char *)ev.text, 31, NULL, NULL);
                    if (u8 > 0 && u8 < 32) ev.text[u8] = 0;
                }
            }
        }
        q_push(&ev);
        if (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) return DefWindowProcW(hwnd, msg, wp, lp);
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT && g_cursor != NULL) {
            SetCursor(g_cursor);
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_SETTINGCHANGE: {
        apply_dark_titlebar(hwnd);
        NkWinEvent ev;
        memset(&ev, 0, sizeof ev);
        ev.kind = NK_EV_THEME;
        ev.u1 = (uint32_t)nk_win_system_theme();
        q_push(&ev);
        return 0;
    }
    case WM_NK_WAKE:
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

uint64_t nk_win_now_ns(void) {
    ULONGLONG ticks = 0;
    if (QueryUnbiasedInterruptTime(&ticks)) {
        return (uint64_t)ticks * 100ULL;
    }
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (uint64_t)((double)count.QuadPart * 1e9 / (double)freq.QuadPart);
}

int nk_win_open(const char *title_utf8, int width_pt, int height_pt, int resizable, int activate, int behind, int transparent) {
    if (g_hwnd != NULL) return 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_hinst = GetModuleHandleW(NULL);
    g_cursor = LoadCursorW(NULL, IDC_ARROW);

    if (!g_class_registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc;
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = nk_wndproc;
        wc.hInstance = g_hinst;
        wc.hCursor = g_cursor;
        wc.lpszClassName = L"NapkinCanvasWin32";
        if (!RegisterClassExW(&wc)) return 0;
        g_class_registered = 1;
    }

    wchar_t wtitle[256];
    if (!title_utf8 || MultiByteToWideChar(CP_UTF8, 0, title_utf8, -1, wtitle, 256) <= 0) {
        wcscpy(wtitle, L"Napkin Canvas");
    }

    UINT dpi = GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    double scale = (double)dpi / 96.0;
    int cw = (int)(width_pt * scale + 0.5);
    int ch = (int)(height_pt * scale + 0.5);
    if (cw < 100) cw = 800;
    if (ch < 100) ch = 600;

    DWORD style = WS_OVERLAPPEDWINDOW;
    if (!resizable) style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    DWORD exstyle = WS_EX_APPWINDOW;
    if (!activate) exstyle |= WS_EX_NOACTIVATE;
    if (transparent) exstyle |= WS_EX_LAYERED;

    RECT rc = { 0, 0, cw, ch };
    AdjustWindowRectExForDpi(&rc, style, FALSE, exstyle, dpi);
    int win_w = rc.right - rc.left;
    int win_h = rc.bottom - rc.top;

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + ((work.right - work.left) - win_w) / 2;
    int y = work.top + ((work.bottom - work.top) - win_h) / 2;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;

    g_q_head = 0;
    g_q_tail = 0;
    g_woken = 0;
    g_redraw_pending = 1;
    g_close_pending = 0;
    g_tracking_mouse = 0;
    g_drag_button = -1;
    g_is_fullscreen = 0;
    g_last_mods = 0;

    g_hwnd = CreateWindowExW(exstyle, L"NapkinCanvasWin32", wtitle, style, x, y, win_w, win_h, NULL, NULL, g_hinst, NULL);
    if (!g_hwnd) return 0;

    if (transparent) {
        SetLayeredWindowAttributes(g_hwnd, 0, 0, LWA_ALPHA);
    }
    apply_dark_titlebar(g_hwnd);
    DragAcceptFiles(g_hwnd, TRUE);
    ImmAssociateContextEx(g_hwnd, NULL, 0);
    g_ime_allowed = 0;

    RECT client;
    GetClientRect(g_hwnd, &client);
    g_last_w = (uint32_t)(client.right - client.left);
    g_last_h = (uint32_t)(client.bottom - client.top);
    g_last_scale = hwnd_scale(g_hwnd);

    ShowWindow(g_hwnd, activate ? SW_SHOW : SW_SHOWNOACTIVATE);
    if (behind) {
        SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    UpdateWindow(g_hwnd);
    return 1;
}

extern void nk_d3d_win_shutdown(void);

void nk_win_close(void) {
    nk_d3d_win_shutdown();
    if (g_hwnd) {
        DestroyWindow(g_hwnd);
        g_hwnd = NULL;
    }
    free_backbuffer();
    g_q_head = 0;
    g_q_tail = 0;
    g_woken = 0;
    g_redraw_pending = 0;
    g_close_pending = 0;
    g_is_fullscreen = 0;
}

uint64_t nk_win_hwnd(void) {
    return (uint64_t)(uintptr_t)g_hwnd;
}

void nk_win_set_title(const char *title_utf8) {
    if (!g_hwnd || !title_utf8) return;
    wchar_t wtitle[512];
    if (MultiByteToWideChar(CP_UTF8, 0, title_utf8, -1, wtitle, 512) > 0) {
        SetWindowTextW(g_hwnd, wtitle);
    }
}

void nk_win_focus(void) {
    if (g_hwnd) SetForegroundWindow(g_hwnd);
}

int nk_win_is_fullscreen(void) {
    return g_is_fullscreen;
}

void nk_win_set_fullscreen(int on) {
    if (!g_hwnd || (on != 0) == (g_is_fullscreen != 0)) return;
    if (on) {
        g_saved_style = (DWORD)GetWindowLongW(g_hwnd, GWL_STYLE);
        GetWindowRect(g_hwnd, &g_saved_rect);
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            SetWindowLongW(g_hwnd, GWL_STYLE, g_saved_style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(
                g_hwnd, HWND_TOP,
                mi.rcMonitor.left, mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED
            );
            g_is_fullscreen = 1;
        }
    } else {
        SetWindowLongW(g_hwnd, GWL_STYLE, g_saved_style);
        SetWindowPos(
            g_hwnd, NULL,
            g_saved_rect.left, g_saved_rect.top,
            g_saved_rect.right - g_saved_rect.left,
            g_saved_rect.bottom - g_saved_rect.top,
            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED
        );
        g_is_fullscreen = 0;
    }
}

void nk_win_metrics(uint32_t *out_w, uint32_t *out_h, double *out_scale) {
    if (!g_hwnd) {
        *out_w = 0;
        *out_h = 0;
        *out_scale = 1.0;
        return;
    }
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    *out_w = (uint32_t)(rc.right > rc.left ? rc.right - rc.left : 0);
    *out_h = (uint32_t)(rc.bottom > rc.top ? rc.bottom - rc.top : 0);
    *out_scale = hwnd_scale(g_hwnd);
}

void nk_win_request_redraw(void) {
    if (!g_hwnd) return;
    if (InterlockedExchange(&g_redraw_pending, 1) == 0) {
        PostMessageW(g_hwnd, WM_NK_WAKE, 0, 0);
    }
}

void nk_win_wake(void) {
    InterlockedExchange(&g_woken, 1);
    HWND h = g_hwnd;
    if (h) PostMessageW(h, WM_NK_WAKE, 0, 0);
}

void nk_win_set_cursor(int icon) {
    LPCWSTR id = IDC_ARROW;
    switch (icon) {
    case 1: id = IDC_HAND; break;
    case 2: id = IDC_HAND; break;
    case 3: id = IDC_HAND; break;
    case 4: id = IDC_CROSS; break;
    case 5: id = IDC_IBEAM; break;
    case 6: id = IDC_SIZEALL; break;
    case 7: id = IDC_SIZENWSE; break;
    case 8: id = IDC_SIZENESW; break;
    case 9: id = IDC_SIZENS; break;
    case 10: id = IDC_SIZEWE; break;
    default: id = IDC_ARROW; break;
    }
    g_cursor = LoadCursorW(NULL, id);
    if (g_hwnd && g_cursor) SetCursor(g_cursor);
}

int nk_win_present_words(const uint32_t *pixels, int width, int height) {
    if (!g_hwnd || !pixels || !ensure_backbuffer(g_hwnd, width, height)) return 0;
    // GDI may still have a queued BitBlt reading this DIB.
    if (!GdiFlush()) g_dib_valid = 0;
    NkDamage d = nk_update_dib((uint32_t *)g_dib_bits, pixels, width, height, !g_dib_valid);
    if (d.bottom == 0) return 1;
    g_dib_valid = 0;
    HDC hdc = GetDC(g_hwnd);
    if (!hdc) return 0;
    BOOL ok = BitBlt(hdc, d.left, d.top, d.right - d.left, d.bottom - d.top,
                     g_memdc, d.left, d.top, SRCCOPY);
    ReleaseDC(g_hwnd, hdc);
    g_dib_valid = ok != 0;
    return g_dib_valid;
}

static void pump_messages(void) {
    MSG msg;
    // Drain input incrementally so even a sustained mouse/resize storm cannot
    // fill the ring faster than Blood consumes it or block a redraw indefinitely.
    for (unsigned i = 0; i < 64 && q_count() < NK_QUEUE_CAP - 32; i++) {
        if (!PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) break;
        if (msg.message == WM_QUIT) {
            InterlockedExchange(&g_close_pending, 1);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

int nk_win_next_event(uint64_t timeout_ns, NkWinEvent *out) {
    if (!g_hwnd || !out) return 0;
    memset(out, 0, sizeof *out);
    pump_messages();
    if (InterlockedExchange(&g_close_pending, 0) != 0) {
        out->kind = NK_EV_CLOSE;
        return 1;
    }
    if (q_pop(out)) return 1;
    if (InterlockedExchange(&g_woken, 0) != 0) {
        out->kind = NK_EV_WOKEN;
        return 1;
    }
    if (InterlockedExchange(&g_redraw_pending, 0) != 0) {
        out->kind = NK_EV_REDRAW;
        return 1;
    }
    if (timeout_ns == 0) return 0;

    DWORD wait_ms;
    if (timeout_ns == 18446744073709551615ULL) {
        wait_ms = INFINITE;
    } else {
        uint64_t ms = timeout_ns / 1000000ULL;
        if (ms == 0 && timeout_ns > 0) ms = 1;
        wait_ms = (ms > 0x7FFFFFFFULL) ? 0x7FFFFFFFUL : (DWORD)ms;
    }
    MsgWaitForMultipleObjectsEx(0, NULL, wait_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    pump_messages();
    if (InterlockedExchange(&g_close_pending, 0) != 0) {
        out->kind = NK_EV_CLOSE;
        return 1;
    }
    if (q_pop(out)) return 1;
    if (InterlockedExchange(&g_woken, 0) != 0) {
        out->kind = NK_EV_WOKEN;
        return 1;
    }
    if (InterlockedExchange(&g_redraw_pending, 0) != 0) {
        out->kind = NK_EV_REDRAW;
        return 1;
    }
    return 0;
}

int nk_win_clipboard_set(const char *utf8) {
    // Do not cut a string that win_clipboard_text cannot read back.
    if (!g_hwnd || !utf8 || strlen(utf8) >= 65536) return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (wlen <= 0) return 0;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (size_t)wlen * sizeof(wchar_t));
    if (!mem) return 0;
    wchar_t *dst = (wchar_t *)GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        return 0;
    }
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, dst, wlen);
    GlobalUnlock(mem);
    if (written != wlen || !OpenClipboard(g_hwnd)) {
        GlobalFree(mem);
        return 0;
    }
    if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, mem)) {
        CloseClipboard();
        GlobalFree(mem);
        return 0;
    }
    CloseClipboard();
    return 1;
}

int nk_win_clipboard_get(char *out_buf, int cap) {
    if (!out_buf || cap <= 0) return -1;
    if (!OpenClipboard(g_hwnd)) return -1;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) {
        CloseClipboard();
        return -1;
    }
    const wchar_t *src = (const wchar_t *)GlobalLock(h);
    if (!src) {
        CloseClipboard();
        return -1;
    }
    // Clipboard handles are supplied by other applications. Bound the NUL search
    // by both the backing allocation and the largest string the caller can use.
    SIZE_T units = GlobalSize(h) / sizeof(wchar_t);
    if (units > (SIZE_T)cap) units = (SIZE_T)cap;
    const wchar_t *end = wmemchr(src, 0, units);
    int n = end ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, src,
        (int)(end - src + 1), out_buf, cap, NULL, NULL) : 0;
    GlobalUnlock(h);
    CloseClipboard();
    if (n <= 0) return -1;
    return n - 1;
}

void nk_win_set_ime_allowed(int allowed) {
    if (!g_hwnd) return;
    int on = allowed ? 1 : 0;
    if (on == g_ime_allowed) return;
    g_ime_allowed = on;
    if (!on) {
        HIMC himc = ImmGetContext(g_hwnd);
        if (himc) {
            ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(g_hwnd, himc);
        }
        ImmAssociateContextEx(g_hwnd, NULL, 0);
    } else {
        ImmAssociateContextEx(g_hwnd, NULL, IACE_DEFAULT);
    }
}

void nk_win_set_ime_cursor_area(double x, double y, double w, double h) {
    (void)w;
    if (!g_hwnd || !g_ime_allowed) return;
    HIMC himc = ImmGetContext(g_hwnd);
    if (!himc) return;
    double scale = hwnd_scale(g_hwnd);
    COMPOSITIONFORM cf;
    memset(&cf, 0, sizeof cf);
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = (LONG)(x * scale);
    cf.ptCurrentPos.y = (LONG)((y + h) * scale);
    ImmSetCompositionWindow(himc, &cf);
    ImmReleaseContext(g_hwnd, himc);
}

// Select the directory itself. Never interpret a path as Explorer switches.
int nk_win_reveal_folder(const char *folder) {
    if (!folder || !*folder) return 0;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, folder, -1, NULL, 0);
    if (n < 2 || n > 32768) return 0;
    wchar_t *path = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!path) return 0;
    int ok = 0;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, folder, -1, path, n) == n) {
        for (int i = 0; i < n; i++) if (path[i] == L'/') path[i] = L'\\';
        DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            if (SUCCEEDED(init) || init == RPC_E_CHANGED_MODE) {
                PIDLIST_ABSOLUTE item = NULL;
                if (SUCCEEDED(SHParseDisplayName(path, NULL, &item, 0, NULL)) && item) {
                    ok = SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, NULL, 0));
                    CoTaskMemFree(item);
                }
                if (SUCCEEDED(init)) CoUninitialize();
            }
        }
    }
    free(path);
    return ok;
}

uint64_t nk_win_pick_folder(const char *title_utf8, const char *start_dir_utf8) {
    if (!g_hwnd) return 0;
    uint64_t token = ++g_dialog_token;
    NkWinEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = NK_EV_DIALOG_CLOSED;
    ev.u1 = (uint32_t)(token & 0xFFFFFFFFULL);
    ev.u2 = (uint32_t)(token >> 32);

    HRESULT hr_init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *dlg = NULL;
    if ((SUCCEEDED(hr_init) || hr_init == RPC_E_CHANGED_MODE) && SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_ALL, &IID_IFileOpenDialog, (void **)&dlg)) && dlg) {
        DWORD opts = 0;
        int ready = SUCCEEDED(dlg->lpVtbl->GetOptions(dlg, &opts)) &&
            SUCCEEDED(dlg->lpVtbl->SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST));
        if (title_utf8 && *title_utf8) {
            wchar_t wt[256];
            if (MultiByteToWideChar(CP_UTF8, 0, title_utf8, -1, wt, 256) > 0) {
                dlg->lpVtbl->SetTitle(dlg, wt);
            }
        }
        if (start_dir_utf8 && *start_dir_utf8) {
            wchar_t ws[MAX_PATH];
            if (MultiByteToWideChar(CP_UTF8, 0, start_dir_utf8, -1, ws, MAX_PATH) > 0) {
                IShellItem *folder = NULL;
                if (SUCCEEDED(SHCreateItemFromParsingName(ws, NULL, &IID_IShellItem, (void **)&folder)) && folder) {
                    dlg->lpVtbl->SetFolder(dlg, folder);
                    folder->lpVtbl->Release(folder);
                }
            }
        }
        if (ready && SUCCEEDED(dlg->lpVtbl->Show(dlg, g_hwnd))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(dlg->lpVtbl->GetResult(dlg, &item)) && item) {
                PWSTR wpath = NULL;
                if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &wpath)) && wpath) {
                    int u8 = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wpath, -1, (char *)ev.text, (int)sizeof(ev.text), NULL, NULL);
                    if (u8 > 1) ev.u3 = 1;
                    CoTaskMemFree(wpath);
                }
                item->lpVtbl->Release(item);
            }
        }
        dlg->lpVtbl->Release(dlg);
    }
    if (SUCCEEDED(hr_init)) CoUninitialize();
    q_push(&ev);
    return token;
}

uint64_t nk_win_save_file(const char *title_utf8, const char *start_dir_utf8, const char *name_utf8) {
    if (!g_hwnd) return 0;
    uint64_t token = ++g_dialog_token;
    NkWinEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = NK_EV_DIALOG_CLOSED;
    ev.u1 = (uint32_t)(token & 0xFFFFFFFFULL);
    ev.u2 = (uint32_t)(token >> 32);

    wchar_t file_buf[MAX_PATH];
    memset(file_buf, 0, sizeof file_buf);
    if (name_utf8 && *name_utf8) {
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name_utf8, -1, file_buf, MAX_PATH)) return 0;
    }
    wchar_t title_buf[256];
    title_buf[0] = 0;
    if (title_utf8 && *title_utf8) {
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title_utf8, -1, title_buf, 256)) title_buf[0] = 0;
    }
    wchar_t dir_buf[MAX_PATH];
    dir_buf[0] = 0;
    if (start_dir_utf8 && *start_dir_utf8) {
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, start_dir_utf8, -1, dir_buf, MAX_PATH)) dir_buf[0] = 0;
    }

    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title_buf[0] ? title_buf : NULL;
    ofn.lpstrInitialDir = dir_buf[0] ? dir_buf : NULL;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
        int u8 = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, file_buf, -1, (char *)ev.text, (int)sizeof(ev.text), NULL, NULL);
        if (u8 > 1) ev.u3 = 1;
    }
    q_push(&ev);
    return token;
}
#endif
