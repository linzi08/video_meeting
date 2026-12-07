// =============================================================================
// video_meeting 客户端入口（GUI 版）
//
// 界面：腾讯会议风格 —— 大厅页输入房间号入会（或共享屏幕入会）→ 会议页
//       （宫格视频；共享时主区域=桌面、右侧小窗=摄像头；工具栏静音/视频/共享/离开）
//
// 用法示例（参数预填大厅；--auto-join 跳过大厅直接入会）：
//   client.exe                                          （打开大厅）
//   client.exe --url wss://192.168.1.10:4443 --room demo --name alice
//   client.exe --room demo --auto-join                  （直接入会）
//   client.exe --url ... --pattern                      （无摄像头/同机多开第二个实例）
//   client.exe --url ... --svc L3T3_KEY                 （VP9 SVC 分层）
//   client.exe --url ... --screen --screen-fps 20 --auto-join （直接入会并共享屏幕）
//   client.exe --url ... --stun stun:1.2.3.4:3478 --turn turn:1.2.3.4:3478 \
//              --turn-user 1760000000 --turn-pass xxxx  （跨公网）
// =============================================================================
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "media/media_engine.h"
#include "room/room_client.h"
#include "ui/app.h"
#include "util/log.h"

#include <rtc_base/logging.h>

static void OnTerminate() {
    LOGT("main", "!!! std::terminate() 被调用 — 程序即将异常退出 !!!");
    try {
        throw;
    } catch (const std::exception& e) {
        LOGT("main", "未捕获异常: %s", e.what());
    } catch (...) {
        LOGT("main", "未捕获未知异常");
    }
    std::fflush(stdout);
    std::abort();
}

static LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord) {
        auto code = ep->ExceptionRecord->ExceptionCode;
        auto addr = ep->ExceptionRecord->ExceptionAddress;
        LOGT("main", "!!! Windows SEH 异常 — 进程即将终止 !!! 代码=0x%08lX 地址=%p",
             code, addr);
        // 打印模块基址 + RVA（配合 client.map 可精确定位崩溃函数）
        HMODULE exeBase = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)addr, &exeBase);
        if (exeBase) {
            char path[MAX_PATH] = {0};
            GetModuleFileNameA(exeBase, path, MAX_PATH);
            LOGT("main", "  崩溃模块=%s 基址=%p RVA=0x%llX", path, (void*)exeBase,
                 (unsigned long long)((uintptr_t)addr - (uintptr_t)exeBase));
        }
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
            auto op = ep->ExceptionRecord->ExceptionInformation[0];
            auto va = ep->ExceptionRecord->ExceptionInformation[1];
            LOGT("main", "  访问违规: %s 地址=%p", op == 0 ? "读取" : op == 1 ? "写入" : "执行", (void*)va);
        }
    } else {
        LOGT("main", "!!! Windows SEH 异常 — 进程即将终止 !!! (无异常记录)");
    }
    std::fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;
}

// 异常地址 → 模块基址 + RVA：配合 build/client.map 一行定位崩溃符号
static void LogCrashModule(uintptr_t addr) {
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &mod) && mod) {
        char path[MAX_PATH] = {0};
        GetModuleFileNameA(mod, path, MAX_PATH);
        LOGT("main", "  崩溃模块=%s 基址=%p RVA=0x%llX", path, (void*)mod,
             (unsigned long long)(addr - (uintptr_t)mod));
    }
}

static LONG CALLBACK OnVectoredException(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord) {
        auto code = ep->ExceptionRecord->ExceptionCode;
        // 0x406D1388 = 线程命名；0x40010006 = OutputDebugString（webrtc/MF 内部高频）
        // 两者都是良性异常，不记日志（否则黑匣子被刷屏）
        if (code == 0x406D1388 || code == 0x40010006) return EXCEPTION_CONTINUE_SEARCH;
        auto addr = ep->ExceptionRecord->ExceptionAddress;
        if (code == EXCEPTION_ACCESS_VIOLATION) {
            LOGT("main", "!!! VEH 捕获访问违规 !!! 地址=%p", addr);
            LogCrashModule((uintptr_t)addr);
            if (ep->ExceptionRecord->NumberParameters >= 2) {
                auto op = ep->ExceptionRecord->ExceptionInformation[0];
                auto va = ep->ExceptionRecord->ExceptionInformation[1];
                LOGT("main", "  操作: %s 目标地址=%p", op == 0 ? "读取" : op == 1 ? "写入" : "执行", (void*)va);
            }
        } else if (code == EXCEPTION_STACK_OVERFLOW) {
            LOGT("main", "!!! VEH 捕获栈溢出 !!! 地址=%p", addr);
        } else if (code == EXCEPTION_INT_DIVIDE_BY_ZERO) {
            LOGT("main", "!!! VEH 捕获除零异常 !!! 地址=%p", addr);
        } else if (code == 0xE06D7363) {
            LOGT("main", "!!! VEH 捕获 C++ 异常(跨线程未捕获) !!! 地址=%p", addr);
        } else {
            LOGT("main", "!!! VEH 捕获异常 !!! 代码=0x%08lX 地址=%p", code, addr);
        }
        std::fflush(stdout);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static BOOL WINAPI OnConsoleCtrl(DWORD type) {
    const char* msg = "未知";
    switch (type) {
        case CTRL_C_EVENT:         msg = "Ctrl+C"; break;
        case CTRL_BREAK_EVENT:     msg = "Ctrl+Break"; break;
        case CTRL_CLOSE_EVENT:     msg = "控制台关闭"; break;
        case CTRL_LOGOFF_EVENT:    msg = "用户注销"; break;
        case CTRL_SHUTDOWN_EVENT:  msg = "系统关机"; break;
    }
    LOGT("main", "!!! 控制台信号: %s — 进程即将终止 !!!", msg);
    std::fflush(stdout);
    return FALSE;
}

static void AtExitHandler() {
    LOGT("main", "!!! atexit() 被调用 — exit() 或 main() 返回 !!!");
    std::fflush(stdout);
}

static void PrintUsage() {
    printf(
        "\nvideo_meeting 客户端 (mediasoup-demo 服务端 / mediasoupclient) — GUI 版\n"
        "参数（预填大厅输入框；--auto-join 跳过大厅直接入会）:\n"
        "  --url wss://host:4443     服务端地址 (默认 wss://127.0.0.1:4443)\n"
        "  --room demo               房间号\n"
        "  --name alice              显示名\n"
        "  --auto-join               跳过大厅，按参数直接入会\n"
        "  --create                  与 --auto-join 连用：按\"创建房间\"语义（房间已存在则报错退出）\n"
        "  --camera N                摄像头序号 (默认 0)\n"
        "  --pattern                 用合成图案源（无摄像头/同机多开时用）\n"
        "  --screen [N]              入会即共享屏幕 (N=显示器序号, 默认 0)\n"
        "  --screen-fps N            屏幕共享帧率 5-30 (默认 20)\n"
        "  --no-audio / --no-video   关闭麦克风/摄像头\n"
        "  --no-hw                   禁用硬编解码（软编 VP8/VP9）\n"
        "  --svc L1T3|L1T2|L3T3_KEY  VP9 SVC 分层（需补丁；失败自动降级）\n"
        "  --stun stun:ip:3478       STUN 服务器（可多个）\n"
        "  --turn turn:ip:3478       TURN 服务器（可多个）\n"
        "  --turn-user u             TURN 用户名\n"
        "  --turn-pass p             TURN 密码\n"
        "  --force-tcp               强制 TCP 传输（排查 UDP 阻断）\n"
        "  --allow-tearing           渲染跳过 vsync（最低延迟，可能撕裂）\n"
        "  --verify-cert             校验服务端证书（默认跳过=自签名兼容）\n"
        "  --reconnect-max N         最大重连次数 (默认 30)\n"
        "会中操作（GUI 工具栏）: 静音 | 视频 | 共享屏幕 | 统计(日志) | 离开\n\n");
}

// 必须在创建任何窗口之前设置 DPI 感知。
// 未声明 DPI 感知时，Windows 对窗口做位图虚拟化：GetClientRect 返回逻辑尺寸，
// 但物理客户区在 150%/200% 缩放下更大，导致交换链尺寸不匹配，
// 画面只显示在窗口一角（典型：1/4 正常、其余被拉伸/踩到桌面内容）。
static void EnableDpiAwareness() {
    // Win10 1703+：每显示器 DPI 感知 V2（-4 即 DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2）
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        typedef BOOL (WINAPI* PFN_SetProcessDpiAwarenessContext)(HANDLE);
        auto pSet = (PFN_SetProcessDpiAwarenessContext)GetProcAddress(
            user32, "SetProcessDpiAwarenessContext");
        if (pSet && pSet((HANDLE)-4)) {
            LOGT("main", "DPI 感知: PER_MONITOR_AWARE_V2 已启用");
            return;
        }
    }
    if (SetProcessDPIAware()) {
        LOGT("main", "DPI 感知: SetProcessDPIAware() 系统级回退");
    } else {
        LOGT("main", "DPI 感知: 设置失败（高 DPI 下窗口尺寸可能失真）");
    }
}
int main(int argc, char** argv) {
    vm::InitFileLog();  // 黑匣子日志（%APPDATA%\video_meeting\client_log.txt）——冻结/崩溃取证用
    SetConsoleOutputCP(CP_UTF8);
    EnableDpiAwareness();  // 必须在创建任何窗口前

    std::set_terminate(OnTerminate);
    SetUnhandledExceptionFilter(OnUnhandledException);
    AddVectoredExceptionHandler(1, OnVectoredException);
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
    std::atexit(AtExitHandler);

    LOGT("main", "main() 入口");

    // webrtc 内部日志（WARNING 级）→ 控制台+黑匣子
    webrtc::LogMessage::LogToDebug(webrtc::LS_WARNING);

    try {

    vm::RoomClient::Options opts;
    std::string turnUser, turnPass;
    bool        debugRender = false;
    bool        autoJoin    = false;
    bool        createJoin  = false;
    bool        hasUrl = false, hasRoom = false, hasName = false;

    for (int i = 1; i < argc; ++i) {
        auto next = [&](const char* def = "") -> std::string {
            // 值参数不吞下一个开关："--screen --no-video" 不能把 --no-video 当显示器序号
            if (i + 1 < argc && argv[i + 1][0] != '-') return std::string(argv[++i]);
            return std::string(def);
        };
        std::string a = argv[i];
        if      (a == "--url")           { opts.url = next(); hasUrl = true; }
        else if (a == "--origin")        opts.origin = next();
        else if (a == "--room")          { opts.roomId = next("demo"); hasRoom = true; }
        else if (a == "--name")          { opts.displayName = next("native"); hasName = true; }
        else if (a == "--auto-join")     autoJoin = true;
        else if (a == "--create")        createJoin = true;
        else if (a == "--camera")        opts.cameraIndex = atoi(next("0").c_str());
        else if (a == "--pattern")       opts.usePattern = true;
        else if (a == "--screen")        {
            opts.screenShare = true;
            opts.screenTarget.kind    = vm::media::ScreenTarget::Kind::Monitor;
            opts.screenTarget.monitor = atoi(next("0").c_str());
        }
        else if (a == "--screen-fps")    opts.screenFps = atoi(next("20").c_str());
        else if (a == "--no-audio")      opts.noAudio = true;
        else if (a == "--no-audio-fec")  opts.audioFec = false;
        else if (a == "--no-audio-dtx")  opts.audioDtx = false;
        else if (a == "--no-video")      opts.noVideo = true;
        else if (a == "--no-hw")         opts.noHw = true;
        else if (a == "--svc")           opts.svc = next();
        else if (a == "--stun" || a == "--turn") {
            // IceServer 非聚合类型：逐字段赋值（两种参数同构，凭据在下方统一挂）
            webrtc::PeerConnectionInterface::IceServer s;
            s.urls.push_back(next());
            opts.iceServers.push_back(s);
        }
        else if (a == "--turn-user")     turnUser = next();
        else if (a == "--turn-pass")     turnPass = next();
        else if (a == "--force-tcp")     opts.forceTcp = true;
        else if (a == "--allow-tearing") opts.allowTearing = true;
        else if (a == "--debug-render")  debugRender = true;
        else if (a == "--verify-cert")   opts.insecure = false;
        else if (a == "--reconnect-max") opts.reconnectMax = atoi(next("30").c_str());
        else if (a == "--help" || a == "-h") { PrintUsage(); LOGT("main", "退出: --help"); return 0; }
        else { printf("未知参数: %s\n", a.c_str()); PrintUsage(); LOGT("main", "退出: 未知参数 %s", a.c_str()); return 1; }
    }

    // TURN 凭据挂到所有 turn: 服务器
    for (auto& s : opts.iceServers) {
        if (!s.urls.empty() && s.urls[0].rfind("turn", 0) == 0) {
            s.username = turnUser;
            s.password = turnPass;
        }
    }

    LOGT("main", "video_meeting 客户端启动 (url=%s room=%s name=%s)", opts.url.c_str(),
         opts.roomId.c_str(), opts.displayName.c_str());

    // 媒体引擎：硬编解码注入开关 = 编译开关(补丁模式) && 运行参数(--no-hw)
    bool hwInject =
#if VM_HW_INJECT
        !opts.noHw;
#else
        false;
#endif
    if (!vm::media::MediaEngine::Instance().Init(hwInject, !opts.svc.empty())) {
        LOGT("main", "退出: 媒体引擎初始化失败");
        return 1;
    }

    // 渲染器（D3D11 零拷贝；GUI 启动后由 App 挂载会议页渲染宿主）
    vm::render::RendererManager::Instance().Start(opts.allowTearing);
    if (debugRender) vm::render::RendererManager::Instance().SetDebugDump(true);
    LOGT("main", "渲染器已启动");

    // GUI 主循环（RoomClient 由 App 按会话生命周期创建/销毁）
    vm::ui::App::LaunchOpts lo;
    lo.base       = opts;
    lo.autoJoin   = autoJoin;
    lo.createJoin = createJoin;
    lo.hasUrl     = hasUrl;
    lo.hasRoom    = hasRoom;
    lo.hasName    = hasName;
    vm::ui::App app;
    int ret = app.Run(lo);

    // 逆序退出：渲染 → 媒体引擎
    vm::render::RendererManager::Instance().Shutdown();
    LOGT("main", "渲染器已关闭");
    vm::media::MediaEngine::Instance().Shutdown();
    LOGT("main", "媒体引擎已关闭，程序正常退出");
    return ret;

    } catch (const std::exception& e) {
        LOGT("main", "!!! main() 未捕获异常: %s — 程序退出 !!!", e.what());
        std::fflush(stdout);
        return 2;
    } catch (...) {
        LOGT("main", "!!! main() 未捕获未知异常 — 程序退出 !!!");
        std::fflush(stdout);
        return 2;
    }
}
