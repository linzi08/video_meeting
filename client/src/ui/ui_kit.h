// =============================================================================
// UI 基础件：主题色 / DPI 换算 / 自绘按钮 / 跨线程事件派发
//
// 按钮为纯 Win32 自绘（GDI 双缓冲）：Segoe MDL2 Assets 图标 + 微软雅黑文字，
// 支持 hover/按下/禁用/三态模式（Normal=灰、Blue=共享中、Red=静音/关视频）。
// Dispatcher 为 message-only 窗口：任意线程 Post(fn)，主线程消息循环泵出执行，
// 用于 RoomClient（taskQueue 线程）→ UI 的线程安全回调。
// =============================================================================
#pragma once

#include <windows.h>

#include <functional>
#include <string>

namespace vm::ui {

// —— 主题色（COLORREF = 0x00BBGGRR）——
constexpr COLORREF kBgDark   = RGB(0x16, 0x17, 0x1B);
constexpr COLORREF kPanel    = RGB(0x20, 0x21, 0x26);
constexpr COLORREF kBorder   = RGB(0x33, 0x35, 0x3C);
constexpr COLORREF kAccent   = RGB(0x2E, 0x6B, 0xE6);
constexpr COLORREF kAccentHi = RGB(0x3E, 0x79, 0xF0);
constexpr COLORREF kDanger   = RGB(0xE5, 0x48, 0x4D);
constexpr COLORREF kDangerHi = RGB(0xF2, 0x55, 0x59);
constexpr COLORREF kTextMain = RGB(0xE6, 0xE7, 0xEA);
constexpr COLORREF kTextSub  = RGB(0x8F, 0x93, 0x9C);
constexpr COLORREF kEditBg   = RGB(0x2A, 0x2B, 0x30);
constexpr COLORREF kBtnBg    = RGB(0x2A, 0x2B, 0x30);
constexpr COLORREF kBtnHover = RGB(0x35, 0x37, 0x3E);

UINT DpiOf(HWND hwnd);
int  S(HWND hwnd, int dip);  // DIP → 物理像素

// MDL2 图标码位（Win10 内置图标字体）
constexpr wchar_t kIconMic      = 0xE720;
constexpr wchar_t kIconMute     = 0xE74F;
constexpr wchar_t kIconVideo    = 0xE714;
constexpr wchar_t kIconScreen   = 0xE7F4;
constexpr wchar_t kIconInfo     = 0xE946;

// —— 自绘按钮 ——
enum class BtnStyle { Primary, Danger, Ghost };
enum class BtnMode  { Normal, Blue, Red };  // Ghost 按钮的高亮态

struct BtnContent {
    const wchar_t* icon  = nullptr;  // MDL2 码位字符串（如 L"\xE720"），可空
    const wchar_t* text  = nullptr;  // 可空
    bool           slash = false;    // 图标上叠加红色斜线（视频关闭态）
};

void RegisterButtonClass();
HWND CreateButton(HWND parent, int id, BtnStyle style, const wchar_t* icon,
                  const wchar_t* text, int x, int y, int w, int h, HFONT font);
void SetButtonContent(HWND btn, const wchar_t* icon, const wchar_t* text, bool slash = false);
void SetButtonEnabled(HWND btn, bool enabled);
void SetButtonMode(HWND btn, BtnMode mode);

// —— 跨线程事件派发 ——
class Dispatcher {
public:
    bool Start();
    void Post(std::function<void()> fn);
    ~Dispatcher();

private:
    HWND hwnd_ = nullptr;
};

}  // namespace vm::ui
