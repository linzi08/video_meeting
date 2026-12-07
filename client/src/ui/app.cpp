// =============================================================================
// App —— GUI 主控实现
// =============================================================================
#include "app.h"

#include "../util/log.h"
#include "layout.h"
#include "text_atlas.h"

#include <atomic>
#include <fstream>
#include <random>

#include <windowsx.h>

namespace vm::ui {

static const char* TAG = "app";

// 主窗口自定义消息：--auto-join 入会（WM_COMMAND 无法携带 create 语义，用 WM_APP）
namespace {
constexpr UINT WM_APP_AUTOJOIN = WM_APP + 3;
}

// 控件 ID
enum {
    IDC_ROOM = 101,
    IDC_NAME = 102,
    IDC_URL  = 103,
    IDC_JOIN = 201,
    IDC_JOIN_SHARE = 202,
    IDC_CREATE     = 203,
    IDC_MIC   = 210,
    IDC_CAM   = 211,
    IDC_SHARE = 212,
    IDC_STATS = 213,
    IDC_LEAVE = 214,
    // 共享选择对话框
    IDC_PICK_LIST   = 301,
    IDC_PICK_OK     = 302,
    IDC_PICK_CANCEL = 303,
};

// =============================================================================
// 小工具
// =============================================================================
std::wstring App::GetEditText(HWND edit) {
    if (!edit) return L"";
    int n = GetWindowTextLengthW(edit);
    std::wstring s((size_t)n + 1, L'\0');
    if (n > 0) GetWindowTextW(edit, &s[0], n + 1);
    s.resize(n);
    return s;
}

std::string App::WideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

using nlohmann::json;

// 房间号输入框回车 = 加入
namespace {
WNDPROC g_roomEditProc = nullptr;
LRESULT CALLBACK RoomEditProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_KEYDOWN && wp == VK_RETURN) {
        SendMessageW(GetParent(h), WM_COMMAND, MAKELPARAM(IDC_JOIN, BN_CLICKED), (LPARAM)h);
        return 0;
    }
    return CallWindowProcW(g_roomEditProc, h, m, wp, lp);
}
}  // namespace

// =============================================================================
// 窗口过程
// =============================================================================
LRESULT CALLBACK App::MainWndProcStatic(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_CREATE) {
        auto* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    auto* app = (App*)GetWindowLongPtrW(h, GWLP_USERDATA);
    return app ? app->OnMain(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
}

LRESULT CALLBACK App::HostWndProcStatic(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_CREATE) {
        auto* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    auto* app = (App*)GetWindowLongPtrW(h, GWLP_USERDATA);
    return app ? app->OnHost(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
}

LRESULT CALLBACK App::ToolbarWndProcStatic(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_CREATE) {
        auto* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    auto* app = (App*)GetWindowLongPtrW(h, GWLP_USERDATA);
    return app ? app->OnToolbar(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
}

LRESULT App::OnMain(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;  // WM_PAINT 全量自绘（防闪烁）

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(kBgDark);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            if (page_ == Page::Lobby) PaintLobby(dc, rc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_SIZE: {
            if (page_ == Page::Lobby) {
                LayoutLobby();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                LayoutMeeting();
            }
            return 0;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)lp;
            UINT dpi  = DpiOf(hwnd);
            mmi->ptMinTrackSize = {MulDiv(800, (int)dpi, 96), MulDiv(560, (int)dpi, 96)};
            return 0;
        }

        // 深色 EDIT 控件
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)wp;
            SetTextColor(dc, kTextMain);
            SetBkColor(dc, kEditBg);
            static HBRUSH editBrush = CreateSolidBrush(kEditBg);
            return (LRESULT)editBrush;
        }

        case WM_TIMER:
            if (page_ == Page::Meeting) {
                if (!activePeer_.empty() && GetTickCount64() - activeTick_ > 2500) {
                    activePeer_.clear();
                    RebuildTiles();
                }
                InvalidateRect(toolbar_, nullptr, FALSE);  // 时长每秒刷新
            }
            return 0;

        case WM_COMMAND:
            OnCommand(LOWORD(wp));
            return 0;

        case WM_APP_AUTOJOIN:  // --auto-join（WM_COMMAND 无法携带 create 语义）
            StartJoin(launch_.base.screenShare, launch_.createJoin);
            return 0;

        case WM_CLOSE: {
            quitting_ = true;
            ShowWindow(hwnd, SW_HIDE);  // 立即给"已关闭"的反馈；进程随后退出
            if (rc_ && !leaving_) {
                BeginLeave();  // 完成后 OnLeaveDone 负责退出（Stop 有 12s 看护兜底）
            } else if (!rc_ && !leaving_) {
                KillTimer(hwnd, 1);
                PostQuitMessage(0);
            }
            // leaving_ 进行中：看护线程保证进程最终退出
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// 大厅页静态文字（与 LayoutLobby 的坐标约定一致）
void App::PaintLobby(HDC dc, const RECT& rc) {
    UINT dpi = DpiOf(main_);
    auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
    int  cx  = (rc.right - S(300)) / 2;

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, kTextMain);
    HFONT oldF = (HFONT)SelectObject(dc, fTitle_);
    RECT  tr{cx, S(56), cx + S(300), S(56) + S(40)};
    DrawTextW(dc, L"video_meeting", -1, &tr, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    SelectObject(dc, fSub_);
    SetTextColor(dc, kTextSub);
    RECT st{cx, S(102), cx + S(300), S(102) + S(24)};
    DrawTextW(dc, L"输入房间号加入会议，或创建房间", -1, &st,
              DT_CENTER | DT_SINGLELINE | DT_VCENTER);

    SetTextColor(dc, kTextSub);
    SelectObject(dc, fSmall_);
    RECT l1{cx, S(148), cx + S(300), S(148) + S(20)};
    DrawTextW(dc, L"房间号", -1, &l1, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT l2{cx, S(212), cx + S(300), S(212) + S(20)};
    DrawTextW(dc, L"您的名称", -1, &l2, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT l3{cx, rc.bottom - S(100), cx + S(300), rc.bottom - S(100) + S(20)};
    DrawTextW(dc, L"服务器", -1, &l3, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    if (!errText_.empty()) {
        SelectObject(dc, fUi_);
        SetTextColor(dc, kDanger);
        RECT er{cx, S(434), cx + S(300), S(434) + S(40)};
        DrawTextW(dc, errText_.c_str(), -1, &er, DT_LEFT | DT_WORDBREAK);
    }
    SelectObject(dc, oldF);
}

LRESULT App::OnHost(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: {
            HDC dc = (HDC)wp;
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(kBgDark);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);  // 画面由渲染线程绘制，这里仅校验无效区
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            UINT dpi  = DpiOf(hwnd);
            sidebarScroll_ -= (delta / WHEEL_DELTA) * MulDiv(120, (int)dpi, 96);
            RebuildTiles();
            return 0;
        }
        case WM_LBUTTONDOWN:
            SetFocus(hwnd);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

LRESULT App::OnToolbar(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC  dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(kPanel);
            FillRect(dc, &rc, br);
            DeleteObject(br);

            // 状态文字：房间号 · 时长（画在共享按钮与统计按钮之间）
            UINT dpi = DpiOf(hwnd);
            auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
            RECT src;
            GetClientRect(btnShareT_, &src);
            MapWindowPoints(btnShareT_, hwnd, (POINT*)&src, 2);
            int left = src.right + S(16);
            RECT strc;
            GetClientRect(btnStats_, &strc);
            MapWindowPoints(btnStats_, hwnd, (POINT*)&strc, 2);
            int right = strc.left - S(16);
            if (right > left) {
                wchar_t buf[96] = L"";
                if (joinTick_ > 0) {
                    ULONGLONG sec = (GetTickCount64() - joinTick_) / 1000;
                    _snwprintf(buf, 95, L"房间 %s  ·  %02lld:%02lld:%02lld", roomTitle_.c_str(),
                               (long long)(sec / 3600), (long long)(sec / 60 % 60),
                               (long long)(sec % 60));
                } else {
                    _snwprintf(buf, 95, L"房间 %s", roomTitle_.c_str());
                }
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, kTextSub);
                SelectObject(dc, fSmall_);
                RECT tr{left, (rc.top + rc.bottom - S(22)) / 2, right,
                        (rc.top + rc.bottom + S(22)) / 2};
                DrawTextW(dc, buf, -1, &tr, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_COMMAND:
            OnCommand(LOWORD(wp));
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// =============================================================================
// 主流程
// =============================================================================
int App::Run(const LaunchOpts& opts) {
    launch_ = opts;
    LoadConfig();
    RegisterButtonClass();
    if (!dispatcher_.Start())
        LOGT(TAG, "Dispatcher 启动失败（RoomClient 回调将无法更新 UI）");

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSW wc = {};
    wc.lpfnWndProc   = App::MainWndProcStatic;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"VMMainWnd";
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    WNDCLASSW wh = wc;
    wh.lpfnWndProc   = App::HostWndProcStatic;
    wh.lpszClassName = L"VMHostWnd";
    RegisterClassW(&wh);
    WNDCLASSW wt = wc;
    wt.lpfnWndProc   = App::ToolbarWndProcStatic;
    wt.lpszClassName = L"VMToolbarWnd";
    RegisterClassW(&wt);
    WNDCLASSW wpp = wc;
    wpp.lpfnWndProc   = App::PickerWndProcStatic;
    wpp.lpszClassName = L"VMSharePicker";
    RegisterClassW(&wpp);

    // 窗口初始尺寸按系统 DPI 缩放
    UINT dpi = 96;
    {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        typedef UINT(WINAPI* PFN_GetDpiForSystem)();
        auto pGet = (PFN_GetDpiForSystem)GetProcAddress(u32, "GetDpiForSystem");
        if (pGet) dpi = pGet();
    }
    int W = MulDiv(1000, (int)dpi, 96), H = MulDiv(640, (int)dpi, 96);
    RECT wr = {0, 0, W, H};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    int ww = wr.right - wr.left, whh = wr.bottom - wr.top;
    int x  = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    int y  = (GetSystemMetrics(SM_CYSCREEN) - whh) / 3;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    main_ = CreateWindowExW(0, L"VMMainWnd", L"video_meeting", WS_OVERLAPPEDWINDOW, x, y, ww, whh,
                            nullptr, nullptr, hInst, this);
    if (!main_) {
        LOGT(TAG, "主窗口创建失败");
        return 1;
    }
    CreateFonts();
    CreateLobbyControls();
    SetTimer(main_, 1, 1000, nullptr);
    ShowWindow(main_, SW_SHOW);

    LOGT(TAG, "GUI 已启动 (url=%s room=%s name=%s)", launch_.base.url.c_str(),
         launch_.base.roomId.c_str(), launch_.base.displayName.c_str());
    if (launch_.autoJoin) {
        LOGT(TAG, "--auto-join：跳过大厅直接入会 (share=%d create=%d)",
             (int)launch_.base.screenShare, (int)launch_.createJoin);
        PostMessageW(main_, WM_APP_AUTOJOIN, 0, 0);
    }

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (stopThread_.joinable()) stopThread_.join();
    LOGT(TAG, "GUI 已退出");
    return (int)m.wParam;
}

// =============================================================================
// 共享选择对话框（模态：整屏 / 各应用窗口，标题列表；WGC 采集由采集层处理）
// =============================================================================
LRESULT CALLBACK App::PickerWndProcStatic(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_CREATE) {
        auto* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    auto* app = (App*)GetWindowLongPtrW(h, GWLP_USERDATA);
    return app ? app->OnPicker(h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
}

LRESULT App::OnPicker(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: {
            HDC  dc = (HDC)wp;
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(kBgDark);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            return 1;
        }
        case WM_CTLCOLORLISTBOX: {
            HDC dc = (HDC)wp;
            SetTextColor(dc, kTextMain);
            SetBkColor(dc, kEditBg);
            static HBRUSH br = CreateSolidBrush(kEditBg);
            return (LRESULT)br;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC  dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(kBgDark);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            UINT dpi = DpiOf(hwnd);
            auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, kTextMain);
            SelectObject(dc, fUi_);
            RECT tr{S(20), S(18), S(400), S(18) + S(24)};
            DrawTextW(dc, L"选择要共享的内容（整个屏幕或某个窗口）", -1, &tr,
                      DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp), code = HIWORD(wp);
            if ((id == IDC_PICK_LIST && code == LBN_DBLCLK) || id == IDC_PICK_OK)
                AcceptSharePick();
            else if (id == IDC_PICK_CANCEL)
                pickerDone_ = true;
            return 0;
        }
        case WM_CLOSE:
            pickerDone_ = true;
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void App::AcceptSharePick() {
    int sel = (int)SendMessageW(pickerList_, LB_GETCURSEL, 0, 0);
    if (sel >= 0 && sel < (int)pickerTargets_.size() && rc_ && !leaving_) {
        LOGT(TAG, "共享目标: %s", pickerTargets_[sel].title.c_str());
        rc_->StartScreenShare(pickerTargets_[sel].target);
    }
    pickerDone_ = true;
}

void App::ShowSharePicker() {
    if (picker_ || !rc_ || leaving_) return;

    pickerTargets_ = media::EnumerateShareTargets();

    UINT dpi = DpiOf(main_);
    auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
    RECT mr;
    GetWindowRect(main_, &mr);
    int cw = S(420), ch = S(540);
    int x  = mr.left + ((mr.right - mr.left) - cw) / 2;
    int y  = mr.top + ((mr.bottom - mr.top) - ch) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    pickerDone_ = false;
    picker_     = CreateWindowExW(WS_EX_DLGMODALFRAME, L"VMSharePicker", L"共享屏幕",
                              WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, x, y, cw, ch, main_,
                              nullptr, GetModuleHandleW(nullptr), this);
    if (!picker_) return;

    pickerList_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT,
        S(20), S(56), cw - S(40), ch - S(56) - S(76), picker_,
        (HMENU)(intptr_t)IDC_PICK_LIST, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(pickerList_, WM_SETFONT, (WPARAM)fUi_, TRUE);
    SendMessageW(pickerList_, LB_SETITEMHEIGHT, 0, MAKELPARAM(S(26), 0));
    for (size_t i = 0; i < pickerTargets_.size(); ++i) {
        std::wstring w = TextAtlas::Utf8ToWide(pickerTargets_[i].title);
        int idx = (int)SendMessageW(pickerList_, LB_ADDSTRING, 0, (LPARAM)w.c_str());
        SendMessageW(pickerList_, LB_SETITEMDATA, (WPARAM)idx, (LPARAM)i);
    }
    pickerOk_     = CreateButton(picker_, IDC_PICK_OK, BtnStyle::Primary, nullptr, L"开始共享",
                                 S(280), ch - S(62), S(120), S(38), fBtn_);
    pickerCancel_ = CreateButton(picker_, IDC_PICK_CANCEL, BtnStyle::Ghost, nullptr, L"取消",
                                 S(20), ch - S(62), S(120), S(38), fBtn_);
    SendMessageW(pickerList_, LB_SETCURSEL, 0, 0);  // 默认选整屏

    ShowWindow(picker_, SW_SHOW);
    EnableWindow(main_, FALSE);

    // 局部模态消息循环（WM_QUIT 转交外层；关闭即退出循环）
    MSG m;
    bool outerQuit = false;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (m.message == WM_QUIT) {
            outerQuit = true;
            break;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
        if (pickerDone_) break;
    }
    EnableWindow(main_, TRUE);
    if (picker_) {
        DestroyWindow(picker_);
        picker_ = pickerList_ = pickerOk_ = pickerCancel_ = nullptr;
    }
    pickerTargets_.clear();
    if (outerQuit) {
        quitting_ = true;
        PostQuitMessage(0);
    } else {
        SetForegroundWindow(main_);
    }
}

// =============================================================================
// 命令
// =============================================================================
void App::OnCommand(int id) {
    switch (id) {
        case IDC_JOIN:       StartJoin(false, false); break;
        case IDC_JOIN_SHARE: StartJoin(true, false); break;
        case IDC_CREATE:     CreateRoom(); break;
        case IDC_MIC:        if (rc_ && !leaving_) rc_->ToggleMic(); break;
        case IDC_CAM:        if (rc_ && !leaving_) rc_->ToggleCamera(); break;
        case IDC_SHARE:
            if (!rc_ || leaving_) break;
            if (sharing_)
                rc_->ToggleScreenShare();     // 共享中 → 停止
            else
                ShowSharePicker();            // 未共享 → 弹选择框（整屏/窗口）
            break;
        case IDC_STATS:      if (rc_ && !leaving_) rc_->PrintStats(); break;
        case IDC_LEAVE:      BeginLeave(); break;
        default: break;
    }
}

// =============================================================================
// 页面与控件
// =============================================================================
void App::CreateFonts() {
    UINT dpi = DpiOf(main_);
    auto mk  = [&](int h, int weight) {
        return CreateFontW(-MulDiv(h, (int)dpi, 96), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH, L"Microsoft YaHei UI");
    };
    fTitle_ = mk(26, FW_SEMIBOLD);
    fUi_    = mk(14, FW_NORMAL);
    fSub_   = mk(12, FW_NORMAL);
    fBtn_   = mk(14, FW_NORMAL);
    fSmall_ = mk(13, FW_NORMAL);
}

void App::CreateLobbyControls() {
    auto mkEdit = [&](int id) {
        return CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0,
                               main_, (HMENU)(intptr_t)id, GetModuleHandleW(nullptr), nullptr);
    };
    editRoom_ = mkEdit(IDC_ROOM);
    editName_ = mkEdit(IDC_NAME);
    editUrl_  = mkEdit(IDC_URL);
    for (HWND e : {editRoom_, editName_, editUrl_})
        SendMessageW(e, WM_SETFONT, (WPARAM)fUi_, TRUE);

    // 预填：命令行显式参数 > 配置文件 > 默认值
    RoomClient::Options& b = launch_.base;
    auto pick = [](bool has, const std::string& cli, const std::string& cfg,
                   const std::string& def) {
        if (has && !cli.empty()) return cli;
        if (!cfg.empty()) return cfg;
        return def;
    };
    SetWindowTextW(editRoom_,
                   TextAtlas::Utf8ToWide(pick(launch_.hasRoom, b.roomId, cfgRoom_, "demo")).c_str());
    SetWindowTextW(editName_,
                   TextAtlas::Utf8ToWide(pick(launch_.hasName, b.displayName, cfgName_, "native"))
                       .c_str());
    SetWindowTextW(editUrl_,
                   TextAtlas::Utf8ToWide(pick(launch_.hasUrl, b.url, cfgUrl_,
                                              "wss://127.0.0.1:4443"))
                       .c_str());

    // 房间号回车 = 加入
    g_roomEditProc = (WNDPROC)SetWindowLongPtrW(editRoom_, GWLP_WNDPROC, (LONG_PTR)RoomEditProc);

    btnJoin_   = CreateButton(main_, IDC_JOIN, BtnStyle::Primary, nullptr, L"加入会议", 0, 0, 0, 0,
                              fBtn_);
    btnShare_  = CreateButton(main_, IDC_JOIN_SHARE, BtnStyle::Ghost, L"\uE7F4", L"共享屏幕入会",
                              0, 0, 0, 0, fBtn_);
    btnCreate_ = CreateButton(main_, IDC_CREATE, BtnStyle::Ghost, L"\uE710", L"创建房间", 0, 0, 0,
                              0, fBtn_);
    LayoutLobby();
}

void App::CreateMeetingControls() {
    if (meetingCtrlsMade_) return;
    meetingCtrlsMade_ = true;

    host_ = CreateWindowExW(0, L"VMHostWnd", L"", WS_CHILD, 0, 0, 1, 1, main_, nullptr,
                            GetModuleHandleW(nullptr), this);
    toolbar_ = CreateWindowExW(0, L"VMToolbarWnd", L"", WS_CHILD, 0, 0, 1, 1, main_, nullptr,
                               GetModuleHandleW(nullptr), this);

    btnMic_    = CreateButton(toolbar_, IDC_MIC, BtnStyle::Ghost, L"\uE720", L"静音", 0, 0, 0, 0, fBtn_);
    btnCam_    = CreateButton(toolbar_, IDC_CAM, BtnStyle::Ghost, L"\uE714", L"关闭视频", 0, 0, 0, 0, fBtn_);
    btnShareT_ = CreateButton(toolbar_, IDC_SHARE, BtnStyle::Ghost, L"\uE7F4", L"共享屏幕", 0, 0, 0, 0, fBtn_);
    btnStats_  = CreateButton(toolbar_, IDC_STATS, BtnStyle::Ghost, L"\uE946", nullptr, 0, 0, 0, 0, fBtn_);
    btnLeave_  = CreateButton(toolbar_, IDC_LEAVE, BtnStyle::Danger, nullptr, L"离开会议", 0, 0, 0, 0, fBtn_);
}

void App::LayoutLobby() {
    RECT rc;
    GetClientRect(main_, &rc);
    UINT dpi = DpiOf(main_);
    auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
    int  cx  = ((int)rc.right - S(300)) / 2;
    int  h   = (int)rc.bottom;

    MoveWindow(editRoom_, cx, S(172), S(300), S(36), TRUE);
    MoveWindow(editName_, cx, S(236), S(300), S(36), TRUE);
    MoveWindow(btnJoin_, cx, S(288), S(300), S(40), TRUE);
    MoveWindow(btnShare_, cx, S(336), S(300), S(40), TRUE);
    MoveWindow(btnCreate_, cx, S(384), S(300), S(40), TRUE);
    MoveWindow(editUrl_, cx, h - S(78), S(300), S(30), TRUE);
}

void App::LayoutMeeting() {
    if (!host_) return;
    RECT rc;
    GetClientRect(main_, &rc);
    UINT dpi = DpiOf(main_);
    auto S   = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
    int  tbH = S(60);
    MoveWindow(host_, 0, 0, rc.right, rc.bottom - tbH, TRUE);
    MoveWindow(toolbar_, 0, rc.bottom - tbH, rc.right, tbH, TRUE);

    // 工具栏按钮排布
    RECT trc;
    GetClientRect(toolbar_, &trc);
    int bh = S(38), by = ((int)trc.bottom - bh) / 2;
    int x  = S(12);
    MoveWindow(btnMic_, x, by, S(104), bh, TRUE); x += S(104) + S(8);
    MoveWindow(btnCam_, x, by, S(110), bh, TRUE); x += S(110) + S(8);
    MoveWindow(btnShareT_, x, by, S(112), bh, TRUE);
    int right = (int)trc.right;
    MoveWindow(btnLeave_, right - S(12) - S(104), by, S(104), bh, TRUE);
    MoveWindow(btnStats_, right - S(12) - S(104) - S(8) - S(44), by, S(44), bh, TRUE);

    RebuildTiles();
}

void App::ShowLobby() {
    page_ = Page::Lobby;
    ShowWindow(host_, SW_HIDE);
    ShowWindow(toolbar_, SW_HIDE);
    ShowWindow(editRoom_, SW_SHOW);
    ShowWindow(editName_, SW_SHOW);
    ShowWindow(editUrl_, SW_SHOW);
    ShowWindow(btnJoin_, SW_SHOW);
    ShowWindow(btnShare_, SW_SHOW);
    ShowWindow(btnCreate_, SW_SHOW);
    LayoutLobby();
    SetWindowTextW(main_, L"video_meeting");
    UpdateLobbyButtons();
    InvalidateRect(main_, nullptr, TRUE);
}

void App::ShowMeeting() {
    page_ = Page::Meeting;
    for (HWND c : {editRoom_, editName_, editUrl_, btnJoin_, btnShare_, btnCreate_})
        ShowWindow(c, SW_HIDE);
    CreateMeetingControls();
    LayoutMeeting();
    ShowWindow(host_, SW_SHOW);
    ShowWindow(toolbar_, SW_SHOW);
    render::RendererManager::Instance().AttachHost(host_);  // 每次入会重建交换链
    SetWindowTextW(main_, (L"video_meeting — " + roomTitle_).c_str());
    UpdateToolbarButtons();
    InvalidateRect(main_, nullptr, TRUE);
}

void App::UpdateLobbyButtons() {
    if (joining_) {
        SetButtonContent(btnJoin_, nullptr, L"连接中…");
        SetButtonEnabled(btnJoin_, false);
        SetButtonContent(btnShare_, L"\uE7F4", L"连接中…");
        SetButtonEnabled(btnShare_, false);
        SetButtonContent(btnCreate_, L"\uE710", L"连接中…");
        SetButtonEnabled(btnCreate_, false);
    } else {
        SetButtonContent(btnJoin_, nullptr, L"加入会议");
        SetButtonEnabled(btnJoin_, true);
        SetButtonContent(btnShare_, L"\uE7F4", L"共享屏幕入会");
        SetButtonEnabled(btnShare_, true);
        SetButtonContent(btnCreate_, L"\uE710", L"创建房间");
        SetButtonEnabled(btnCreate_, true);
    }
    InvalidateRect(main_, nullptr, TRUE);
}

void App::UpdateToolbarButtons() {
    if (!meetingCtrlsMade_) return;
    if (leaving_) return;  // 离开流程保持"离开中…+全灰"（拆除中的媒体状态回调不改按钮）
    if (micMuted_) {
        SetButtonContent(btnMic_, L"\uE74F", L"解除静音");
        SetButtonMode(btnMic_, BtnMode::Red);
    } else {
        SetButtonContent(btnMic_, L"\uE720", L"静音");
        SetButtonMode(btnMic_, BtnMode::Normal);
    }
    if (camOff_) {
        SetButtonContent(btnCam_, L"\uE714", L"开启视频", true);
        SetButtonMode(btnCam_, BtnMode::Red);
    } else {
        SetButtonContent(btnCam_, L"\uE714", L"关闭视频");
        SetButtonMode(btnCam_, BtnMode::Normal);
    }
    if (sharing_) {
        SetButtonContent(btnShareT_, L"\uE7F4", L"停止共享");
        SetButtonMode(btnShareT_, BtnMode::Blue);
    } else {
        SetButtonContent(btnShareT_, L"\uE7F4", L"共享屏幕");
        SetButtonMode(btnShareT_, BtnMode::Normal);
    }
    // 恢复启用态与文案（离开流程会禁用全部按钮并改"离开中…"；
    // 重新入会必须复位，否则按钮一直灰色——2026-11-14 用户反馈）
    SetButtonContent(btnLeave_, nullptr, L"离开会议");
    for (HWND b : {btnMic_, btnCam_, btnShareT_, btnStats_, btnLeave_})
        SetButtonEnabled(b, true);
}

// =============================================================================
// 会话
// =============================================================================
void App::StartJoin(bool share, bool create) {
    if (joining_ || leaving_ || rc_) return;
    std::string room = Trim(WideToUtf8(GetEditText(editRoom_)));
    std::string name = Trim(WideToUtf8(GetEditText(editName_)));
    std::string url  = Trim(WideToUtf8(GetEditText(editUrl_)));
    if (room.empty()) {
        errText_ = L"请输入房间号";
        InvalidateRect(main_, nullptr, FALSE);
        return;
    }

    RoomClient::Options o = launch_.base;
    if (!url.empty()) o.url = url;
    o.roomId      = room;
    o.displayName = name.empty() ? "native" : name;
    o.screenShare = share;

    cfgUrl_ = url.empty() ? o.url : url;
    cfgRoom_ = room;
    cfgName_ = o.displayName;
    SaveConfig();

    joining_     = true;
    createMode_  = create;
    roomTitle_   = TextAtlas::Utf8ToWide(room);
    hasLocalCam_ = false;
    UpdateLobbyButtons();

    rc_ = new RoomClient(o);
    SetupUiCallbacks();
    rc_->Start();
    LOGT(TAG, "发起入会 (room=%s share=%d)", room.c_str(), (int)share);
}

// 创建房间 = 生成随机 9 位数字房间号填入输入框后直接入会
// （mediasoup-demo 房间在首个成员加入时隐式创建，服务端零改动）
void App::CreateRoom() {
    static std::mt19937_64 rng(std::random_device{}());
    long long roomNum = 100000000LL + (long long)(rng() % 900000000LL);
    SetWindowTextW(editRoom_, std::to_wstring(roomNum).c_str());
    LOGT(TAG, "创建房间: %lld", roomNum);
    StartJoin(false, true);
}

void App::BeginLeave() {
    if (!rc_ || leaving_) return;
    leaving_ = true;
    for (HWND b : {btnMic_, btnCam_, btnShareT_, btnStats_, btnLeave_})
        SetButtonEnabled(b, false);
    SetButtonContent(btnLeave_, nullptr, L"离开中…");
    LOGT(TAG, "离开会议（后台线程执行 Stop，12s 看护）");
    auto* rcx = rc_;
    stopThread_ = std::thread([this, rcx]() {
        // 看护：Stop() 若 12s 未返回（任意环节卡死），强制结束进程——
        // 用户已明确要求离开/关闭，绝不允许把 UI 困在"离开中…"（2026-11-14 教训）
        std::atomic<bool> stopped{false};
        std::thread guard([&]() {
            for (int i = 0; i < 120 && !stopped.load(); ++i) Sleep(100);
            if (!stopped.load()) {
                LOGT(TAG, "!!! Stop() 12s 未返回 → 强制退出进程");
                ExitProcess(0);
            }
        });
        rcx->Stop();
        stopped.store(true);
        delete rcx;
        guard.join();
        dispatcher_.Post([this]() { OnLeaveDone(); });
    });
}

void App::OnLeaveDone() {
    if (stopThread_.joinable()) stopThread_.join();
    rc_ = nullptr;
    leaving_ = false;

    auto& R = render::RendererManager::Instance();
    R.SetTiles({});
    R.SetBanner("");
    R.DetachHost();

    localCam_.reset();
    localScreen_.reset();
    remote_.clear();
    peers_.clear();
    hasLocalCam_ = false;
    micMuted_ = camOff_ = sharing_ = false;
    mainShareKey_.clear();
    activePeer_.clear();
    sidebarScroll_ = 0;
    joinTick_ = 0;

    // --auto-join 房间校验失败 → 弹窗提示后退出进程
    if (exitAfterFail_) {
        exitAfterFail_ = false;
        std::string msg = WideToUtf8(errText_);
        LOGT(TAG, "%s", msg.c_str());
        MessageBoxA(nullptr, msg.c_str(), "video_meeting", MB_ICONERROR | MB_TOPMOST);
        KillTimer(main_, 1);
        PostQuitMessage(0);
        return;
    }

    if (!failed_) errText_.clear();
    failed_ = false;
    ShowLobby();
    LOGT(TAG, "已回到大厅");
    if (quitting_) {
        KillTimer(main_, 1);
        PostQuitMessage(0);
    }
}

void App::HandleState(const std::string& state, const std::string& detail) {
    if (state == "Connecting") {
        UpdateLobbyButtons();  // joining_ 已置位 → 显示"连接中…"
    } else if (state == "Joined") {
        joining_ = false;
        // —— 房间校验（依据 join 应答的 peers 判定；空房间在 demo 服务端自动关闭）——
        // 创建模式要求房间"不存在"，加入模式要求"存在"，否则报错回大厅/退出
        bool fail = createMode_ ? roomExisted_ : !roomExisted_;
        if (fail) {
            std::string room = WideToUtf8(roomTitle_);
            if (createMode_)
                errText_ = TextAtlas::Utf8ToWide(
                    "创建失败：房间 " + room + " 已存在，请换一个房间号");
            else
                errText_ = TextAtlas::Utf8ToWide(
                    "没有该房间：房间 " + room + " 不存在，请检查房间号或点\"创建房间\"");
            failed_ = true;
            LOGT(TAG, "房间校验失败 (mode=%s existed=%d room=%s)",
                 createMode_ ? "create" : "join", (int)roomExisted_, room.c_str());
            if (launch_.autoJoin) {
                exitAfterFail_ = true;
                BeginLeave();  // OnLeaveDone → 弹窗提示 → 退出进程
            } else {
                BeginLeave();  // 回大厅显示 errText_
            }
            return;
        }
        joinTick_ = GetTickCount64();
        ShowMeeting();
    } else if (state == "Reconnecting") {
        std::string msg = "连接断开，正在重连（" + detail + "）";
        render::RendererManager::Instance().SetBanner(msg);
        LOGT(TAG, "%s", msg.c_str());
    } else if (state == "Failed") {
        render::RendererManager::Instance().SetBanner("");
        errText_ = TextAtlas::Utf8ToWide("连接失败：" + detail);
        failed_  = true;
        LOGT(TAG, "连接失败: %s", detail.c_str());
        if (rc_ && !leaving_) {
            BeginLeave();  // 完成后回大厅显示 errText_
        } else if (!rc_ && !leaving_) {
            ShowLobby();
        }
    }
}

void App::HandleMediaState(bool micMuted, bool camOff, bool screenSharing) {
    micMuted_ = micMuted;
    camOff_   = camOff;
    sharing_  = screenSharing;
    if (!screenSharing && localScreen_) localScreen_.reset();
    if (!screenSharing && mainShareKey_ == "local") PickFallbackShare();
    UpdateToolbarButtons();
    RebuildTiles();
}

void App::PickFallbackShare() {
    mainShareKey_.clear();
    if (localScreen_) {
        mainShareKey_ = "local";
        return;
    }
    for (auto& e : remote_)
        if (e.source == "screen" && e.handle) mainShareKey_ = e.consumerId;  // 取最后一路
}

// =============================================================================
// RoomClient → UI 桥接（taskQueue 线程 → Dispatcher → 主线程）
// =============================================================================
void App::SetupUiCallbacks() {
    RoomClient::UiCallbacks cb;
    cb.onStateChange = [this](const std::string& s, const std::string& d) {
        dispatcher_.Post([this, s, d] { HandleState(s, d); });
    };
    cb.onLocalCam = [this](std::shared_ptr<render::VideoStream> h, const std::string& name) {
        dispatcher_.Post([this, h, name] {
            (void)name;
            localCam_    = h;
            hasLocalCam_ = true;
            RebuildTiles();
        });
    };
    cb.onLocalScreen = [this](std::shared_ptr<render::VideoStream> h) {
        dispatcher_.Post([this, h] {
            localScreen_  = h;
            sharing_      = true;
            mainShareKey_ = "local";
            UpdateToolbarButtons();
            RebuildTiles();
        });
    };
    cb.onRemoteStream = [this](const std::string& cid, const std::string& pid,
                               const std::string& name, const std::string& source,
                               std::shared_ptr<render::VideoStream> h) {
        dispatcher_.Post([this, cid, pid, name, source, h] {
            UiStreamEntry e;
            e.consumerId = cid;
            e.peerId     = pid;
            e.name       = name.empty() ? pid : name;
            e.source     = source;
            e.handle     = h;
            remote_.push_back(std::move(e));
            if (source == "screen") mainShareKey_ = cid;  // 最新共享占主区
            RebuildTiles();
        });
    };
    cb.onStreamGone = [this](const std::string& cid) {
        dispatcher_.Post([this, cid] {
            remote_.erase(std::remove_if(remote_.begin(), remote_.end(),
                                         [&](const UiStreamEntry& e) {
                                             return e.consumerId == cid;
                                         }),
                          remote_.end());
            if (mainShareKey_ == cid) PickFallbackShare();
            RebuildTiles();
        });
    };
    cb.onStreamPaused = [this](const std::string& cid, bool paused) {
        dispatcher_.Post([this, cid, paused] {
            for (auto& e : remote_)
                if (e.consumerId == cid) e.paused = paused;
            RebuildTiles();
        });
    };
    cb.onPeers = [this](std::vector<RoomClient::UiPeer> peers) {
        dispatcher_.Post([this, p = std::move(peers)]() mutable {
            peers_ = std::move(p);
            RebuildTiles();
        });
    };
    cb.onMediaState = [this](bool mic, bool cam, bool screen) {
        dispatcher_.Post([this, mic, cam, screen] { HandleMediaState(mic, cam, screen); });
    };
    cb.onActiveSpeaker = [this](const std::string& peerId) {
        dispatcher_.Post([this, peerId] {
            activePeer_ = (rc_ && peerId == rc_->GetPeerId()) ? "self" : peerId;
            activeTick_ = GetTickCount64();
            RebuildTiles();
        });
    };
    cb.onJoinResult = [this](bool roomExisted, size_t memberCount) {
        dispatcher_.Post([this, roomExisted, memberCount] {
            roomExisted_ = roomExisted;
            LOGT(TAG, "join 应答: 房间%s, 成员 %zu 人（含本端）",
                 roomExisted ? "已存在" : "为本次新建", memberCount);
        });
    };
    rc_->SetUiCallbacks(std::move(cb));
}

// =============================================================================
// tile 组装 → 渲染器
// =============================================================================
void App::RebuildTiles() {
    if (page_ != Page::Meeting || !host_) return;
    RECT rc;
    GetClientRect(host_, &rc);
    int  W   = (int)(rc.right - rc.left);
    int  H   = (int)(rc.bottom - rc.top);
    UINT dpi = DpiOf(host_);

    auto speakingOf = [&](const std::string& peerId) {
        return !activePeer_.empty() && activePeer_ == peerId &&
               GetTickCount64() - activeTick_ < 2500;
    };

    // —— 边栏候选：本端 + 远端摄像头 + 占位成员 ——
    std::vector<TileSpec> side;
    {
        TileSpec self;
        self.label    = "我";
        self.muted    = micMuted_;
        self.speaking = speakingOf("self");
        self.kind     = TileSpec::Kind::Video;
        if (hasLocalCam_ && localCam_) {
            self.stream   = localCam_->Inner();
            self.videoOff = camOff_;
        } else {
            self.videoOff = true;  // 未发布摄像头（--no-video）→ 占位
        }
        side.push_back(std::move(self));
    }
    std::string selfPeerId = rc_ ? rc_->GetPeerId() : "";
    for (auto& e : remote_) {
        if (e.source != "webcam" || !e.handle) continue;
        TileSpec t;
        t.kind    = TileSpec::Kind::Video;
        t.stream  = e.handle->Inner();
        t.label   = e.name;
        t.paused  = e.paused;
        t.speaking = speakingOf(e.peerId);
        side.push_back(std::move(t));
    }
    // 没有摄像头流的成员 → 占位格（音频也在会）
    for (auto& p : peers_) {
        if (p.id == selfPeerId) continue;
        bool hasCam = false;
        for (auto& e : remote_)
            if (e.peerId == p.id && e.source == "webcam") hasCam = true;
        if (!hasCam) {
            TileSpec t;
            t.kind  = TileSpec::Kind::Placeholder;
            t.label = p.name;
            t.speaking = speakingOf(p.id);
            side.push_back(std::move(t));
        }
    }

    // —— 屏幕流 → 主区/宫格 ——
    // 设计决策（2026-11-14 用户反馈修复"镜像套娃"）：本端共享不占主区——
    // 自见桌面包含会议窗口本身会形成无限递归（满屏都是工具栏和视频格）。
    // 本端共享 → 宫格/边栏里的"共享预览"格（腾讯会议同款）；
    // 远端共享 → 占主区（对方桌面里我们的窗口显示的是宫格，无递归）。
    struct ScreenRef {
        std::string key;
        TileSpec    spec;
    };
    std::vector<ScreenRef> scr;
    if (localScreen_) {
        TileSpec t;
        t.kind   = TileSpec::Kind::Screen;
        t.stream = localScreen_->Inner();
        t.label  = "共享预览";
        scr.push_back({"local", std::move(t)});
    }
    for (auto& e : remote_) {
        if (e.source != "screen" || !e.handle) continue;
        TileSpec t;
        t.kind   = TileSpec::Kind::Screen;
        t.stream = e.handle->Inner();
        t.label  = e.name;
        t.paused = e.paused;
        scr.push_back({e.consumerId, std::move(t)});
    }

    ScreenRef* mainRef = nullptr;
    if (mainShareKey_ != "local")  // "local" 永不占主区
        for (auto& s : scr)
            if (s.key == mainShareKey_) {
                mainRef = &s;
                break;
            }
    if (!mainRef)  // 兜底：最新一路远端屏幕（本端共享时不抢主区）
        for (auto it = scr.rbegin(); it != scr.rend(); ++it)
            if (it->key != "local") {
                mainRef = &*it;
                break;
            }
    for (auto& s : scr)
        if (&s != mainRef) side.push_back(std::move(s.spec));

    auto tiles = ComputeLayout(side, mainRef ? &mainRef->spec : nullptr, W, H, dpi,
                               sidebarScroll_);
    LOGT(TAG, "tile 布局: %zu 格 (本端%s 远端流 %zu 成员 %zu 主区=%s)", tiles.size(),
         (hasLocalCam_ && localCam_) ? "视频" : "占位", remote_.size(), peers_.size(),
         mainRef ? "屏幕" : "无");
    render::RendererManager::Instance().SetTiles(std::move(tiles));
}

// =============================================================================
// 配置持久化
// =============================================================================
std::string App::ConfigPath() {
    char appdata[MAX_PATH] = {0};
    GetEnvironmentVariableA("APPDATA", appdata, MAX_PATH);
    std::string dir = std::string(appdata) + "\\video_meeting";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\ui_config.json";
}

void App::LoadConfig() {
    try {
        std::ifstream f(ConfigPath());
        if (!f) return;
        json j;
        f >> j;
        cfgUrl_  = j.value("url", std::string());
        cfgRoom_ = j.value("room", std::string());
        cfgName_ = j.value("name", std::string());
    } catch (const std::exception& e) {
        LOGT(TAG, "读取配置失败: %s", e.what());
    }
}

void App::SaveConfig() {
    try {
        json j = {{"url", cfgUrl_}, {"room", cfgRoom_}, {"name", cfgName_}};
        std::ofstream f(ConfigPath(), std::ios::trunc);
        if (f) f << j.dump(2);
    } catch (const std::exception& e) {
        LOGT(TAG, "写入配置失败: %s", e.what());
    }
}

}  // namespace vm::ui
