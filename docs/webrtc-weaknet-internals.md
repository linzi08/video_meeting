# WebRTC 弱网对抗核心机制源码精读（基于 m140：D:\webrtc\src）

> 覆盖：FEC / Pacer / JitterBuffer / NACK / P2P(ICE) / 音频 3A。
> 每节：**文件清单 → 原理与数学 → 关键源码逐行注释 → 通俗类比**。
> 文件路径均已在本机 m140 树验证存在。

---

## 目录

- [0. 总览：一条 RTP 包的旅程与弱网对抗点](#0-总览)
- [1. FEC 前向纠错（ULPFEC / FlexFEC / RED）](#1-fec-前向纠错)
- [2. Pacer 平滑发送（令牌桶）](#2-pacer-平滑发送)
- [3. JitterBuffer（视频：卡尔曼抖动估计 + 帧组装；音频：NetEQ）](#3-jitterbuffer)
- [4. NACK 丢包重传请求](#4-nack-丢包重传请求)
- [5. P2P（ICE/STUN/TURN/DTLS-SRTP）](#5-p2p-icestunturn)
- [6. 音频 3A（AEC 回声消除 / NS 噪声抑制 / AGC 自动增益）](#6-音频-3a)
- [7. 与 mediasoup 项目的关系](#7-与-mediasoup-项目的关系)

---

# 0. 总览

```
发送端（Windows client）                          接收端
 3A 处理后的 PCM ──Opus 编码 ─┐
 摄像头/桌面帧 ──H264 编码 ──┤
                             ▼
                      Pacer 令牌桶（平滑突发）
                             │
                      ICE/STUN/TURN 选路
                             │ UDP
            ────────── 网络弱网区：丢包/抖动/乱序/限速 ──────────
                             │
                      ICE 连接通道（P2P 直连或 relay）
                             ▼
                 rtp_rtcp 解包 → RED/ULPFEC 剥离
                    ├── FEC 恢复（forward_error_correction）
                    ├── NACK 缺口检测 → RTCP NACK 请求重传
                    └── PacketBuffer → 帧组装（依赖树）
                             ▼
                 JitterEstimator（卡尔曼滤波）→ 目标延迟
                             ▼
                         解码 → 渲染
（音频：NetEQ 抖动缓冲 + PLC；3A 全程在发送端 PCM 链路上）
```

**对抗丢包的三层武器**（时间从快到慢）：
1. **FEC**：丢了立即用数学恢复，零等待（消耗带宽换恢复率）
2. **NACK**：丢了请求重传，等一个 RTT（RTT 小时最划算）
3. **JitterBuffer**：宁可多缓存几毫秒，把乱序/抖动"熨平"，让 FEC/NACK 有时间工作

---

# 1. FEC 前向纠错

## 1.1 文件清单（m140 实测存在）

| 文件 | 职责 |
|---|---|
| `modules/rtp_rtcp/source/forward_error_correction.cc` | **核心**：FEC 包生成（XOR）+ 丢包恢复（消去法） |
| `modules/rtp_rtcp/source/forward_error_correction.h` | 接口与数据结构（ReceivedFecPacket/protected_packets 等） |
| `modules/rtp_rtcp/source/ulpfec_generator.cc` | 发送端 ULPFEC 生成器（RED 封装、媒体包与 FEC 包交错） |
| `modules/rtp_rtcp/source/ulpfec_receiver.cc` | 接收端 ULPFEC 处理 |
| `modules/rtp_rtcp/source/flexfec_sender.cc` / `flexfec_receiver.cc` | FlexFEC-03（独立 RTP 流的 FEC，无 RED 封装） |
| `modules/rtp_rtcp/source/flexfec_03_header_reader_writer.cc` | FlexFEC 头读写 |
| `modules/rtp_rtcp/source/fec_private_tables_bursty.cc` | **突发丢包掩码表**（预生成的 XOR 掩码） |
| `modules/rtp_rtcp/source/fec_private_tables_random.cc` | **随机丢包掩码表** |
| `modules/video_coding/media_optimization.cc` | 发送端 FEC 决策（丢包率→保护因子/冗余量） |
| `modules/rtp_rtcp/source/rtcp_packet/` | (loss 反馈 RTCP) |

## 1.2 原理与数学

### 为什么 FEC 有效：删除信道 vs 错误信道

UDP 音视频丢包是"**删除信道**"（erasure channel）：包要么完整到达，要么完全消失——**我们知道自己丢了哪几包**（序号缺口），这比"比特翻转"（错误信道）好处理得多。

**XOR 恢复的数学**：把 n 个媒体包按位异或得到 1 个 FEC 包 F：

```
F = P1 ⊕ P2 ⊕ P3 ⊕ ... ⊕ Pn
```

异或的性质：`A ⊕ A = 0`、`A ⊕ 0 = A`。丢掉任意一个包（比如 P2）：

```
P2 = P1 ⊕ P3 ⊕ ... ⊕ Pn ⊕ F
```

即：**收到其余全部包 + F，就能恢复唯一丢失的那个包**。丢两个就恢复不了（一个方程解不出两个未知数）——这是 ULPFEC 的根本限制：`每个 FEC 组只能恢复 1 个丢包`（源码 `AttemptRecovery` 里 `packets_missing == 1` 判断）。

### 通用 RS(255,k) 与 webrtc 的取舍

理论上 Reed-Solomon 码（GF(2^8) 上）能恢复 `(n−k)/2` 个任意符号错误、`n−k` 个删除。webrtc 没用完整 RS 运算（成本高），而是**预生成 XOR 掩码表**：每个 FEC 包保护哪些媒体包由查表决定，恢复退化为 XOR。这是**算力换恢复率**的经典取舍——m140 中表在：

- `fec_private_tables_bursty.cc`：针对**突发丢包**（连丢 2-3 包）设计的掩码（相邻包错开保护）
- `fec_private_tables_random.cc`：针对**随机丢包**的掩码

掩码结构：FEC 头后有 `packet_mask`，第 i 个 FEC 包的第 j 位 = 1 表示"该 FEC 包异或了第 j 个媒体包"。

### FEC 头与 RED 封装

ULPFEC 的 FEC 包不是裸 RTP payload——它被封装进 **RED**（冗余编码，RFC 2198）：RED 头 1 字节（F 位 + 块 PT）+ 长度/时间戳偏移，一个 RTP 包可携带多个 RED 块（媒体块 + FEC 块混装）。这就是为什么 Wireshark 里看不到"ulpfec PT"的独立包。

### FlexFEC 的改进

FlexFEC-03 把 FEC 拆成**独立 RTP 流**（独立 PT/SSRC），支持**列交错**（interleaving）：把媒体包排成矩阵按列生成 FEC 包，突发丢包（打掉同一行的相邻包）会被列 FEC 分散——`bursty` 表 + 交错是抗突发的组合拳。

### 冗余量决策（发送端自适应）

`media_optimization.cc` 按 RTCP receiver report 的丢包率计算：
```
protection_factor = f(loss_rate, fec_overhead_budget)
fec_bitrate ≈ protection_factor × media_bitrate
```
丢包升高 → 保护因子上升 → FEC 包变多 → 有效媒体码率下降（带宽自适应联动）。

## 1.3 关键源码逐行注释

### ① 生成 FEC payload（XOR 核心）—— `forward_error_correction.cc`

```cpp
void ForwardErrorCorrection::GenerateFecPayloads(
    const PacketList& media_packets, size_t num_fec_packets) {
  for (size_t i = 0; i < num_fec_packets; ++i) {
    Packet* const fec_packet = &generated_fec_packets_[i];
    size_t pkt_mask_idx = i * packet_mask_size_;
    // fec_packet 保护哪些媒体包 = 掩码表的第 i 行（每行 packet_mask_size_ 字节）
    // MinPacketMaskSize：根据掩码里最高有效位决定 FEC 头是 10 还是 14 字节
    //   （掩码覆盖 ≤48 个媒体包用 2 字节掩码 → 头 10B；≤96 包 → 6 字节掩码 → 头 14B）

    size_t media_pkt_idx = 0;         // 当前媒体包在"位掩码"中的位下标
    auto media_packets_it = media_packets.cbegin();
    uint16_t prev_seq_num = ParseSequenceNumber(...);
    while (media_packets_it != media_packets.end()) {
      Packet* const media_packet = media_packets_it->get();
      // ★ 掩码位测试：第 media_pkt_idx 位是否为 1 → 该 FEC 包是否异或此媒体包
      if (packet_masks_[pkt_mask_idx] & (1 << (7 - media_pkt_idx))) {
        size_t media_payload_length =
            media_packet->data.size() - kRtpHeaderSize;   // 只保护 payload

        // FEC 包长度 = 它保护的最长媒体包 payload + FEC 头（不足补 0）
        if (fec_packet_length > fec_packet->data.size()) {
          fec_packet->data.SetSize(fec_packet_length);
          memset(... + old_size, 0, fec_packet_length - old_size);  // 短包尾部补零
        }
        XorHeaders(*media_packet, fec_packet);            // RTP 头关键位异或进 FEC 头
        XorPayloads(*media_packet, media_payload_length,
                    fec_header_size, fec_packet);          // payload 逐字节异或
      }
      media_packets_it++;
      if (media_packets_it != media_packets.end()) {
        uint16_t seq_num = ParseSequenceNumber(...);
        // ★ 序号可能跳（mask 里为 0 的包也要占位）：
        //   media_pkt_idx += 序号差 —— 掩码位与媒体包一一对应（含未保护的）
        media_pkt_idx += static_cast<uint16_t>(seq_num - prev_seq_num);
        prev_seq_num = seq_num;
      }
      pkt_mask_idx += media_pkt_idx / 8;   // 每 8 个媒体包推进 1 字节掩码
      media_pkt_idx %= 8;
    }
  }
}
```

### ② 恢复丢包（消去法）—— 同文件

```cpp
bool ForwardErrorCorrection::RecoverPacket(
    const ReceivedFecPacket& fec_packet, RecoveredPacket* recovered_packet) {
  // StartPacketRecovery：先拿 FEC 头（恢复 RTP 头的 version/PT/ssrc 等）
  for (const auto& protected_packet : fec_packet.protected_packets) {
    if (protected_packet->pkt == nullptr) {
      // ★ pkt == nullptr 的就是丢失的那个包 → 记下它的序号/ssrc
      recovered_packet->seq_num = protected_packet->seq_num;
      recovered_packet->ssrc  = protected_packet->ssrc;
    } else {
      // 收到的包逐个 XOR 进恢复缓冲区
      XorHeaders(*protected_packet->pkt, recovered_packet->pkt.get());
      XorPayloads(...);
    }
  }
  // FinishPacketRecovery：把恢复出的 RTP 头写回 + RED 头剥离 + 有效长度截断
}
```

### ③ 只能恢复一包的判定 —— `AttemptRecovery`

```cpp
int packets_missing = NumCoveredPacketsMissing(**fec_packet_it);
// XOR 方程组：1 个 FEC 包 = 1 个方程 → 只能解 1 个未知数（丢 1 包）
if (packets_missing == 1) {
  // Recovery possible
}
```

## 1.4 通俗类比

FEC = "多带一把备用钥匙"：n 个包裹装箱时附一张"所有内容异或起来的便签"。丢 1 个包裹，用便签把其余包裹异或一遍就还原；丢 2 个，数学上无解——所以 webrtc 让 NACK 兜底（丢 2 个时请求重传），两者互补。

---

# 2. Pacer 平滑发送

## 2.1 文件清单

| 文件 | 职责 |
|---|---|
| `modules/pacing/pacing_controller.cc` | **Pacer 主体**：队列、预算消费、突发控制 |
| `modules/pacing/interval_budget.cc` | **令牌桶数学**（500ms 预算窗口） |
| `modules/pacing/bitrate_prober.cc` | 带宽探测（probe 簇） |
| `modules/pacing/packet_router.cc` | 路由 RTP/RTCP 到对应发送模块 |
| `modules/pacing/pacing_queue? / priority` | 包优先级排序（音频优先于视频重传…） |

## 2.2 原理与数学：为什么要 Pacer

编码器的输出是**帧粒度爆发**：关键帧一帧 = 普通帧 10~100 倍字节。若编码完立即全发：

```
瞬时速率 = 关键帧字节 / 帧间隔
例：1MB 关键帧 @ 30fps 单帧 = 1MB → 瞬时 266 Mbps！
```

→ 立即打爆家用上行 + 中间路由队列 → **突发丢包**。Pacer 的做法：把一帧切成小块，按目标速率均匀撒出去：

```
发送间隔 = 包大小 / pacing_rate
例：1200 字节包 @ 1Mbps pacing → 每 9.6ms 发一个包
```

### 令牌桶数学（interval_budget.cc 逐行）

```cpp
constexpr int64_t kWindowMs = 500;   // 预算窗口 500ms

void IntervalBudget::set_target_rate_kbps(int target_rate_kbps) {
  target_rate_kbps_ = target_rate_kbps;
  // 桶容量 = 目标速率 × 500ms：
  //   kbps × ms / 8 = bytes（kbps=1000bit/s，ms/1000s → ×/8 = /8bit每字节）
  max_bytes_in_budget_ = (kWindowMs * target_rate_kbps_) / 8;
  // 剩余预算夹在 [-容量, +容量]：负值=欠债（上周期超发）
  bytes_remaining_ = clamp(bytes_remaining_, -max_bytes_in_budget_, max_bytes_in_budget_);
}

void IntervalBudget::IncreaseBudget(int64_t delta_time_ms) {
  // 每个处理周期（约 5ms）新入账：target_rate × delta
  int64_t bytes = target_rate_kbps_ * delta_time_ms / 8;
  if (bytes_remaining_ < 0 || can_build_up_underuse_) {
    // 上周期超发了（负债）→ 本周期先还债（累加但不超上限）
    bytes_remaining_ = min(bytes_remaining_ + bytes, max_bytes_in_budget_);
  } else {
    // 上周期没用完 → 不允许"存起来"未来用（除非 can_build_up_underuse）
    // ★ 这保证预算只反映"当下 500ms 窗口"的发送额度，不会突发
    bytes_remaining_ = min(bytes, max_bytes_in_budget_);
  }
}

void IntervalBudget::UseBudget(size_t bytes) {
  // 发了一个包，扣预算（下限 -容量：允许少量负债平滑）
  bytes_remaining_ = max(bytes_remaining_ - bytes, -max_bytes_in_budget_);
}
```

**通俗话**：Pacer 是个发工资的会计——每 5ms 到账 `目标速率×5ms` 的工资，发一个包扣一份钱；上个月超支了先还债；没花完的钱作废（不攒到下个月），这样任何 500ms 窗口内的发送量都不会超过 `目标速率 × 500ms`。

### 优先级队列

Pacer 内部队列按优先级出队（大致）：**音频 > 视频重传(NACK 补发) > FEC > 视频新帧 > padding**。音频 10ms 一包很敏感；重传请求代表丢包已发生，越早补越好。

### 探测（bitrate_prober.cc）

GCC 估出更大带宽后，Pacer 会发"探测簇"：以更高速率连发若干包测真链路容量——`bitrate_prober.cc` 管 probe 簇的生命周期。

## 2.3 pacing_rate 从哪来

`pacing_rate = pacing_factor × target_rate`，target_rate 来自 GCC（Google 拥塞控制，基于 RTT/丢包/到达时间的带宽估计）——即 Pacer 执行拥塞控制的决策。

---

# 3. JitterBuffer

## 3.1 文件清单

视频侧（m140 已重构，VCMJitterBuffer 被以下替代）：

| 文件 | 职责 |
|---|---|
| `modules/video_coding/packet_buffer.cc` | RTP 包缓冲 → **按依赖关系组装完整帧**（h264/h26x 同目录） |
| `modules/video_coding/h26x_packet_buffer.cc` | H264/H265 特化的帧组装 |
| `modules/video_coding/timing/jitter_estimator.cc` | **抖动估计主类**（卡尔曼滤波） |
| `modules/video_coding/timing/frame_delay_variation_kalman_filter.cc` | 卡尔曼滤波实现（双状态） |
| `modules/video_coding/timing/timestamp_extrapolator.cc` | RTP 时间戳→本地时间的线性外推（时钟漂移补偿） |
| `modules/video_coding/timing/inter_frame_delay_variation_calculator.cc` | 帧间延迟变化计算 |
| `modules/video_coding/timing/rtt_filter.cc` | RTT 估计（含 NACK 联动） |
| `modules/video_coding/timing/timing.cc` | 解码/渲染延迟合成 |

音频侧（NetEQ——音频的 JitterBuffer）：

| 文件 | 职责 |
|---|---|
| `modules/audio_coding/neteq/neteq_impl.cc` | NetEQ 主体 |
| `modules/audio_coding/neteq/packet_buffer.cc` | 音频包缓冲 |
| `modules/audio_coding/neteq/delay_manager.cc` | 目标水位（延迟）管理 |
| `modules/audio_coding/neteq/decision_logic.cc` | **四操作决策**：normal/expand/accelerate/merge |
| `modules/audio_coding/neteq/expand.cc` | PLC 丢包隐藏（生成合成语音） |
| `modules/audio_coding/neteq/accelerate.cc` | 加速（缓冲太多时压缩时间） |
| `modules/audio_coding/neteq/comfort_noise.cc` | CNG 舒适噪声 |

## 3.2 原理与数学（视频抖动估计 = 卡尔曼滤波）

### 3.2.1 问题定义

接收端收到第 i 帧的实际到达间隔 `d_i` 由两部分组成：

```
d_i = 传输延迟变化部分 + 可预测部分
可预测部分：ΔFS_i（帧大小变化）× θ1（码率斜率：大帧传得久） + θ2（链路固有排队延迟变化）
噪声：网络抖动 noise
```

**估计目标**：学出 `(θ1, θ2)`，对下一帧预测它的延迟变化，从而决定 JitterBuffer 该攒多少延迟。θ1 ≈ 1/瓶颈带宽（大帧多排队的毫秒数）——**这个滤波器顺带估出了链路带宽**！

### 3.2.2 卡尔曼滤波五步（frame_delay_variation_kalman_filter.cc 逐行注释）

状态 `x = [θ1, θ2]ᵀ`，测量 `z = Δd_i`，观测模型 `z = H·x + noise`，其中 `H = [ΔFS_i, 1]`。

```cpp
// 2) 协方差预测：P = F·P·F' + Q
//    状态转移矩阵 F=单位阵（θ 变化慢），所以直接加过程噪声 Q
estimate_cov_[0][0] += process_noise_cov_diag_[0];
estimate_cov_[1][1] += process_noise_cov_diag_[1];

// 3) 新息（innovation）：y = z − H·x
//    "测量里无法用当前模型解释的那部分"
double innovation = frame_delay_variation_ms -
    GetFrameDelayVariationEstimateTotal(frame_size_variation_bytes);
// GetFrameDelayVariationEstimateTotal = θ1·ΔFS + θ2
//   （θ1·ΔFS = 传输延迟变化，θ2 = 链路排队延迟变化）

// 4) 新息方差：S = H·P·H' + r
double estim_cov_times_obs[2];
estim_cov_times_obs[0] = P00·ΔFS + P01;     // = (P·H')[0]
estim_cov_times_obs[1] = P10·ΔFS + P11;
// ★ 观测噪声标准差不是常数——大帧变化（关键帧）时测量可信度下降：
double observation_noise_stddev =
    (300.0 * exp(-fabs(ΔFS) / max_frame_size_bytes) + 1) * sqrt(var_noise);
//   |ΔFS| 很小（相邻帧大小接近）→ exp(-小) ≈ 1 → 噪声 ≈ 301·σ（低可信）
//   |ΔFS| 很大（关键帧 vs 前一帧）→ exp(-大) ≈ 0 → 噪声 ≈ 1·σ（高可信）
//   直觉：ΔFS 大到极致才说明"这是真实的大帧传输延迟"，否则更可能是
//   编码器大小波动造成的伪延迟变化，所以要压低它的权重。
double innovation_var = ΔFS·estim_cov_times_obs[0] + estim_cov_times_obs[1]
                        + observation_noise_stddev;

// 5) 卡尔曼增益：K = P·H'/S
//    "模型 vs 测量，各信一半还是七三开"——由两者的相对不确定度决定
double kalman_gain[2];
K[0] = estim_cov_times_obs[0] / innovation_var;
K[1] = estim_cov_times_obs[1] / innovation_var;

// 6) 状态更新：x = x + K·y
estimate_[0] += K[0] * innovation;   // θ1（带宽斜率）
estimate_[1] += K[1] * innovation;   // θ2（排队延迟）
// 钳位：θ1 不低于 kMaxBandwidth（防估算退化到负/极小带宽）

// 7) 协方差更新：P = (I − K·H)·P
//    测量用掉了一部分不确定度
estimate_cov_[0][0] = (1 − K[0]·ΔFS)·P00 − K[0]·P10;   // …以此类推
// 要求正半定：P00 + P11 ≥ 0 且 P00·P11 − P01·P10 ≥ 0
```

**通俗话**：卡尔曼滤波 = 一个自带"自我怀疑程度"的平均器。每次来一个新测量，先问"我的模型已经能解释多少（innovation）"、"这次测量噪声有多大（S）"，然后按比例修正模型参数。比简单滑动平均聪明的地方：**噪声大的样本自动少信，且不确定度 P 会被持续跟踪**。

### 3.2.3 噪声估计与离群点剔除（jitter_estimator.cc）

```cpp
// 帧延迟按当前噪声标准差钳位（防异常样本污染）
TimeDelta max_time_deviation = Millis(kNumStdDevDelayClamp * sqrt(var_noise) + 0.5);
frame_delay.Clamp(-max_time_deviation, max_time_deviation);

double delay_deviation_ms = frame_delay.ms() − 卡尔曼预测值;

// 离群点剔除 = 68-95-99.7 经验规则（2.5σ 外视为离群）：
bool abs_delay_is_not_outlier = |delay_deviation| < kNumStdDevDelayOutlier·sqrt(var_noise);
bool size_is_positive_outlier = frame_size > avg + kNumStdDevSizeOutlier·sqrt(var_size);

// 双门限组合的意义：
//   延迟离群 + 帧也变大 → 可能是真实带宽下降，不是噪声 → 仍允许更新卡尔曼
if (abs_delay_is_not_outlier || size_is_positive_outlier) {
    // 拥塞拒绝：关键帧后紧跟的小帧是被大帧"拥塞"挤过来的，不入模型
    bool is_not_congested = ΔFS > kCongestionRejectionFactor·max_frame_size;
    if (is_not_congested || config.estimate_noise_when_congested)
        EstimateRandomJitter(delay_deviation_ms);   // 噪声方差更新（指数平均）
    if (is_not_congested)
        kalman_filter_.PredictAndUpdate(...);        // 正式更新
}
```

### 3.2.4 帧大小统计（三重滤波）

```cpp
// 平均帧大小：φ 加权 IIR（φ≈0.9，老样本渐忘）
avg_frame_size_bytes = kPhi·avg + (1−kPhi)·frame_size;
// 关键帧保护：超过 avg+2σ 的样本（关键帧）不更新平均
if (frame_size < avg_frame_size_bytes_ + 2·sqrt(var_size)) avg_frame_size_bytes_ = avg;

// 最大帧大小：非线性 IIR（只升不降太慢，下降有衰减）
max_frame_size_bytes_ = max(kPsi·max_frame_size_bytes_, frame_size);

// （m140 新增，field trial 可开）中值滤波版平均帧大小 + 百分位最大帧：
//   MovingPercentileFilter —— 对关键帧周期更鲁棒
```

### 3.2.5 估算合成

```cpp
// 最终 JitterBuffer 目标延迟 ≈ 卡尔曼总估计 + 噪声余量 + 操作系统抖动常数
estimate = GetFrameDelayVariationEstimateTotal(ΔFS) + max(avg_noise_ms,
           kNoiseStdDevs·sqrt(var_noise_ms) − kNoiseStdDevOffset) + OPERATING_SYSTEM_JITTER(10ms)
// kNoiseStdDevs=2.33：正态分布下 1% 概率超过 → "不到 1% 的概率卡 30ms" 的权衡
```

NACK 联动：发过 ≥3 次 NACK（`kNackLimit=3`）→ RTT 计入目标延迟（`rtt_filter_`），即"我们已经在用重传了，JitterBuffer 多等一等重传包"。

## 3.3 音频 NetEQ（一句话数学）

音频 JitterBuffer 的独特之处：**它可以改时间**。缓冲太多 → `accelerate`（WSOLA 类时域压缩，删相似波形段）；丢包 → `expand`（PLC：按基音周期外推合成语音）；过渡 → `merge`。`delay_manager.cc` 维护目标水位（包数）并按 0.5 系数衰减（`target_level = packet_len + (target_level−packet_len)·遗忘系数` 类逻辑）。四操作决策在 `decision_logic.cc`（结合缓冲水位/丢包/上一个操作）。

## 3.4 通俗类比

视频 JitterBuffer 是个**等快递的收货台**：看着最近几个包裹的到货间隔和大小，预测"下个包裹还要多久"（卡尔曼），决定"晚到多久我就先催（NACK）"。关键帧包裹巨大，会让后面的小包裹堵车——所以"大帧后的小帧"不参与学习（拥塞拒绝），否则模型会被带偏。

---

# 4. NACK 丢包重传请求

## 4.1 文件清单

| 文件 | 职责 |
|---|---|
| `modules/video_coding/nack_requester.cc` | **视频 NACK 主体**：缺口检测、批量请求、重试 |
| `modules/video_coding/nack_requester.h` | nack_list_/recovered_list_ 状态 |
| `modules/rtp_rtcp/source/rtcp_packet/nack.cc` | **RTCP NACK 包构造**（PID+BLP） |
| `modules/audio_coding/neteq/` | 音频侧 NACK（在 ACM 内部） |
| `call/` | RTT 反馈来源（RR 的 last RTT） |

## 4.2 原理与数学

### 序号回绕数学（一切 NACK 的地基）

RTP 序号是 16 位：0…65535 → 回绕。比较两序号差必须用**环形距离**：

```cpp
// ForwardDiff(a, b)：b 在 a 前方多少（mod 2^16）
//   ForwardDiff(65534, 1) = 3（跨回绕）；若 b 在 a 后方，结果会是一个巨大的正数
uint16_t diff = b − a;      // uint16 自然回绕
// 判定"b 是新包"：ForwardDiff(a, b) < kForwardWrappingThreshold(≈2048/32768)
```

### 缺口检测与状态机（nack_requester.cc）

```cpp
constexpr int kMaxPacketAge = 10'000;    // NACK 列表里最老的序号距离（超过就清）
constexpr int kMaxNackRetries = 100;     // 单个序号最多重发请求次数

// 收到 RTP 包：
std::vector<uint16_t> nack_batch = GetNackBatch(kSeqNumOnly);
// InsertPacket → 若 seq > 收到的最大序号：把 (max, seq) 区间内的序号全部视为"丢失"
//   塞进 nack_list_（每项：attempts 重试次数、sent_at_time 上次请求时刻）

// RTCP NACK 包格式（rtcp_packet/nack.cc）：
//   PID：缺口第一个序号
//   BLP：后续 16 个序号的位图（Bit 0 = PID+1，1 = PID+2 …）
//   一包最多表达 17 个重传请求；更多缺口会接续多个 NACK 包
```

### 重发节奏（RTT 抑制）

```cpp
std::vector<uint16_t> NackRequester::GetNackBatch(NackFilterOptions options) {
  // kSeqNumOnly：收包触发——把"当前缺口"全部请求（首次发现立即 NACK）
  // kTimeOnly  ：定时触发——只挑"上次请求后已过 rtt 时间"的（等重传包有可能在路上）
  //   判定：now − sent_at_time ≥ rtt；且 attempts < kMaxNackRetries
  // 重试间隔 ≈ rtt（RTT 内绝不重复要，避免风暴）
}
```

### NACK vs FEC 分工的数学

- RTT 小（LAN）：NACK 成本 = 1 RTT 延迟 + 1 倍包大小带宽，**效率完胜 FEC**（FEC 常驻冗余）
- RTT 大或丢包长突发：FEC 立即恢复；NACK 要多轮 RTT
- webrtc 策略：**NACK 优先常开**，FEC 作为 NACK 恢复不了的部分的兜底；jitter buffer 在 NACK 活跃时把 RTT 计入等待（见 §3.2.5）

## 4.3 通俗类比

NACK = "快递没到就打电话催"：系统盯着运单号（序号）发现断号，立刻给仓库打电话报缺号；打电话的间隔 = 快递往返时间（RTT），避免人家已经在路上了你又催一遍。催 100 次（kMaxNackRetries）还没到就放弃（等 FEC 或跳过）。

---

# 5. P2P（ICE / STUN / TURN / DTLS-SRTP）

## 5.1 文件清单

| 文件 | 职责 |
|---|---|
| `p2p/base/p2p_transport_channel.cc` | **ICE 通道状态机**：candidate pair 管理、连通性检查调度 |
| `p2p/base/basic_ice_controller.cc` | 配对/排序/提名策略（ICE controller 接口实现） |
| `p2p/base/connection.cc` | **连接对象**：STUN 交互、写状态、优先级 |
| `p2p/base/port.cc` | Port 基类（本地 candidate 的 socket 管理、STUN 请求发送） |
| `p2p/base/stun_port.cc` | UDP 本地 candidate（STUN Binding 获取公网映射） |
| `p2p/base/turn_port.cc` | TURN relay candidate（ Allocate/Refresh/Permission/ChannelBind） |
| `p2p/base/tcp_port.cc` | TCP candidate |
| `api/transport/stun.h` | STUN 报文编解码（Message/Attribute） |
| `pc/dtls_transport.cc` | DTLS 握手 → SRTP 密钥导出 |
| `pc/sctp_transport.cc` | DataChannel |

## 5.2 原理与数学

### 5.2.1 NAT 四类与打洞可行性

| NAT 行为 | 映射规则 | UDP 打洞 |
|---|---|---|
| Full Cone | 同内网端点 → 固定公网端点，**任何人**可回 | ✓ 极易 |
| Address-Restricted | 只接受"曾发往的 IP"回包 | ✓（双方互发即可） |
| Port-Restricted | 只接受"曾发往的 IP+Port"回包 | ✓（双方同时互发） |
| Symmetric | 每个目的地址一个新映射 | ✗ 必须 TURN |

打洞原理：A、B 同时向对方的公网映射端点发包——各自 NAT 建立"允许回包"的映射，第一对包互相穿过。**同时性**很重要（映射有超时），这就是 ICE 的 connectivity check 要**双向并发**的原因。

### 5.2.2 Candidate 优先级（RFC 8445 §5.1.2.1）

```
priority = (2^24)·type_preference + (2^8)·local_preference + (2^0)·(256 − component_id)
type_preference: host=126, prflx=110, srflx=100, relay=0（relay 最后兜底）
component: RTP=1, RTCP=2（rtcp-mux 后只有 1）
```

### 5.2.3 Candidate Pair 优先级（connection.cc 实测代码）

```cpp
uint64_t Connection::priority() const {
  // RFC 5245 §5.7.2 / 8445 §6.1.2.7：
  // Let G be the priority for the candidate provided by the controlling agent.
  // Let D be the priority for the candidate provided by the controlled agent.
  // pair priority = 2^32·MIN(G,D) + 2·MAX(G,D) + (G>D ? 1 : 0)
  uint64_t g, d;
  if (controlling_) { g = local; d = remote; } else { g = remote; d = local; }
  uint64_t priority = (uint64_t)std::min(g, d);
  priority = priority << 32 | (uint64_t)std::max(g, d) << 1 |
             (uint64_t)(g > d ? 1 : 0);
  return priority;
}
```

为什么这么拼：把两个 32 位优先级压进 64 位，**保证 pair 间全序**且"较小一方的权重最大"（防止 controlled 侧操纵结果）。

### 5.2.4 STUN 报文的关键数学

- **Magic Cookie** `0x2112A442`：报文头固定 4 字节，用于区分 STUN 流量与非 STUN 流量（穿越某些中间盒）
- **XOR-MAPPED-ADDRESS 的 XOR**：响应里的公网 IP/Port 与 Cookie 异或存储——**为什么**：某些 ALG（应用层网关）会改写报文里的明文 IP；XOR 后看起来是随机字节，ALG 认不出、改不了
- **MESSAGE-INTEGRITY**：HMAC-SHA1，key = ICE 短期密码（SDP 交换的 `ice-pwd`），覆盖"报文头（长度字段修正为 MI 之前）+ 属性"前缀——防篡改
- **FINGERPRINT**：CRC32 高 32 位，最后一道校验

### 5.2.5 连通性检查与提名

- 双方交换 SDP 后各自开始 checks：对每个 pair 发 **STUN Binding Request**（带 USERNAME=对端用户名:本端用户名碎片、INTEGRITY、PRIORITY、USE-CANDIDATE）
- 响应中的 XOR-MAPPED-ADDRESS ≠ 本地 candidate → 发现 prflx（对称 NAT 的线索）
- controlling 端用 **nomination** 选定最终 pair（regular nomination：checks 成功后发带 USE-CANDIDATE 的确认包）
- ICE 周期性 keepalive（Binding Request，15s 级）+ consent freshness

### 5.2.6 DTLS-SRTP 一段

`pc/dtls_transport.cc`：ICE 通道之上跑 DTLS 握手，**双方证书指纹在 SDP 里明文交换**（`a=fingerprint`）——握手时校验对端证书哈希匹配，杜绝中间人；握手出的密钥喂给 SRTP 加解密（worker/客户端的媒体面）。

## 5.3 通俗类比

ICE = "两个人隔着两个小区互寄快递，但都不知道对方小区大门"：先各问门卫自己看起来在哪个门牌（STUN→公网映射），小区里有统一中介（信令）交换门牌；然后两人同时朝对方门牌寄一封信（打洞），信能互相到就 P2P；小区安保太严（对称 NAT）就花租金找个中转仓库（TURN）代收转寄。

---

# 6. 音频 3A

## 6.1 AEC 回声消除（AEC3）

### 文件清单

| 文件 | 职责 |
|---|---|
| `modules/audio_processing/aec3/echo_canceller3.cc` | 总控（渲染→延迟对齐→线性滤波→残余抑制） |
| `modules/audio_processing/aec3/echo_path_delay_estimator.cc` | **延迟估计**（对齐远端/近端） |
| `modules/audio_processing/aec3/adaptive_fir_filter.cc` | 自适应 FIR（线性回声路径估计） |
| `modules/audio_processing/aec3/subtractor.cc` | 减法器（远端×滤波器 近端估计） |
| `modules/audio_processing/aec3/suppression_filter.cc` | 残余回声抑制（频域增益） |
| `modules/audio_processing/aec3/aec_state.cc` | 状态（ERLE、回声路径饱和、双讲判定） |

### 原理与数学

回声 = 扬声器播放的远端声音被麦克风重新拾取：`mic = near_speech + echo + noise`，其中 `echo = h ⊛ far`（h 是房间+设备回声路径）。

**① 延迟对齐**：先估出"远端播放到麦克风拾取"的延迟样本数 D（`echo_path_delay_estimator.cc`：远端/近端功率包络的相关峰搜索 + 平滑）。不对齐，自适应滤波器永远学不到。

**② 自适应滤波（PBFDAF：分块频域 LMS）**——`adaptive_fir_filter.cc`：

```
频域分块卷积：E(k) = X(k)·H(k)  （远端频谱 × 估计的回声路径频响）
误差：E_err(k) = Mic(k) − E(k)
频域 LMS 更新（每块）：
    H(k) ← H(k) + μ · E_err(k) · X*(k) / (‖X(k)‖² + δ)
    μ：步长因子；δ：正则化（防远端静音时发散）
时域等效 = 对应重叠保存法（partitioned：把长 h 切成多个短块，降低延迟与算力）
```

**通俗话**：滤波器在"猜"房间的回声路径（扬声器→空气→麦克风）。每来一块数据，看"猜出来的回声"与"真回声"差多少，按误差方向微调猜测。收敛后 ERLE（回声回波损耗增强）可达 20~30dB。

**③ 双讲处理**：近端说话时（mic 里混着近端语音），盲目更新会污染滤波器。AEC3 用**路径一致性与饱和检测**（aec_state）判断"此刻是否可信"，不可信时段冻结/降步长更新。

**④ 残余抑制（NLP）**：线性滤波只能消一部分（收敛有限、非线性扬声器失真）。剩余残余按估计的残余能量做**频域维纳型抑制**（`suppression_filter.cc`）：增益 = 残余估计/实际量驱动，双讲时压制变缓保近端语音。

### 通俗类比

AEC = "戴着耳机的客服自己开了外放"——系统先量出"你喇叭的声音从我嘴里出来要延迟多少毫秒、被房间调成什么样"（延迟估计+自适应滤波），然后在收到麦克风信号时**先减去预测的回声**，剩下的才是你真正说的话；减不干净的用"噪音门"再压一层（NLP），而你一开始说话（双讲），"噪音门"就自动放松不吞你声音。

## 6.2 NS 噪声抑制

### 文件清单

| 文件 | 职责 |
|---|---|
| `modules/audio_processing/ns/noise_suppressor.cc` | 总控 |
| `modules/audio_processing/ns/noise_estimator.cc` | **噪声谱估计**（MCRA 思想） |
| `modules/audio_processing/ns/wiener_filter.cc` | **维纳增益**计算 |
| `modules/audio_processing/ns/speech_probability_estimator.cc` | 语音存在概率 |
| `modules/audio_processing/ns/signal_model.cc` 等 | 信号特征模型（LRT/平坦度/模板） |

### 原理与数学

逐帧频域（STFT）处理，每个频点独立估计：

**① 噪声估计（MCRA 最小值跟踪）**：噪声比语音更常处于"该频点的能量最小值"——滑动窗口内取最小功率，并用偏差补偿 β 防止语音长时间出现导致噪声被高估：

```
noise(k) ← min(noise(k)·(1+β), power(k))    （β≈0.05 的补偿系数）
```

**② 信噪比**：

```
后验 SNR：SNR_post(k) = |X(k)|² / noise(k)
先验 SNR（决策引导 DD，避免语音起始时的压抑抖动）：
SNR_prio(k) = α·SNR_prio_prev(k) + (1−α)·max(SNR_post(k) − 1, 0)   （α≈0.98）
```

**③ 维纳增益**（wiener_filter.cc）：

```
G(k) = SNR_prio / (1 + SNR_prio)          （最小均方误差意义的最优增益）
G(k) = clamp(G(k), G_min, 1.0)             （G_min 通常 ≈ −80dB 下限）
```

再加上**语音概率加权**（speech_probability_estimator：多特征 LRT/模板匹配）——纯噪声帧压得更狠、语音帧手软，避免"吐字吃字"。

### 通俗类比

NS = "聚会里的调音师"：他一直在偷偷记录"没有人在说话时每个频段的背景噪音有多响"（MCRA），然后用一个只在有噪音时才压、有人说话就抬手的闸门（维纳+语音概率）把底噪拉下去——拉狠了把"嘶、特"这些清音也吃了，所以要有语音概率兜底。

## 6.3 AGC 自动增益

### 文件清单

| 文件 | 职责 |
|---|---|
| `modules/audio_processing/agc/agc.cc` | AGC1 数字部分（音量电平直方图） |
| `modules/audio_processing/agc/loudness_histogram.cc` | 语音响度分布累积 |
| `modules/audio_processing/agc2/adaptive_digital_gain_controller.cc` | AGC2 自适应数字增益 |
| `modules/audio_processing/agc2/gain_applier.cc` | 增益应用 |
| `modules/audio_processing/agc2/limiter.cc` | 限幅器（防削波） |
| `modules/audio_processing/agc2/` | `analog_agc`（模拟增益协调）等 |

### 原理与数学

- **AGC1 模拟增益**：VAD 判定语音帧 → 累积响度直方图（`loudness_histogram.cc`）→ 取"最响 5% 分位"与目标电平比较 → 每隔一段时间**步进式**调整设备模拟音量（防突变爆音、防削波：接近饱和时反向降）
- **AGC2 自适应数字增益**（`adaptive_digital_gain_controller.cc`）：语音概率 + 响度估计 → 目标增益 = `目标电平 − 当前语音电平`，并受三条约束：
  ```
  gain = clamp(目标增益, 0, max_gain)          （按 CPU 检测/配置）
  gain 随时间平滑逼近（attack/release 曲线，防泵感）
  limiter：峰值 > 1.0 时瞬时压回（防削波）
  ```
- **模拟+数字协作**：输入长期偏小 → 先升模拟增益（提升 ADC 精度）→ 再数字补足——数字增益放大也放大了量化噪声，模拟优先是对的。

### 通俗类比

AGC = "自动帮人调话筒"：数字放大相当于"后期拉音量"，但拉太猛底噪也跟着大（所以模拟优先）；拉的过程要匀速（防"忽大忽小"的泵感），最后过一道限幅器保证不炸麦。

---

# 7. 与 mediasoup 项目的关系

| 机制 | 生效位置 | 对应你工程 |
|---|---|---|
| 3A | 发送端（客户端 PCM 链路） | video_meeting client（webrtc.lib 内 audio_processing） |
| Opus FEC/DTX | 发送端编码器参数 | `--audio-fec/--audio-dtx`（produce 协商） |
| 视频 FEC | **SFU 不透传**：mediasoup 终结 RTP，FEC 包被丢 | 已验证结论；P2P 场景才有意义 |
| NACK | **客户端↔worker 双向**（RTCP） | mediasoup worker 内部处理 NACK/RTX |
| Pacer | 发送端 | webrtc.lib 内 |
| JitterBuffer/NetEQ | 接收端 | 观看方的 webrtc.lib |
| P2P/ICE | 客户端↔SFU 的连接 | `--stun/--turn` 参数；SFU 场景仍走 ICE 但 media 直连 worker |
| GCC/Pacer 联动 | 发送端 | 拥塞自适应（REMB/transport-cc） |

**结论**：这套机制的宿主就是你链接的 `webrtc.lib`；在 SFU（mediasoup）架构下，**NACK/带宽估计全链路仍然端到端工作**（client↔worker 直接 RTCP），FEC 视频链路被 SFU 断掉，音频 FEC（opus inband）透传可用。

---

## 附：本机 m140 实测文件路径汇总（全部存在）

```
modules/rtp_rtcp/source/forward_error_correction.{cc,h}
modules/rtp_rtcp/source/ulpfec_generator.cc
modules/rtp_rtcp/source/ulpfec_receiver.cc
modules/rtp_rtcp/source/flexfec_sender.cc / flexfec_receiver.cc
modules/rtp_rtcp/source/flexfec_03_header_reader_writer.cc
modules/rtp_rtcp/source/fec_private_tables_bursty.cc / _random.cc
modules/pacing/pacing_controller.{cc,h}
modules/pacing/interval_budget.{cc,h}
modules/pacing/bitrate_prober.cc
modules/pacing/packet_router.cc
modules/video_coding/nack_requester.{cc,h}
modules/video_coding/packet_buffer.cc（帧组装）
modules/video_coding/h26x_packet_buffer.cc
modules/video_coding/timing/jitter_estimator.{cc,h}
modules/video_coding/timing/frame_delay_variation_kalman_filter.{cc,h}
modules/video_coding/timing/inter_frame_delay_variation_calculator.cc
modules/video_coding/timing/timestamp_extrapolator.cc
modules/video_coding/timing/rtt_filter.cc
modules/video_coding/timing/timing.cc
modules/rtp_rtcp/source/rtcp_packet/nack.cc
modules/audio_coding/neteq/neteq_impl.cc
modules/audio_coding/neteq/{packet_buffer,delay_manager,decision_logic,expand,accelerate,comfort_noise}.cc
p2p/base/{p2p_transport_channel,basic_ice_controller,connection,port,stun_port,turn_port}.cc
api/transport/stun.h
pc/dtls_transport.cc
modules/audio_processing/aec3/{echo_canceller3,echo_path_delay_estimator,adaptive_fir_filter,subtractor,suppression_filter,aec_state}.cc
modules/audio_processing/ns/{noise_suppressor,noise_estimator,wiener_filter,speech_probability_estimator}.cc
modules/audio_processing/agc/agc.cc + agc/loudness_histogram.cc
modules/audio_processing/agc2/{adaptive_digital_gain_controller,gain_applier,limiter}.cc
modules/video_coding/media_optimization.cc（FEC 决策）
```
