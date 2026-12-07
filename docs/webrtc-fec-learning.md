# WebRTC FEC 学习路线（基于 D:\webrtc\src，m140，Windows 编译环境）

> 目标：打通"丢包 → FEC 生成 → 接收端恢复 → 统计反馈"整条链路的实验闭环。
> 三阶段：①进程内仿真（零网络编程）→ ②真实 P2P 链路 + 弱网注入 → ③落回产品。
> 视频 FEC 实验必须走 **P2P 直连**（mediasoup SFU 会吞掉视频 FEC 包，勿在其上调）。

---

## 阶段 0：源码地图（先读码，半天）

| 文件（D:\webrtc\src\ 下） | 内容 |
|---|---|
| `modules/rtp_rtcp/source/forward_error_correction.cc` | FEC 核心算法：ULPFEC=Reed-Solomon over GF(256)，FlexFEC=XOR |
| `modules/rtp_rtcp/source/ulpfec_generator.cc` / `flexfec_sender.cc` | 发送端 FEC 包生成（RED 封装、行/列交织） |
| `modules/rtp_rtcp/source/ulpfec_receiver.cc` / `flexfec_receiver.cc` | 接收端丢包恢复 |
| `modules/video_coding/media_optimization.cc` | 视频**发送端决策**：按 RTCP 丢包反馈算保护因子/FEC 码率 |
| `modules/audio_coding/audio_network_adaptor/` | 音频 FEC 决策（opus inband FEC 的开关/强度自适应） |
| `video/end_to_end_tests/fec_tests.cc` | 官方 FEC 端到端测试用例（阶段 1 的模板） |

关键事实速查：
- ULPFEC/RED：P2P SDP 自动协商（`video/red` + `video/ulpfec`），默认开启，冗余量随丢包自适应
- FlexFEC：必须 field trial `WebRTC-FlexFEC-03/Enabled/`，SDP 带 `video/flexfec-03`
- FEC 与 NACK 分工：FEC 前向即时恢复（不等 RTT），NACK 重传救 RTT 内丢包，两者并存

---

## 阶段 1：进程内仿真（推荐在 WSL Ubuntu 里跑 Linux 版，无 GUI 依赖）

### 1.1 原理

webrtc 自带 `NetworkEmulationManager`（仿真网络：带宽/延迟/丢包可编程）+ frame generator
（仿真采集），整个"发送→弱网→接收→统计"闭环在一个进程里，不写任何 socket 代码。

### 1.2 第一步：跑现成的官方 FEC 用例（零代码）

```bash
# Windows（Git Bash/CMD）或 WSL：
cd D:\webrtc\src        # WSL: cd /mnt/d/webrtc/src （建议在 WSL 里单独 gn gen out/Linux）
ninja -C out\Default video_engine_tests
# gtest 列出 FEC 相关用例
out\Default\video_engine_tests.exe --gtest_list_tests | findstr /i fec
# 挑一个跑
out\Default\video_engine_tests.exe --gtest_filter="*Fec*"
```

`fec_tests.cc` 里的用例本身就是"仿真网络 + 不同丢包率 + 断言恢复数"的模板，
直接读它的写法就掌握了全部 API。

### 1.3 第二步：写自己的 FEC 仿真程序（改参数做对比实验）

在源码树里新建 `examples/fec_sim/`，仿照 `fec_tests.cc` 的骨架：

```
// examples/fec_sim/BUILD.gn （仿照 video/BUILD.gn 里 video_engine_tests 的写法）
import("//webrtc.gni")
rtc_executable("fec_sim") {
  sources = [ "main.cc" ]
  deps = [
    "//api:video_api", "//api/task_queue:default_task_queue_factory",
    "//modules/video_capture", "//modules/rtp_rtcp",
    "//test:test_support", "//test:run_tests", "//test:video_test_common",
    "//call", "//modules/audio_processing", "//media:rtc_media_base",
  ]
}
```

main.cc 骨架（API 细节以 `fec_tests.cc` + `test/network/emulated_network_manager.h` 为准）：

```cpp
#include "test/network/emulated_network_manager.h"
#include "test/frame_generator_capturer.h"
#include "api/call/transport.h"  // SendStream 用 Call API

// 1) 建仿真网络：节点A --[带宽/丢包]--> 节点B
webrtc::test::EmulatedNetworkNodeConfigBuilder builder;
webrtc::test::EmulatedNetworkConfig cfg;
cfg.link_capacity = webrtc::DataRate::KilobitsPerSec(1000);
cfg.loss_rate = 0.10;              // ← 丢包率，实验矩阵在这改
auto* sender_node = webrtc::test::EmulatedNetworkNode::Create(builder.Build(cfg));
auto* receiver_node = webrtc::test::EmulatedNetworkNode::Create(builder.Build(cfg));
// end_points 绑定节点，VideoSendStream 的 Transport 接 sender_node，
// VideoReceiveStream 接 receiver_node（仿 fec_tests.cc 的 Connect() 写法）

// 2) Call + VideoSendStream（frame_generator_capturer 造 I420 帧，无需摄像头）
//    VideoReceiveStream（收到后解码计数）
// 3) 每 500ms 打一次 GetStats：
//    outbound-rtp: fec_packets_sent
//    inbound-rtp : fec_packets_received / fec_packets_recovered / packets_lost
// 4) 循环：改 cfg.loss_rate 重跑，导出 CSV 对比
```

编译运行：

```bash
ninja -C out\Default fec_sim
out\Default\fec_sim.exe            # RTC_LOG 走 stderr，重定向到文件
```

### 1.4 阶段 1 的实验矩阵

| 丢包率 | 期望观察 |
|---|---|
| 0% | fec_packets_sent ≈ 0（无丢包不加冗余） |
| 5% | FEC 包开始出现，recovered ≈ 丢包数 |
| 10% | 冗余加大（protection factor 上升），recovered/丢包 ≈ 90%+ |
| 25%+ | ULPFEC 恢复率下降（冗余上限 100%，超 RS 距离能力） |

### 1.5 WSL 说明

WSL Ubuntu 里可以完整跑阶段 1（编 Linux 版、跑 gtest、无 GUI 依赖）；
WSL 里没有摄像头，**不能**用于阶段 2 的 peerconnection_client。

---

## 阶段 2：真实 P2P 链路 + 真实弱网（Windows/Windows）

> 拓扑：`peerconnection_server` = 纯信令中转（8888/TCP）；两 client 媒体 UDP 直连，
> FEC 包不被任何中间人解析。弱网注入用 clumsy（WinDivert，管理员权限）。
> **单向发流即可**：发送端需摄像头，接收端无需摄像头（answer 自动 recvonly），
> clumsy 装在发送端拦 A→B 的 UDP，效果在接收端看（inbound stats 也是收端字段）。

### 2.1 编译

```bash
cd D:\webrtc\src
ninja -C out\Default peerconnection_client peerconnection_server
# 产物: out\Default\peerconnection_client.exe / peerconnection_server.exe
```

### 2.2 改三处代码（examples\peerconnection\client\，改完重编 client）

**① field trial 开关（main.cc 的 main() 开头）**

```cpp
webrtc::field_trial::InitFieldTrialsFromString("WebRTC-FlexFEC-03/Enabled/");
// 只想测 ULPFEC 时传 ""（ULPFEC 默认开，不需要 trial）
```

**② SDP 摘除 FEC 做 on/off 对比（conductor.cc，CreateOffer 的 OnSuccess 里、SetLocalDescription 前）**

```cpp
static std::unique_ptr<webrtc::SessionDescriptionInterface> StripFec(
    std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
  std::istringstream in(desc->description());
  std::string line, out;
  while (std::getline(in, line)) {
    if (line.find("ulpfec")     != std::string::npos) continue;
    if (line.find("flexfec-03") != std::string::npos) continue;
    if (line.find(" red/")      != std::string::npos) continue;
    if (line.find("apt=")       != std::string::npos) continue;
    out += line + "\r\n";
  }
  webrtc::SdpParseError err;
  return webrtc::CreateSessionDescription(desc->GetType(), out, &err);
}
```

**③ 周期打印 FEC 统计（conductor.cc，观测核心）**

```cpp
void Conductor::StatsDump() {
  pc_->GetStats(webrtc::RTCStatsCollectorCallback::Create(
      [](rtc::scoped_refptr<const webrtc::RTCStatsReport> report) {
        for (auto& s : report->GetStatsOfType<webrtc::RTCOutboundRTPStreamStats>())
          if (*s->kind == "video")
            RTC_LOG(LS_INFO) << "[发送] fec_packets_sent=" << *s->fec_packets_sent;
        for (auto& s : report->GetStatsOfType<webrtc::RTCInboundRTPStreamStats>())
          if (*s->kind == "video")
            RTC_LOG(LS_INFO) << "[接收] fec_recv=" << *s->fec_packets_received
                             << " recovered=" << *s->fec_packets_recovered
                             << " lost=" << *s->packets_lost
                             << " nack=" << *s->nack_count;
      }));
}
// 触发点：OnFrame 里计数满 150 帧调一次即可；输出走 stderr → bat 重定向。
```

### 2.3 部署与启动（192.168.1.10=机器A发流端，192.168.1.23=机器B收流端）

```bash
# 机器A
peerconnection_server.exe                      # 显示 listening on 8888
peerconnection_client.exe --server=127.0.0.1 --autoconnect --autocall > a.log 2>&1
# 机器B（先连，等 A 呼叫）
peerconnection_client.exe --server=192.168.1.10 --autoconnect > b.log 2>&1
```

- `--autoconnect` 自动连信令；`--autocall` 自动呼叫列表第一个 peer
- 手动等价：两 client 各点 **Connect** → 左侧列表选对方 → **Create call**
- 成功标志：B 的窗口出现 A 的实时画面（媒体 UDP 直连，不经 server）
- 防火墙：放行 8888/TCP，首次运行 client 弹窗时点允许
- **摄像头只需要发送端有**：接收端无摄像头时 `AddTracks()` 不加视频轨，
  answer 自动降级 `recvonly`，照常收流解码渲染（本地预览黑屏属正常）；
  音频轨双方默认都有，双向互通，不影响实验

### 2.4 弱网注入（clumsy，装在机器A=发流端）

1. 下载 clumsy（WinDivert 实现，**必须管理员运行**）
2. 设置：

| 控件 | 值 |
|---|---|
| Filter | `outbound and udp and ip.DstAddr == 192.168.1.23` |
| 动作 | **Drop** |
| Probability | 5% → 10% → 20% 逐档 |
| 点 Start | 生效 |

只拦 A→B 的 UDP 媒体包；信令（TCP 8888）和 B→A 反向流量不受影响。

**单机双 client 变体**（没有第二台机器时）：两个 client 都跑本机，
Filter 改为 `udp and !udp.Port == 53`（拦全部本机 UDP、放行 DNS），
两边画面都受损但照常观测 FEC 恢复。

### 2.5 看效果（三层）

**① 肉眼**

| 丢包率 | FEC 关 | FEC 开 |
|---|---|---|
| 0% | 流畅 | 流畅 |
| 5-10% | 花屏/卡顿（NACK 部分挽救） | 基本流畅（前向即时恢复） |
| 20% | 长时间冻结 | 仍出帧，轻微损伤 |

**② stats 数字（步骤 2.2③）**

- FEC 关：`fec_recv=0`，丢包全在 `lost`，靠 `nack` 计数
- FEC 开：发端 `fec_packets_sent` 增长；**收端 `recovered>0` = FEC 真的救回了包**（核心指标）
- 自适应：丢包率逐档上调，`fec_packets_sent/秒` 应明显上升（protection factor 自适应）

**③ Wireshark（可选，看包）**

机器 B 抓 UDP → Statistics → RTP → Stream Analysis：
FEC 开启时同 SSRC 每秒包数比关闭时多 30%-100%（多出来的即 FEC/RED 包）。

### 2.6 实验矩阵

| 实验 | 配置 | 看什么 |
|---|---|---|
| 1 | 丢包 0/5/10/20% × FEC 开 | recovered 曲线、FEC 包占比自适应 |
| 2 | 同上 × FEC 关（SDP munge） | 花屏程度、nack vs lost → FEC/NACK 分工 |
| 3 | field trial 开 FlexFEC | 同丢包下 ULPFEC vs FlexFEC 的 recovered（FlexFEC 无 RED 开销） |
| 4 | 丢包 5% + clumsy 加 Lag 50ms | 高 RTT 下 NACK 效率下降 → 更凸显 FEC 价值 |

> 实验 3 注意：两端都要编进 field trial（同一个 exe 没问题）；FlexFEC 与 ULPFEC 不要同时开。

---

## 阶段 3：落回产品（video_meeting / SFU 场景）

1. **音频（已就绪）**：opus inband FEC（`audioFec=1` + DTX）客户端已默认开，
   mediasoup 音频透传无碍，真机弱网可直接受益。
2. **视频 FEC 的 SFU 矛盾（重要结论）**：mediasoup 终结 RTP（要解析每个包做 RTX 重写/pacer），
   ULPFEC/FlexFEC 包对它是未知 payload → **直接丢弃**。所以：
   - P2P 场景（1v1 直连）：视频 FEC 可用，按阶段 2 结论开启
   - SFU 场景：除非 SFU 实现支持 FEC 透传/再生，否则视频 FEC 无效
3. **继续深入的方向**：
   - 精读 `forward_error_correction.cc`：RS 码的生成矩阵、包分组（每 48 包一组）、恢复流程
   - 改 `media_optimization.cc` 的保护因子策略做 A/B（激进/保守 FEC）对比 recovered 与总码率
   - FlexFEC 的行/列交织（`flexfec_sender.cc`）在突发丢包（clumsy 模拟 burst drop）下的表现差异
   - 音频侧：读 `audio_network_adaptor` 的决策树（丢包率/带宽→FEC 开关与 DTX）

---

## 附录：速查表

| 项 | 值 |
|---|---|
| field trial：FlexFEC | `WebRTC-FlexFEC-03/Enabled/` |
| ULPFEC/RED | 默认开启，SDP 自动协商，无 trial |
| 发端 stats | `RTCOutboundRTPStreamStats.fec_packets_sent` |
| 收端 stats | `RTCInboundRTPStreamStats.fec_packets_received` / `.fec_packets_recovered` |
| 与 NACK 对比 | `nack_count`、`packets_lost`、`recovered` 三者关系是理解分工的关键 |
| 编译 target | `video_engine_tests`（阶段1）、`peerconnection_client` / `peerconnection_server`（阶段2） |
| 弱网工具 | 阶段1 NetworkEmulationManager（代码内）；阶段2 clumsy（Windows）/ netem（Linux） |
| mediasoup SFU | 不支持视频 FEC 转发（终结 RTP），视频 FEC 实验勿挂 SFU |
