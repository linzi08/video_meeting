// =============================================================================
// RoomClient —— 实现（入会时序/重连/通知处理，与设计文档 2.3 时序一一对应）
// 全部 mediasoupclient 调用按 v3 API：GetId()/GetKind()/GetTrack()/Produce 六参/Consume 六参
// =============================================================================
#include "room_client.h"

#include <chrono>
#include <cstdlib>
#include <random>

#include "../util/log.h"

namespace vm {

static const char* TAG = "room";

using json = nlohmann::json;

// 毫秒时间戳（重连退避/ICE 冷却判断）
static int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static std::string RandomPeerId() {
    static std::mt19937_64 rng(std::random_device{}());
    char buf[24];
    snprintf(buf, sizeof(buf), "c-%08x%08x", (uint32_t)(rng() & 0xFFFFFFFFu),
             (uint32_t)(rng() & 0xFFFFFFFFu));
    return buf;
}

// =============================================================================
// 生命周期
// =============================================================================
RoomClient::RoomClient(const Options& opts) : opts_(opts) {}
RoomClient::~RoomClient() { Stop(); }

bool RoomClient::Start() {
    if (!opts_.svc.empty()) {
        // SVC 走 Produce 的 encodings 参数注入（webrtc m140 支持，无需补丁）；
        // 若协商结果是 H264（硬编），webrtc 会拒绝分层 → 自动降级单层
        svcActive_ = opts_.svc;
        LOGT(TAG, "SVC 模式: %s（经 encodings 注入；硬编协商时自动降级单层）", svcActive_.c_str());
    }

    taskQueue_.Start();
    taskQueue_.Post([this]() { ConnectSignaling(); });
    return true;
}

void RoomClient::Stop() {
    if (stopCalled_) return;  // 幂等：析构二次调用直接跳过（TeardownMedia/Close 均已清理过）
    stopCalled_ = true;
    LOGT(TAG, "Stop() 被调用，开始退出...");
    state_.store(State::Closing);
    protoo_.Close();
    LOGT(TAG, "Stop: protoo 已关闭");
    TeardownMedia();
    LOGT(TAG, "Stop: 媒体已拆除");
    pattern_.Stop();
    camera_.Stop();
    screen_.Stop();
    mic_.Stop();
    camSource_    = nullptr;
    screenSource_ = nullptr;
    audioSource_  = nullptr;
    taskQueue_.Stop();
    LOGT(TAG, "已退出房间");
}

// =============================================================================
// 信令建连 → 入会链（全部在 taskQueue_ 线程）
// =============================================================================
void RoomClient::ConnectSignaling() {
    if (state_.load() == State::Closing) return;

    if (peerId_.empty()) peerId_ = RandomPeerId();  // 重连复用同一 id
    state_.store(State::Connecting);
    EmitState("Connecting");

    // protoo URL：wss://host:4443/?roomId=xxx&peerId=yyy
    std::string url = opts_.url;
    if (!url.empty() && url.back() != '/' && url.back() != '?') url += '/';
    url += (url.find('?') == std::string::npos) ? "?" : "&";
    url += "roomId=" + opts_.roomId + "&peerId=" + peerId_;

    // 通知/断开回调在 WS 线程触发 → 一律 Post 回任务线程串行处理
    protoo_.SetNotificationHandler([this](const std::string& method, const json& data) {
        taskQueue_.Post([this, method, data]() { OnNotification(method, data); });
    });
    // 服务端 → 客户端的"请求"（TS 版 v3.27：newConsumer 等）。
    // 服务端 await 我们的响应，收到 ok 后才 resume 媒体 —— 必须立即应答；
    // 本地 Consume 异步做（首帧最迟等到下一个 GOP 关键帧，≤3s）。
    protoo_.SetServerRequestHandler(
        [this](const std::string& method, const json& data) -> json {
            if (method == "newConsumer") {
                taskQueue_.Post([this, data]() { OnNotification("newConsumer", data); });
                return json::object();
            }
            LOGT(TAG, "服务端请求 %s（默认接受）", method.c_str());
            return json::object();
        });
    protoo_.SetClosedHandler([this]() {
        taskQueue_.Post([this]() {
            if (state_.load() == State::Joined || state_.load() == State::Connecting)
                EnterReconnecting();
        });
    });

    LOGT(TAG, "连接信令服务器 %s (roomId=%s peerId=%s)...", opts_.url.c_str(), opts_.roomId.c_str(),
         peerId_.c_str());

    std::string err;
    if (!protoo_.Connect(url, opts_.insecure, opts_.origin, &err)) {
        LOGT(TAG, "信令连接失败: %s", err.c_str());
        protoo_.Close();
        EnterReconnecting();
        return;
    }
    // 建连成功 → 完整入会链（join 后服务端会自动把房间内已有流推给本端）
    OnSignalConnected();
}

void RoomClient::OnSignalConnected() {
    try {
        // —— (2) 路由能力 → Device::Load ——
        //    服务端响应 data = {"routerRtpCapabilities": {"codecs":[...], "headerExtensions":[...]}}
        //    Device::Load() 期望的是 {"codecs":[...], "headerExtensions":[...]} 本身
        auto routerCapsResp = protoo_.Request("getRouterRtpCapabilities", {}, 5000);
        auto routerCaps = routerCapsResp["routerRtpCapabilities"];
        device_ = std::make_unique<mediasoupclient::Device>();
        //device_->Load(routerCaps, nullptr, /*preferLocalCodecsOrder=*/false);
        // preferLocalCodecsOrder=true：协商顺序按"本地能力"（我们的编码器工厂）决定。
        // 若为 false（mediasoup 默认），ortc::getExtendedRtpCapabilities 会按服务端
        // router 能力顺序排列（mediasoup-demo 默认 VP8 在前），而 ortc::reduceCodecs
        // 在 codec 为 nullptr 时只取 codecs[0] → 永远协商成 VP8，MF 硬编 H264 永远选不中。
        // 本地顺序：H264(MF硬编) 最前；--svc 时 VP9 最前（见 MFBuiltinEncoderFactory）。
        device_->Load(routerCaps, nullptr, /*preferLocalCodecsOrder=*/true);
        LOGT(TAG, "Device 已加载路由能力 (CanProduce audio=%d video=%d)",
             (int)device_->CanProduce("audio"), (int)device_->CanProduce("video"));
        {
            auto clientCaps = device_->GetRtpCapabilities();
            LOGT(TAG, "[DEBUG] 客户端 codecs 数量=%zu", clientCaps.contains("codecs") ? clientCaps["codecs"].size() : 0);
            if (clientCaps.contains("codecs")) {
                for (auto& c : clientCaps["codecs"])
                    LOGT(TAG, "[DEBUG]   客户端 codec: %s", c.contains("mimeType") ? c["mimeType"].get<std::string>().c_str() : "?");
            }
            LOGT(TAG, "[DEBUG] 服务端 codecs 数量=%zu", routerCaps.contains("codecs") ? routerCaps["codecs"].size() : 0);
            if (routerCaps.contains("codecs")) {
                for (auto& c : routerCaps["codecs"])
                    LOGT(TAG, "[DEBUG]   服务端 codec: %s", c.contains("mimeType") ? c["mimeType"].get<std::string>().c_str() : "?");
            }
        }

        // —— (3) 两个 transport（必须在 join 之前！）——
        // 本 fork（TS 版 v3.27）的 Room.js 在 'joined' 事件里就对房间已有 producer
        // 发起 consume，此时若 consumer 方向 transport 还不存在会静默放弃
        // （"no consumer WebRtcTransport"）且不再重试 → 晚入会者收不到任何流。
        // createWebRtcTransport 请求本身不要求已 joined，先建 transport 即可绕过。
        CreateTransports();

        // —— (4) join ——
        JoinRoom();

        // —— (5) 发布本地流 ——
        PublishLocal();

        reconnectAttempts_ = 0;
        state_.store(State::Joined);
        LOGT(TAG, "=== 已入会 %s（成员 %zu 人）===", opts_.roomId.c_str(), peers_.size() + 1);
        EmitPeers();
        EmitState("Joined", opts_.roomId);
        // 入会 8 秒后自动 dump 一次接收统计：远端流无帧时用 bytesReceived/framesDecoded
        // 区分"RTP 没到"还是"解码失败"（任务线程内执行，离开时随任务队列丢弃）
        taskQueue_.PostDelayed(8000, [this]() {
            if (state_.load() == State::Joined) DumpRecvStats();
        });
    } catch (const std::exception& e) {
        LOGT(TAG, "入会失败: %s", e.what());
        protoo_.Close();
        device_.reset();
        EnterReconnecting();
    } catch (...) {
        LOGT(TAG, "入会失败: 未知异常");
        protoo_.Close();
        device_.reset();
        EnterReconnecting();
    }
}

void RoomClient::JoinRoom() {
    json resp = protoo_.Request(
        "join",
        {
            {"displayName", opts_.displayName},
            {"device", {{"flag", "native"}, {"name", "video-meeting-cpp"}, {"version", "1.0"}}},
            {"rtpCapabilities", device_->GetRtpCapabilities()},
            // v1 不用 DataChannel：sctpCapabilities=null → 服务端不建 DataConsumer
            {"sctpCapabilities", nullptr},
        },
        10000);

    // 已在线成员（他们的流会紧随其后以 newConsumer 通知推来）
    peers_.clear();
    if (resp.contains("peers")) {
        for (auto& p : resp["peers"]) peers_[p["peerId"]] = p.value("displayName", "?");
        if (!peers_.empty()) LOGT(TAG, "房间已有成员: %zu 人", peers_.size());
        EmitPeers();
    }
    // 房间存在性判定（早于 Joined 状态上报）：peers 为空 ⇔ 房间是本次连接新建的
    if (ui_.onJoinResult) ui_.onJoinResult(!peers_.empty(), peers_.size() + 1);
}

void RoomClient::CreateTransports() {
    // ICE 配置（--stun/--turn 注入 mediasoupclient 的 PeerConnection）
    mediasoupclient::PeerConnection::Options pcOpts;
    pcOpts.config.servers = opts_.iceServers;  // m140 库：Options 字段名是 config

    auto create = [&](bool producing, bool consuming) {
        return protoo_.Request(
            "createWebRtcTransport",
            {{"forceTcp", opts_.forceTcp}, {"producing", producing}, {"consuming", consuming},
             {"appData", {{"direction", producing ? "producer" : "consumer"}}}},
            8000);
    };

    // SendTransport（producing）：麦克风/摄像头/屏幕共用
    auto sr = create(true, false);
    sendTransport_ = device_->CreateSendTransport(this, sr["transportId"].get<std::string>(),
                                                  sr["iceParameters"], sr["iceCandidates"],
                                                  sr["dtlsParameters"], &pcOpts);

    // RecvTransport（consuming）：所有远端流
    auto rr = create(false, true);
    recvTransport_ = device_->CreateRecvTransport(this, rr["transportId"].get<std::string>(),
                                                  rr["iceParameters"], rr["iceCandidates"],
                                                  rr["dtlsParameters"], &pcOpts);

    LOGT(TAG, "transports 已创建 (send=%s recv=%s)", sendTransport_->GetId().c_str(),
         recvTransport_->GetId().c_str());
}

void RoomClient::PublishLocal() {
    LOGT(TAG, "[DEBUG] PublishLocal: noAudio=%d noVideo=%d CanProduceAudio=%d CanProduceVideo=%d",
         (int)opts_.noAudio, (int)opts_.noVideo,
         (int)device_->CanProduce("audio"), (int)device_->CanProduce("video"));
    // —— 麦克风（Opus）——
    // 关闭语义：麦克风处于关闭态时不发布（重连恢复场景）
    if (!opts_.noAudio && !micOff_ && device_->CanProduce("audio")) {
        if (!audioSource_) {
            audioSource_ = webrtc::scoped_refptr<media::PcmAudioSource>(
                new webrtc::RefCountedObject<media::PcmAudioSource>());
            mic_.Start(audioSource_.get());  // WASAPI 采集线程 → PCM 源
        }
        micTrack_ = media::MediaEngine::Instance().CreateAudioTrack(audioSource_, "mic0");
        json appData{{"source", "mic"}};
        // 弱网抗性：opus inband FEC + DTX（SDP 协商级；libwebrtc 编码器按 RTCP 丢包
        // 报告自动启停 FEC 编码——协商一次开启即获得"弱网动态 FEC"行为）
        json codecOptions{{"opusFec", opts_.audioFec}, {"opusDtx", opts_.audioDtx}};
        // Produce(producerListener, track, encodings, codecOptions, codec, appData)
        micProducer_ = sendTransport_->Produce(this, micTrack_.get(), nullptr, &codecOptions,
                                               nullptr, appData);
        {
            // 核对协商结果：fmtp 应含 useinbandfec=1 / usedtx=1
            const json& rtp = micProducer_->GetRtpParameters();
            std::string fmtp = "?";
            if (rtp.contains("codecs") && rtp["codecs"].is_array() && !rtp["codecs"].empty()) {
                const json& c = rtp["codecs"][0];
                if (c.contains("parameters")) fmtp = c["parameters"].dump();
            }
            LOGT(TAG, "麦克风已发布 (producer=%s, codecOptions: fec=%d dtx=%d, 协商 fmtp=%s)",
                 micProducer_->GetId().c_str(), (int)opts_.audioFec, (int)opts_.audioDtx,
                 fmtp.c_str());
        }
        EmitMediaState();
    }

    // —— 摄像头 / 合成图案（视频）——
    // 关闭语义：摄像头处于关闭态时不发布（重连恢复场景）
    if (!opts_.noVideo && !camOff_ && device_->CanProduce("video")) {
        if (!camSource_) {
            camSource_ = webrtc::scoped_refptr<media::LocalVideoSource>(
                new webrtc::RefCountedObject<media::LocalVideoSource>(false));
            // 先试摄像头；打不开（无设备/被独占）→ 合成图案源兜底，保证链路可验证
            bool camOk = false;
            if (!opts_.usePattern) camOk = camera_.Start(opts_.cameraIndex, camSource_);
            if (!camOk) pattern_.Start(camSource_);
        }
        camTrack_ = media::MediaEngine::Instance().CreateVideoTrack(camSource_, "cam0");
        json appData{{"source", "webcam"}};

        // SVC：经 encodings 参数注入 scalability_mode（m140 RtpEncodingParameters
        // 直接支持；sendHandler 会把它写进 SDP，webrtc 侧分层即生效）
        std::vector<webrtc::RtpEncodingParameters> encodings;
        if (!svcActive_.empty()) {
            webrtc::RtpEncodingParameters enc;
            enc.scalability_mode = svcActive_;  // "L1T3" / "L3T3_KEY"（std::optional<std::string>）
            encodings.push_back(enc);
        }
        // camProducer_ = sendTransport_->Produce(this, camTrack_.get(),
        //                                        encodings.empty() ? nullptr : &encodings, nullptr,
        //                                        nullptr, appData);
        // LOGT(TAG, "摄像头已发布 (producer=%s, svc=%s)", camProducer_->GetId().c_str(),
        //      svcActive_.c_str());
        try {
            camProducer_ = sendTransport_->Produce(this, camTrack_.get(),
                                                   encodings.empty() ? nullptr : &encodings,
                                                   nullptr, nullptr, appData);
        } catch (const std::exception& e) {
            LOGT(TAG, "摄像头发布失败: %s", e.what());
            throw;
        }
        {
            const json& rtp = camProducer_->GetRtpParameters();
            std::string mime = "?";
            if (rtp.contains("codecs") && rtp["codecs"].is_array() && !rtp["codecs"].empty())
                mime = rtp["codecs"][0].value("mimeType", "?");
            LOGT(TAG, "摄像头已发布 (producer=%s, 协商codec=%s, svc=%s)",
                 camProducer_->GetId().c_str(), mime.c_str(), svcActive_.c_str());
        }
        // 本地摄像头预览流（渲染进会议页格子）
        {
            auto* track = static_cast<webrtc::VideoTrackInterface*>(camTrack_.get());
            LOGT(TAG, "本地视频预览: camTrack=%p videoTrack=%p enabled=%d",
                 (void*)camTrack_.get(), (void*)track, track ? (int)track->enabled() : -1);
            if (track) {
                localCamStream_ = render::RendererManager::Instance().CreateStream("本端");
                if (localCamStream_) {
                    track->AddOrUpdateSink(localCamStream_.get(), webrtc::VideoSinkWants());
                    LOGT(TAG, "本地视频预览流已创建并绑定 sink");
                    if (ui_.onLocalCam) ui_.onLocalCam(localCamStream_, opts_.displayName);
                } else {
                    LOGT(TAG, "本地视频预览流创建失败 (CreateStream 返回 nullptr)");
                }
            } else {
                LOGT(TAG, "本地视频预览跳过: camTrack 无法转为 VideoTrackInterface");
            }
        }
        // 关闭语义：摄像头处于关闭态时不发布（重连恢复场景）
        if (camOff_) LOGT(TAG, "摄像头处于关闭态 → 跳过发布");
        EmitMediaState();
    }

    // —— 屏幕共享（--screen 启动即开；会中 c 键切换）——
    if (opts_.screenShare) PublishScreenInternal();
}

void RoomClient::PublishScreenInternal() {
    if (screenProducer_ || !sendTransport_) return;
    if (!device_->CanProduce("video")) return;

    if (!screenSource_) {
        screenSource_ = webrtc::scoped_refptr<media::LocalVideoSource>(
            new webrtc::RefCountedObject<media::LocalVideoSource>(true /*screencast*/));
    }
        if (!screen_.IsRunning()) {
            // 采集器内部崩溃（虚拟显示驱动不兼容）→ 立即关闭屏幕 producer，
            // 避免编码器/MFT 在无帧输入下状态悬空崩溃
            screen_.SetOnBroken([this]() {
                taskQueue_.Post([this]() {
                    LOGT(TAG, "屏幕采集器崩溃 → 关闭屏幕共享降级");
                    CloseScreenInternal();
                });
            });
            if (!screen_.Start(screenTarget_, opts_.screenFps, screenSource_)) return;
        // 首帧探测：部分虚拟显示驱动（MuMu 等）首帧即崩 → 不创建 track/producer，
        // 屏幕共享在该机器上标记为不可用（进程与其他功能不受影响）
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        if (!screen_.IsRunning()) {
            LOGT(TAG, "屏幕采集不可用（驱动不兼容）→ 本机不创建屏幕 producer");
            screen_.Stop();
            screenSource_ = nullptr;
            return;
        }
    }
    screenTrack_ = media::MediaEngine::Instance().CreateVideoTrack(screenSource_, "screen0");
    json appData{{"source", "screen"}};  // mediasoup-demo 浏览器端识别为屏幕磁贴
    screenProducer_ =
        sendTransport_->Produce(this, screenTrack_.get(), nullptr, nullptr, nullptr, appData);
    LOGT(TAG, "屏幕共享已发布 (producer=%s)", screenProducer_->GetId().c_str());
    // 摄像头流自动降档（经济模式）：把带宽/CPU 让给屏幕流；停止共享后恢复
    camera_.SetEconomy(true);
    pattern_.SetEconomy(true);
    // 本端屏幕预览流（渲染进会议页主区域）
    {
        auto* track = static_cast<webrtc::VideoTrackInterface*>(screenTrack_.get());
        if (track) {
            localScreenStream_ = render::RendererManager::Instance().CreateStream("本端/屏幕");
            if (localScreenStream_) {
                track->AddOrUpdateSink(localScreenStream_.get(), webrtc::VideoSinkWants());
                if (ui_.onLocalScreen) ui_.onLocalScreen(localScreenStream_);
            }
        }
    }
    EmitMediaState();
}

void RoomClient::CloseScreenInternal() {
    if (screenProducer_) {
        // v3.1.0 服务端：closeProducer 是 notification 通道（request 通道无此方法，
        // 发 request 会 500 "unknown request method"）
        protoo_.Notify("closeProducer", {{"producerId", screenProducer_->GetId()}});
        screenProducer_->Close();
        screenProducer_ = nullptr;
        screenTrack_ = nullptr;
        LOGT(TAG, "屏幕共享已停止");
    }
    if (localScreenStream_) {
        if (screenTrack_) {
            auto* vt = static_cast<webrtc::VideoTrackInterface*>(screenTrack_.get());
            vt->RemoveSink(localScreenStream_.get());
        }
        localScreenStream_->Close();
        localScreenStream_.reset();
    }
    // producer 未发布（首帧探测失败/采集器崩溃早于发布）时也必须停采集器、清源，
    // 否则 capturer/source 悬空，下一次 Toggle 时状态错乱
    screen_.Stop();
    screenSource_ = nullptr;
    camera_.SetEconomy(false);    // 摄像头流恢复全速
    pattern_.SetEconomy(false);
    EmitMediaState();
}

// =============================================================================
// mediasoupclient 回调（Produce/Consume 调用栈内 → taskQueue_ 线程同步执行）
// =============================================================================
std::future<void> RoomClient::OnConnect(mediasoupclient::Transport* transport,
                                        const nlohmann::json&       dtlsParameters) {
    // 每个 transport 首次 Produce/Consume 时触发一次（设计文档 2.7-2）
    std::promise<void> pr;
    auto               fut = pr.get_future();
    try {
        protoo_.Request("connectWebRtcTransport",
                        {{"transportId", transport->GetId()}, {"dtlsParameters", dtlsParameters}},
                        5000);
        pr.set_value();
    } catch (...) {
        try {
            pr.set_exception(std::current_exception());
        } catch (...) {
        }
    }
    return fut;
}

void RoomClient::OnConnectionStateChange(mediasoupclient::Transport* transport,
                                         const std::string&          connectionState) {
    LOGT(TAG, "transport %s 状态变化: %s", transport->GetId().c_str(), connectionState.c_str());
    if (connectionState == "failed") {
        LOGT(TAG, "ICE 连接失败，将自动 restartIce");
        taskQueue_.Post([this]() { RestartIceAll(); });
    } else if (connectionState == "disconnected") {
        LOGT(TAG, "transport %s 断开连接", transport->GetId().c_str());
    } else if (connectionState == "connected") {
        LOGT(TAG, "transport %s 已连接", transport->GetId().c_str());
    }
}

std::future<std::string> RoomClient::OnProduce(mediasoupclient::SendTransport* transport,
                                               const std::string& kind, json rtpParameters,
                                               const json& appData) {
    std::promise<std::string> pr;
    auto                      fut = pr.get_future();
    try {
        // SVC：webrtc 侧分层已由 encodings 写入 SDP；这里补到发往服务器的
        // produce 参数（mediasoup 服务端据此创建 SVC Consumer）
        if (kind == "video" && !svcActive_.empty() && rtpParameters.contains("encodings") &&
            rtpParameters["encodings"].is_array() && !rtpParameters["encodings"].empty()) {
            rtpParameters["encodings"][0]["scalabilityMode"] = svcActive_;
            LOGT(TAG, "SVC 已启用 (%s)", svcActive_.c_str());
        }

        json resp = protoo_.Request(
            "produce",
            {{"transportId", transport->GetId()},
             {"kind", kind},
             {"rtpParameters", rtpParameters},
             {"appData", appData}},
            8000);
        pr.set_value(resp["producerId"].get<std::string>());
    } catch (...) {
        try {
            pr.set_exception(std::current_exception());
        } catch (...) {
        }
    }
    return fut;
}

// 不使用数据通道：直接拒绝（保持接口完整）
std::future<std::string> RoomClient::OnProduceData(mediasoupclient::SendTransport*,
                                                   const nlohmann::json&, const std::string&,
                                                   const std::string&, const nlohmann::json&) {
    std::promise<std::string> pr;
    pr.set_exception(
        std::make_exception_ptr(std::runtime_error("data channels not supported")));
    return pr.get_future();
}

void RoomClient::OnTransportClose(mediasoupclient::Producer*) {
    LOGT(TAG, "producer 随 transport 关闭");
}

void RoomClient::OnTransportClose(mediasoupclient::Consumer*) {
    LOGT(TAG, "consumer 随 transport 关闭");
}

void RoomClient::RestartIceAll() {
    int64_t now = NowMs();
    if (now - lastIceRestartMs_ < 10000) return;  // 冷却
    lastIceRestartMs_ = now;

    mediasoupclient::Transport* iceTransports[] = {sendTransport_, recvTransport_};
    for (auto* t : iceTransports) {
        if (!t) continue;
        try {
            auto resp = protoo_.Request("restartIce", {{"transportId", t->GetId()}}, 5000);
            t->RestartIce(resp["iceParameters"]);
            LOGT(TAG, "transport %s ICE 已重启", t->GetId().c_str());
        } catch (const std::exception& e) {
            LOGT(TAG, "restartIce 失败: %s", e.what());
        }
    }
}

// =============================================================================
// 通知处理（设计文档 2.5 全表；taskQueue_ 线程）
// =============================================================================
void RoomClient::OnNotification(const std::string& method, const json& data) {
    if (method == "newConsumer") {
        HandleNewConsumer(data);
    } else if (method == "consumerClosed") {
        HandleConsumerClosed(data.value("consumerId", ""));
    } else if (method == "peerClosed") {
        std::string peerId = data.value("peerId", "");
        peers_.erase(peerId);
        CloseAllConsumersOfPeer(peerId);
        EmitPeers();
        LOGT(TAG, "成员离开: %s", peerId.c_str());
    } else if (method == "newPeer") {
        // 兼容两种载荷：扁平 {peerId,displayName}（join 响应）
        // 与嵌套 {peer:{peerId,displayName,...}}（TS 版 v3.27 的 newPeer 通知）
        const json* peer  = data.contains("peer") ? &data["peer"] : &data;
        std::string peerId = peer->value("peerId", "");
        if (!peerId.empty()) {
            peers_[peerId] = peer->value("displayName", "?");
            LOGT(TAG, "成员加入: %s (%s)", peers_[peerId].c_str(), peerId.c_str());
            EmitPeers();
        }
    } else if (method == "consumerPaused" || method == "consumerResumed") {
        // 服务端暂停/恢复该消费（远端关摄像头等）→ UI 侧画面遮罩
        std::string id     = data.value("consumerId", "");
        bool        paused = (method == "consumerPaused");
        if (ui_.onStreamPaused) ui_.onStreamPaused(id, paused);
    } else if (method == "producerScore") {
        // 上行质量（10 分制），低分提示弱网
        try {
            auto& score = data["score"];
            if (score.is_array() && !score.empty())
                LOGT(TAG, "producerScore %s = %d",
                     data["producerId"].get<std::string>().c_str(), score[0].value("score", 0));
        } catch (const std::exception&) {
        }
    } else if (method == "activeSpeaker") {
        std::string peerId = data.value("peerId", "");
        std::string name   = peers_.count(peerId) ? peers_[peerId] : peerId;
        LOGT(TAG, "当前发言人: %s", name.c_str());
        if (ui_.onActiveSpeaker) ui_.onActiveSpeaker(peerId);
    } else {
        // downlinkBwe / 数据通道相关等：忽略（向前兼容）
        LOGT(TAG, "通知 %s（忽略）", method.c_str());
    }
}

void RoomClient::HandleNewConsumer(const json& d) {
    try {
        std::string id         = d["consumerId"];
        std::string producerId = d["producerId"];
        std::string kind       = d["kind"];
        std::string peerId     = d["peerId"];
        std::string source     = d.contains("appData") && d["appData"].contains("source")
                                     ? d["appData"]["source"].get<std::string>()
                                     : "";
        if (!recvTransport_) {
            LOGT(TAG, "RecvTransport 未就绪，丢弃 newConsumer");
            return;
        }

        json appData = d.contains("appData") ? d["appData"] : json::object();
        // 本地消费端（触发 RecvTransport 的 OnConnect —— 首次时）
        json rtpParams = d["rtpParameters"];  // Consume 需要 json*（库内部可能改写）
        auto* consumer = recvTransport_->Consume(this, id, producerId, kind, &rtpParams, appData);

        // 注意：本 fork（TS 版 v3.27）在收到 newConsumer 的 ok 响应后自动
        // consumer.resume()，客户端无需再发 resumeConsumer（发了会被拒）。
        // 本地 Consume 是异步做的（服务端请求已在 WS 线程先行应答 ok），
        // 首帧最迟等到下一个 GOP 关键帧（编码端 GOP≈3s）。

        ConsumerEntry e;
        e.consumer = consumer;
        e.peerId   = peerId;
        e.source   = source;
        e.track    = consumer->GetTrack();  // 引用轨道（DetachSink 用；顺序：先 RemoveSink 再销毁）
        std::string name = peers_.count(peerId) ? peers_[peerId] : peerId.substr(0, 6);

        if (kind == "video") {
            // 视频流 → 绑定渲染流（D3D11 零拷贝路径）
            std::string title = name + "/" + (source == "screen" ? "screen" : "webcam");
            auto* track = static_cast<webrtc::VideoTrackInterface*>(consumer->GetTrack());
            if (track) {
                e.stream = render::RendererManager::Instance().CreateStream(title);
                if (e.stream)
                    track->AddOrUpdateSink(e.stream.get(), webrtc::VideoSinkWants());
            }
        }
        // 音频流：远端播放由 mediasoupclient 内部 ADM 自动完成，无需处理

        {
            std::lock_guard<std::mutex> lock(consumersMutex_);
            consumers_[id] = e;
        }
        LOGT(TAG, "新远端流: %s/%s (%s, consumer=%s)", peerId.c_str(), source.c_str(), kind.c_str(),
             id.c_str());
        if (e.stream && ui_.onRemoteStream)
            ui_.onRemoteStream(id, peerId, name, source, e.stream);
        EmitPeers();
    } catch (const std::exception& e) {
        LOGT(TAG, "处理 newConsumer 失败: %s", e.what());
    }
}

// 拆绑 sink：必须在销毁 consumer/track 之前调用（顺序错误 = 轨道向已析构
// 的 sink 回调 → UAF）。AddSink 用 VideoTrackInterface。
static void DetachSink(webrtc::MediaStreamTrackInterface* track, render::VideoStream* stream) {
    if (stream && track) {
        auto* vt = static_cast<webrtc::VideoTrackInterface*>(track);
        vt->RemoveSink(stream);
    }
}

void RoomClient::HandleConsumerClosed(const std::string& consumerId) {
    {
        std::lock_guard<std::mutex> lock(consumersMutex_);
        auto it = consumers_.find(consumerId);
        if (it == consumers_.end()) return;
        DetachSink(it->second.track.get(), it->second.stream.get());
        if (it->second.consumer) it->second.consumer->Close();
        if (it->second.stream) it->second.stream->Close();
        consumers_.erase(it);
    }
    LOGT(TAG, "远端流关闭: %s", consumerId.c_str());
    if (ui_.onStreamGone) ui_.onStreamGone(consumerId);
    EmitPeers();
}

void RoomClient::CloseAllConsumersOfPeer(const std::string& peerId) {
    {
        std::lock_guard<std::mutex> lock(consumersMutex_);
        for (auto it = consumers_.begin(); it != consumers_.end();) {
            if (it->second.peerId == peerId) {
                DetachSink(it->second.track.get(), it->second.stream.get());
                if (it->second.consumer) it->second.consumer->Close();
                if (it->second.stream) it->second.stream->Close();
                if (ui_.onStreamGone) ui_.onStreamGone(it->first);
                it = consumers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    EmitPeers();
}

// =============================================================================
// UI 事件发射（taskQueue_ 线程触发；UI 层自行投递到主线程）
// =============================================================================
void RoomClient::EmitState(const char* state, const std::string& detail) {
    if (ui_.onStateChange) ui_.onStateChange(state, detail);
}

void RoomClient::EmitMediaState() {
    if (ui_.onMediaState)
        ui_.onMediaState(micOff_, camOff_, screenProducer_ != nullptr);
}

void RoomClient::EmitPeers() {
    if (!ui_.onPeers) return;
    std::vector<UiPeer> out;
    {
        std::lock_guard<std::mutex> lock(consumersMutex_);
        out.reserve(peers_.size());
        for (auto& [pid, name] : peers_) {
            UiPeer p;
            p.id   = pid;
            p.name = name;
            for (auto& [cid, e] : consumers_) {
                if (e.peerId != pid) continue;
                if (e.source == "webcam")
                    p.hasCam = true;
                else if (e.source == "screen")
                    p.hasScreen = true;
                else if (e.source == "mic")
                    p.hasAudio = true;
            }
            out.push_back(std::move(p));
        }
    }
    ui_.onPeers(std::move(out));
}

// =============================================================================
// 断线重连（设计文档 3.3 / 7）
// =============================================================================
void RoomClient::EnterReconnecting() {
    if (state_.load() == State::Closing) return;
    state_.store(State::Reconnecting);
    protoo_.Close();
    TeardownMedia();

    int attempt = ++reconnectAttempts_;
    if (attempt > opts_.reconnectMax) {
        LOGT(TAG, "重连超过上限 %d 次，放弃", opts_.reconnectMax);
        state_.store(State::Closing);
        EmitState("Failed", "重连超过上限 " + std::to_string(opts_.reconnectMax) +
                                " 次，请检查服务器地址后重试");
        return;
    }

    // 指数退避 1s→2s→4s→8s→15s(封顶) + ±500ms 抖动
    int delay = 1000 << std::min(attempt - 1, 4);
    if (delay > 15000) delay = 15000;
    delay += (std::rand() % 1000) - 500;

    LOGT(TAG, "连接断开：第 %d/%d 次重连，%.1fs 后重试（复用 peerId=%s）", attempt,
         opts_.reconnectMax, delay / 1000.0, peerId_.c_str());
    EmitState("Reconnecting", std::to_string(attempt) + "/" + std::to_string(opts_.reconnectMax));
    taskQueue_.PostDelayed(delay, [this]() { ConnectSignaling(); });
}

// 释放媒体对象（保留采集线程与轨道：重连后直接复用重新 Produce）
void RoomClient::TeardownMedia() {
    LOGT(TAG, "TeardownMedia: 开始拆除媒体对象...");
    {
        std::lock_guard<std::mutex> lock(consumersMutex_);
        for (auto& [id, e] : consumers_) {
            DetachSink(e.track.get(), e.stream.get());
            if (e.consumer) e.consumer->Close();
            if (e.stream) e.stream->Close();
        }
        consumers_.clear();
    }
    if (screenProducer_) {
        screenProducer_->Close();
        screenProducer_ = nullptr;
        screen_.Stop();
        camera_.SetEconomy(false);    // 屏幕流拆除后摄像头恢复全速
        pattern_.SetEconomy(false);
        LOGT(TAG, "TeardownMedia: 屏幕共享已关闭");
    }
    if (camProducer_) {
        camProducer_->Close();
        camProducer_ = nullptr;
        LOGT(TAG, "TeardownMedia: 摄像头 producer 已关闭");
    }
    if (localCamStream_) {
        // 先拆绑 sink 再销毁（轨道可能仍向 sink 回调 → UAF）
        if (camTrack_) {
            auto* vt = static_cast<webrtc::VideoTrackInterface*>(camTrack_.get());
            vt->RemoveSink(localCamStream_.get());
        }
        localCamStream_->Close();
        localCamStream_.reset();
        LOGT(TAG, "TeardownMedia: 本地预览流已关闭");
    }
    if (localScreenStream_) {
        localScreenStream_->Close();
        localScreenStream_.reset();
        LOGT(TAG, "TeardownMedia: 本端屏幕预览流已关闭");
    }
    if (micProducer_) {
        micProducer_->Close();
        micProducer_ = nullptr;
        LOGT(TAG, "TeardownMedia: 麦克风 producer 已关闭");
    }
    if (sendTransport_) {
        sendTransport_->Close();
        sendTransport_ = nullptr;
        LOGT(TAG, "TeardownMedia: sendTransport 已关闭");
    }
    if (recvTransport_) {
        recvTransport_->Close();
        recvTransport_ = nullptr;
        LOGT(TAG, "TeardownMedia: recvTransport 已关闭");
    }
    device_.reset();
    LOGT(TAG, "TeardownMedia: 完成");
}

// =============================================================================
// 会中命令（主线程入口 → 任务线程执行）
// =============================================================================
// =============================================================================
// 会中命令（主线程入口 → 任务线程执行）
// =============================================================================
// 麦克风"关闭"语义：closeProducer + 本地采集停止（麦克风设备释放）。
// 远端音频 consumer 随 producer 关闭（对端彻底无声），重开 = 新 producer。
void RoomClient::ToggleMic() {
    taskQueue_.Post([this]() {
        try {
            if (micProducer_) {
                // —— 关闭：远端流关 + 本地采集停 ——
                protoo_.Notify("closeProducer", {{"producerId", micProducer_->GetId()}});
                micProducer_->Close();
                micProducer_ = nullptr;
                mic_.Stop();
                audioSource_ = nullptr;
                micTrack_    = nullptr;
                micOff_      = true;
                LOGT(TAG, "麦克风已关闭（本地采集停止 + 远端流关闭）");
            } else if (micOff_) {
                // —— 重开：重启采集 + 新 producer ——
                if (!sendTransport_) {
                    LOGT(TAG, "麦克风重开失败: sendTransport 未就绪");
                    return;
                }
                audioSource_ = webrtc::scoped_refptr<media::PcmAudioSource>(
                    new webrtc::RefCountedObject<media::PcmAudioSource>());
                mic_.Start(audioSource_.get());
                micTrack_ = media::MediaEngine::Instance().CreateAudioTrack(audioSource_, "mic0");
                micProducer_ =
                    sendTransport_->Produce(this, micTrack_.get(), nullptr, nullptr, nullptr,
                                            json{{"source", "mic"}});
                micOff_ = false;
                LOGT(TAG, "麦克风已开启 (producer=%s)", micProducer_->GetId().c_str());
            }
            EmitMediaState();
        } catch (const std::exception& e) {
            LOGT(TAG, "麦克风切换失败: %s", e.what());
        }
    });
}

// 摄像头"关闭"语义：closeProducer + 本地采集停止（摄像头设备释放），
// 本地预览流同步关闭（格子变占位头像）。重开 = 重新采集 + 新 producer。
void RoomClient::ToggleCamera() {
    taskQueue_.Post([this]() {
        try {
            if (camProducer_) {
                // —— 关闭：远端流关 + 本地采集停 ——
                protoo_.Notify("closeProducer", {{"producerId", camProducer_->GetId()}});
                camProducer_->Close();
                camProducer_ = nullptr;
                if (localCamStream_) {
                    if (camTrack_) {
                        auto* vt = static_cast<webrtc::VideoTrackInterface*>(camTrack_.get());
                        vt->RemoveSink(localCamStream_.get());
                    }
                    localCamStream_->Close();
                    localCamStream_.reset();
                }
                camTrack_  = nullptr;
                camSource_ = nullptr;
                camera_.Stop();
                pattern_.Stop();
                camOff_ = true;
                LOGT(TAG, "摄像头已关闭（本地采集停止 + 远端流关闭）");
            } else if (camOff_) {
                // —— 重开：重启采集 + 新 producer + 本地预览 ——
                if (!sendTransport_) {
                    LOGT(TAG, "摄像头重开失败: sendTransport 未就绪");
                    return;
                }
                camSource_ = webrtc::scoped_refptr<media::LocalVideoSource>(
                    new webrtc::RefCountedObject<media::LocalVideoSource>(false));
                bool camOk = !opts_.usePattern && camera_.Start(opts_.cameraIndex, camSource_);
                if (!camOk) pattern_.Start(camSource_);
                camTrack_ = media::MediaEngine::Instance().CreateVideoTrack(camSource_, "cam0");
                camProducer_ =
                    sendTransport_->Produce(this, camTrack_.get(), nullptr, nullptr, nullptr,
                                            json{{"source", "webcam"}});
                // 共享屏幕中 → 新开的摄像头立即进入经济模式
                if (screenProducer_) {
                    camera_.SetEconomy(true);
                    pattern_.SetEconomy(true);
                }
                auto* track = static_cast<webrtc::VideoTrackInterface*>(camTrack_.get());
                if (track) {
                    localCamStream_ = render::RendererManager::Instance().CreateStream("本端");
                    if (localCamStream_) {
                        track->AddOrUpdateSink(localCamStream_.get(), webrtc::VideoSinkWants());
                        if (ui_.onLocalCam) ui_.onLocalCam(localCamStream_, opts_.displayName);
                    }
                }
                camOff_ = false;
                LOGT(TAG, "摄像头已开启 (producer=%s)", camProducer_->GetId().c_str());
            }
            EmitMediaState();
        } catch (const std::exception& e) {
            LOGT(TAG, "摄像头切换失败: %s", e.what());
        }
    });
}

void RoomClient::ToggleScreenShare() {
    taskQueue_.Post([this]() {
        if (screenProducer_) CloseScreenInternal();
        else PublishScreenInternal();
    });
}

void RoomClient::StartScreenShare(const media::ScreenTarget& target) {
    taskQueue_.Post([this, target]() {
        screenTarget_ = target;
        if (screenProducer_) {
            LOGT(TAG, "切换共享目标 → 重新发布");
            CloseScreenInternal();
        }
        PublishScreenInternal();
    });
}

void RoomClient::RestartIceManually() {
    taskQueue_.Post([this]() { RestartIceAll(); });
}

void RoomClient::PrintStats() {
    std::lock_guard<std::mutex> lock(consumersMutex_);
    const char* stateStr = "Unknown";
    switch (state_.load()) {
        case State::Idle:         stateStr = "Idle"; break;
        case State::Connecting:   stateStr = "Connecting"; break;
        case State::Joined:       stateStr = "Joined"; break;
        case State::Reconnecting: stateStr = "Reconnecting"; break;
        case State::Closing:      stateStr = "Closing"; break;
    }
    LOGT(TAG, "=== 状态: %s | 房间 %s | 成员 %zu | 远端流 %zu ===", stateStr,
         opts_.roomId.c_str(), peers_.size() + (state_.load() == State::Joined ? 1 : 0),
         consumers_.size());
    LOGT(TAG, "上行: mic=%s(关闭%d) cam=%s(关闭%d) screen=%s  SVC=%s", micProducer_ ? "on" : "off",
         (int)micOff_, camProducer_ ? "on" : "off", (int)camOff_,
         screenProducer_ ? "on" : "off", svcActive_.empty() ? "关" : svcActive_.c_str());
    for (auto& [id, e] : consumers_) {
        LOGT(TAG, "  consumer %s: peerId=%s source=%s kind=%s", id.c_str(), e.peerId.c_str(),
             e.source.c_str(), e.consumer ? e.consumer->GetKind().c_str() : "?");
    }
    DumpRecvStats();
}

void RoomClient::DumpRecvStats() {
    if (!recvTransport_) return;
    // 只提取 inbound-rtp 条目的关键字段（完整报告含证书 base64，会撑爆单行日志）
    try {
        std::lock_guard<std::mutex> lock(consumersMutex_);
        for (auto& [id, e] : consumers_) {
            if (!e.consumer || e.consumer->GetKind() != "video") continue;
            try {
                json st = e.consumer->GetStats();
                if (!st.contains("stats") || !st["stats"].is_array()) continue;
                for (auto& s : st["stats"]) {
                    if (s.value("type", "") != "inbound-rtp") continue;
                    LOGT(TAG,
                         "[recv-stats] %s: bytes=%lld pkts=%lld lost=%lld decoded=%lld "
                         "keyDecoded=%lld dropped=%lld size=%dx%d",
                         e.source.c_str(),
                         (long long)s.value("bytesReceived", 0LL),
                         (long long)s.value("packetsReceived", 0LL),
                         (long long)s.value("packetsLost", 0LL),
                         (long long)s.value("framesDecoded", 0LL),
                         (long long)s.value("keyFramesDecoded", 0LL),
                         (long long)s.value("framesDropped", 0LL),
                         s.value("frameWidth", 0), s.value("frameHeight", 0));
                }
            } catch (const std::exception& ex) {
                LOGT(TAG, "[recv-stats] %s: GetStats 失败: %s", e.source.c_str(), ex.what());
            }
        }
    } catch (...) {
    }
}

}  // namespace vm