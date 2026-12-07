// =============================================================================
// App —— GUI 主控（腾讯会议风格：大厅页 ⇄ 会议页，单主窗口）
//
// 线程模型：
//   - 主线程：Win32 消息循环（UI）；
//   - 渲染线程：RendererManager 内部（组合渲染会议页）；
//   - RoomClient taskQueue：信令/媒体；
//   - 跨线程：RoomClient 回调经 Dispatcher（message-only 窗口）投递到主线程。
//
// 会话生命周期：每次入会 new RoomClient，离开在后台线程 Stop+delete
// （Stop 同步且可能阻塞数秒，绝不放主线程）。MediaEngine/渲染器单例跨会话存活。
// =============================================================================
#pragma once

#include <windows.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../media/d3d11_renderer.h"
#include "../room/room_client.h"
#include "ui_kit.h"

namespace vm::ui {

class App {
public:
    struct LaunchOpts {
        RoomClient::Options base;  // 命令行参数（预填大厅；--auto-join 直接入会）
        bool autoJoin = false;
        bool createJoin = false;  // --create：--auto-join 时按"创建房间"语义（房间已存在则报错退出）
        // 命令行显式给出的字段（预填优先级：命令行 > 配置文件 > 默认值）
        bool hasUrl = false, hasRoom = false, hasName = false;
    };

    int Run(const LaunchOpts& opts);

private:
    enum class Page { Lobby, Meeting };

    // —— 窗口过程 ——
    static LRESULT CALLBACK MainWndProcStatic(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK HostWndProcStatic(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK ToolbarWndProcStatic(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK PickerWndProcStatic(HWND, UINT, WPARAM, LPARAM);
    LRESULT OnMain(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT OnHost(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT OnToolbar(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT OnPicker(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void OnCommand(int id);
    void PaintLobby(HDC dc, const RECT& rc);  // 大厅静态文字（与 LayoutLobby 坐标一致）
    void ShowSharePicker();                   // 共享选择对话框（模态；选窗口/整屏）
    void AcceptSharePick();                   // 对话框确认 → 开共享

    // —— 页面/控件 ——
    void CreateFonts();
    void CreateLobbyControls();
    void CreateMeetingControls();
    void LayoutLobby();
    void LayoutMeeting();
    void ShowLobby();
    void ShowMeeting();
    void UpdateToolbarButtons();
    void UpdateLobbyButtons();

    // —— 配置持久化 ——
    void LoadConfig();
    void SaveConfig();
    std::string ConfigPath();

    // —— 会话 ——
    void StartJoin(bool share, bool create);  // create=true：房间已存在则报错回大厅
    void CreateRoom();  // 生成随机房间号并直接入会（服务端房间首次加入时隐式创建）
    void BeginLeave();
    void OnLeaveDone();
    void HandleState(const std::string& state, const std::string& detail);
    void HandleMediaState(bool micMuted, bool camOff, bool screenSharing);
    void PickFallbackShare();
    void SetupUiCallbacks();
    void RebuildTiles();

    // —— 输入/工具 ——
    static std::wstring GetEditText(HWND edit);
    static std::string  WideToUtf8(const std::wstring& w);

    LaunchOpts launch_;
    Dispatcher dispatcher_;
    HWND main_ = nullptr, host_ = nullptr, toolbar_ = nullptr;

    // 大厅控件
    HWND editRoom_ = nullptr, editName_ = nullptr, editUrl_ = nullptr;
    HWND btnJoin_ = nullptr, btnShare_ = nullptr, btnCreate_ = nullptr;
    // 工具栏按钮（会议页）
    HWND btnMic_ = nullptr, btnCam_ = nullptr, btnShareT_ = nullptr, btnStats_ = nullptr,
         btnLeave_ = nullptr;
    // 共享选择对话框（模态；App::ShowSharePicker 局部消息循环）
    HWND picker_ = nullptr, pickerList_ = nullptr, pickerOk_ = nullptr, pickerCancel_ = nullptr;
    bool pickerDone_ = false;
    std::vector<media::ShareTargetInfo> pickerTargets_;

    HFONT fTitle_ = nullptr, fUi_ = nullptr, fSub_ = nullptr, fBtn_ = nullptr,
          fSmall_ = nullptr;

    Page page_ = Page::Lobby;
    std::wstring errText_;
    bool joining_ = false, leaving_ = false, quitting_ = false, failed_ = false;
    bool meetingCtrlsMade_ = false;
    // 房间校验（demo 服务端空房间自动关闭 → join 响应 peers 空 ⇔ 本次新建）
    bool createMode_    = false;  // 本次是"创建房间"语义
    bool roomExisted_   = false;  // join 应答判定的房间存在性
    bool exitAfterFail_ = false;  // --auto-join 校验失败 → 提示后退出进程

    // 配置（UTF-8）
    std::string cfgUrl_, cfgRoom_, cfgName_;

    // 会话
    RoomClient* rc_ = nullptr;
    std::thread stopThread_;

    // 会议页状态
    std::shared_ptr<render::VideoStream> localCam_, localScreen_;
    bool hasLocalCam_ = false;
    struct UiStreamEntry {
        std::string consumerId, peerId, name, source;
        bool paused = false;
        std::shared_ptr<render::VideoStream> handle;
    };
    std::vector<UiStreamEntry> remote_;
    std::vector<RoomClient::UiPeer> peers_;
    bool micMuted_ = false, camOff_ = false, sharing_ = false;
    std::string mainShareKey_;  // "local" 或 consumerId —— 主区域显示的屏幕流
    ULONGLONG joinTick_ = 0;
    std::string activePeer_;    // 当前发言人（"self" 或 peerId）
    ULONGLONG activeTick_ = 0;
    int sidebarScroll_ = 0;
    std::wstring roomTitle_;    // 工具栏显示的房间号
};

}  // namespace vm::ui
