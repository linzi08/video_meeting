// =============================================================================
// UI 基础件 —— 实现
// =============================================================================
#include "ui_kit.h"

#include "../util/log.h"

#include <windowsx.h>

#include <cstdlib>

namespace vm::ui {

static const char* TAG = "ui";

UINT DpiOf(HWND hwnd) {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI* PFN_GetDpiForWindow)(HWND);
        auto pGet = (PFN_GetDpiForWindow)GetProcAddress(u32, "GetDpiForWindow");
        if (pGet && hwnd) return pGet(hwnd);
    }
    return 96;
}

int S(HWND hwnd, int dip) { return MulDiv(dip, (int)DpiOf(hwnd), 96); }

// =============================================================================
// 自绘按钮
// =============================================================================
namespace {

struct BtnState {
    BtnStyle style    = BtnStyle::Ghost;
    BtnMode  mode     = BtnMode::Normal;
    std::wstring icon, text;
    bool     slash    = false;
    HFONT    font     = nullptr;
    bool     hover = false, pressed = false, disabled = false, tracking = false;
};

LRESULT CALLBACK BtnWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (BtnState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_CREATE: {
            auto* cs = (CREATESTRUCTW*)lp;
            st = new BtnState();
            st->style = (BtnStyle)(intptr_t)cs->lpCreateParams;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SETFONT:
            if (st) { st->font = (HFONT)wp; InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        case WM_USER + 10: {  // SetContent
            auto* c = (BtnContent*)lp;
            if (st && c) {
                if (c->icon) st->icon = c->icon; else st->icon.clear();
                if (c->text) st->text = c->text; else st->text.clear();
                st->slash = c->slash;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            delete c;
            return 0;
        }
        case WM_USER + 11:  // SetEnabled
            if (st) { st->disabled = !wp; InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        case WM_USER + 12:  // SetMode
            if (st) { st->mode = (BtnMode)wp; InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        case WM_MOUSEMOVE:
            if (st && !st->hover && !st->disabled) {
                st->hover = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                if (!st->tracking) {
                    TRACKMOUSEEVENT tm = {sizeof(tm), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tm);
                    st->tracking = true;
                }
            }
            return 0;
        case WM_MOUSELEAVE:
            if (st) {
                st->hover = false;
                st->pressed = false;
                st->tracking = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (st && !st->disabled) {
                st->pressed = true;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP: {
            if (st) {
                bool wasPressed = st->pressed;
                st->pressed = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
                if (wasPressed && !st->disabled) {
                    RECT rc; GetClientRect(hwnd, &rc);
                    POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                    if (pt.x >= rc.left && pt.x < rc.right && pt.y >= rc.top && pt.y < rc.bottom)
                        SendMessageW(GetParent(hwnd), WM_COMMAND,
                                     MAKELPARAM(GetDlgCtrlID(hwnd), BN_CLICKED), (LPARAM)hwnd);
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (st) st->pressed = false;
            return 0;
        case WM_PAINT: {
            if (!st) break;
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc; GetClientRect(hwnd, &rc);
            int w = rc.right - rc.left, h = rc.bottom - rc.top;
            // 双缓冲（hover 状态切换无闪烁）
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
            HBITMAP old = (HBITMAP)SelectObject(mem, bmp);

            // 背景（按样式/模式/状态）
            COLORREF bg, fg = kTextMain;
            bool primary = st->style == BtnStyle::Primary;
            bool danger  = st->style == BtnStyle::Danger;
            bool red     = st->mode == BtnMode::Red;
            bool blue    = st->mode == BtnMode::Blue;
            if (st->disabled) {
                bg = kBtnBg;
                fg = RGB(0x6E, 0x70, 0x77);
            } else if (danger) {
                bg = st->pressed ? kDangerHi : st->hover ? kDangerHi : kDanger;
            } else if (primary) {
                bg = st->hover || st->pressed ? kAccentHi : kAccent;
            } else if (red) {
                bg = st->hover || st->pressed ? RGB(0x5A, 0x2A, 0x2C) : RGB(0x47, 0x24, 0x26);
                fg = RGB(0xF0, 0x8A, 0x8D);
            } else if (blue) {
                bg = st->hover || st->pressed ? kAccentHi : kAccent;
            } else {
                bg = st->pressed ? RGB(0x24, 0x25, 0x29) : st->hover ? kBtnHover : kBtnBg;
            }
            HBRUSH br = CreateSolidBrush(bg);
            HPEN pen = CreatePen(PS_SOLID, 1, bg);
            HBRUSH oldBr = (HBRUSH)SelectObject(mem, br);
            HPEN   oldPen = (HPEN)SelectObject(mem, pen);
            // 圆角矩形（4DIP）
            UINT dpi = DpiOf(hwnd);
            int rad = MulDiv(4, (int)dpi, 96);
            RoundRect(mem, rc.left, rc.top, rc.right, rc.bottom, rad, rad);
            SelectObject(mem, oldBr);
            SelectObject(mem, oldPen);
            DeleteObject(br);
            DeleteObject(pen);

            // 内容：图标（MDL2）+ 文字（雅黑）
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, fg);
            int iconW = 0, textW = 0, contentH = h;
            HFONT mdl2 = nullptr;
            if (!st->icon.empty()) {
                int ih = MulDiv(16, (int)dpi, 96);
                mdl2 = CreateFontW(-ih, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
            }
            HFONT txtFont = st->font;
            if (!st->text.empty()) {
                if (!txtFont) {
                    int th = MulDiv(14, (int)dpi, 96);
                    txtFont = CreateFontW(-th, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                          ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                          L"Microsoft YaHei UI");
                }
                HFONT oldF = (HFONT)SelectObject(mem, txtFont);
                SIZE sz; GetTextExtentPoint32W(mem, st->text.c_str(), (int)st->text.size(), &sz);
                SelectObject(mem, oldF);
                textW = sz.cx;
            }
            if (mdl2) {
                HDC probe = CreateCompatibleDC(hdc);
                HFONT oldF = (HFONT)SelectObject(probe, mdl2);
                SIZE sz; GetTextExtentPoint32W(probe, st->icon.c_str(), (int)st->icon.size(), &sz);
                SelectObject(probe, oldF);
                DeleteDC(probe);
                iconW = sz.cx;
                contentH = sz.cy;
            }
            int totalW = iconW + (iconW && textW ? MulDiv(6, (int)dpi, 96) : 0) + textW;
            int x = rc.left + (w - totalW) / 2;
            int yMid = (rc.top + rc.bottom) / 2;
            if (mdl2) {
                HFONT oldF = (HFONT)SelectObject(mem, mdl2);
                TextOutW(mem, x, yMid - contentH / 2, st->icon.c_str(), (int)st->icon.size());
                SelectObject(mem, oldF);
                DeleteObject(mdl2);
                if (st->slash) {  // off 态：图标上叠红色斜线
                    HPEN slashPen = CreatePen(PS_SOLID, MulDiv(2, (int)dpi, 96),
                                              RGB(0xE5, 0x48, 0x4D));
                    HPEN oldP = (HPEN)SelectObject(mem, slashPen);
                    int isz = contentH;
                    int ix = x, iy = yMid - isz / 2;
                    MoveToEx(mem, ix + isz / 5, iy + isz * 4 / 5, nullptr);
                    LineTo(mem, ix + isz * 4 / 5, iy + isz / 5);
                    SelectObject(mem, oldP);
                    DeleteObject(slashPen);
                }
                x += iconW + MulDiv(6, (int)dpi, 96);
            }
            if (!st->text.empty()) {
                HFONT oldF = (HFONT)SelectObject(mem, txtFont);
                SIZE sz; GetTextExtentPoint32W(mem, st->text.c_str(), (int)st->text.size(), &sz);
                TextOutW(mem, x, yMid - sz.cy / 2, st->text.c_str(), (int)st->text.size());
                SelectObject(mem, oldF);
            }

            BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            delete st;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

void RegisterButtonClass() {
    static bool done = false;
    if (done) return;
    WNDCLASSW wc = {};
    wc.lpfnWndProc   = BtnWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VMButton";
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    done = true;
}

HWND CreateButton(HWND parent, int id, BtnStyle style, const wchar_t* icon,
                  const wchar_t* text, int x, int y, int w, int h, HFONT font) {
    RegisterButtonClass();
    HWND btn = CreateWindowExW(0, L"VMButton", L"", WS_CHILD | WS_VISIBLE, x, y, w, h, parent,
                               (HMENU)(intptr_t)id, GetModuleHandleW(nullptr),
                               (LPVOID)(intptr_t)style);
    if (!btn) return nullptr;
    if (font) SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
    auto* c = new BtnContent{icon, text, false};
    SendMessageW(btn, WM_USER + 10, 0, (LPARAM)c);
    return btn;
}

void SetButtonContent(HWND btn, const wchar_t* icon, const wchar_t* text, bool slash) {
    if (btn) {
        auto* c = new BtnContent{icon, text, slash};
        SendMessageW(btn, WM_USER + 10, 0, (LPARAM)c);
    }
}

void SetButtonEnabled(HWND btn, bool enabled) {
    if (btn) SendMessageW(btn, WM_USER + 11, (WPARAM)(enabled ? 1 : 0), 0);
}

void SetButtonMode(HWND btn, BtnMode mode) {
    if (btn) SendMessageW(btn, WM_USER + 12, (WPARAM)(intptr_t)mode, 0);
}

// =============================================================================
// Dispatcher（message-only 窗口）
// =============================================================================
namespace {
constexpr UINT WM_APP_DISPATCH = WM_APP + 1;

LRESULT CALLBACK DispatchWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_APP_DISPATCH) {
        auto* fn = (std::function<void()>*)lp;
        if (fn) {
            try {
                (*fn)();
            } catch (const std::exception& e) {
                LOGT(TAG, "派发任务异常: %s", e.what());
            } catch (...) {
                LOGT(TAG, "派发任务未知异常");
            }
            delete fn;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}  // namespace

bool Dispatcher::Start() {
    WNDCLASSW wc = {};
    wc.lpfnWndProc   = DispatchWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VMUiDispatch";
    RegisterClassW(&wc);
    hwnd_ = CreateWindowExW(0, L"VMUiDispatch", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                            GetModuleHandleW(nullptr), nullptr);
    return hwnd_ != nullptr;
}

void Dispatcher::Post(std::function<void()> fn) {
    if (!hwnd_) return;  // 未启动（理论上不发生）
    PostMessageW(hwnd_, WM_APP_DISPATCH, 0, (LPARAM) new std::function<void()>(std::move(fn)));
}

Dispatcher::~Dispatcher() {
    if (hwnd_) DestroyWindow(hwnd_);
}

}  // namespace vm::ui
