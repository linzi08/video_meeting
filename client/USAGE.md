# video_meeting 客户端使用手册

适用：`build\client.exe`（Windows 原生客户端，对接 mediasoup-demo 服务端）
更新：2026-11-14

---

## 0. 构建

```bat
:: 一次性环境（clang-cl 需要 VS 的 INCLUDE/LIB，必须用脚本构建）
cd /d D:\work\free_code\video_meeting\client
build_release.bat
:: 产物：build\client.exe
```

---

## 0.5 GUI 用法（腾讯会议风格界面，2026-11-14 起）

直接双击 `build\client.exe` 打开**大厅页**（启动不连接，可随意修改房间号和名称）：

- 输入**房间号** + **您的名称** →「**加入会议**」（摄像头+麦克风入会）
  - **房间存在性校验**：房间不存在 → 大厅红字提示「没有该房间」，不进入
- 「**共享屏幕入会**」= 加入已存在房间并立即开始桌面共享（同样校验房间存在性）
- 「**创建房间**」= 自动生成随机 9 位数字房间号并直接入会
  - **校验**：房间已存在（有人）→ 大厅红字提示「创建失败：房间已存在」；不存在 → 创建成功进入
  - 判定依据：demo 服务端最后一个成员离开时自动关房（空房间不存在），join 应答 peers 为空 ⇔ 房间为本次新建
- `--auto-join`：按"加入"语义校验，房间不存在 → 弹窗提示后**退出进程**
- 底部可改**服务器地址**；房间号/名称/地址会记住上次输入
  （`%APPDATA%\video_meeting\ui_config.json`；命令行显式传的 `--url/--room/--name` 优先于记住值）

**会议页**：

| 操作 | 位置 |
|---|---|
| 静音 / 解除静音 | 底部工具栏「静音」按钮（静音后变红） |
| 关闭视频（只留声音） | 工具栏「关闭视频」按钮（关闭后格子变头像占位） |
| 共享桌面 / 停止共享 | 工具栏「共享屏幕」→ 弹出**共享选择框**：整个屏幕（各显示器）或某个应用窗口（按 Z 序，已过滤本进程/最小化/隐藏窗口），双击或选定后开始；共享中按钮变蓝色「停止共享」。**自己共享时**主区域仍是参会者画面，宫格里多出「共享预览」格（避免镜像套娃） |
| 对方共享时 | 主区域自动切换为对方桌面，右侧小窗=各摄像头画面（滚轮滚动） |
| 统计 | 工具栏 🛈 按钮（输出到控制台日志） |
| 离开会议 | 红色「离开会议」按钮 → 回到大厅（程序不退出） |
| 退出程序 | 主窗口右上角 ×（会中先离开再退出） |

命令行参数依然可用（预填大厅输入框）；加 `--auto-join` 跳过大厅直接入会：

```bat
:: 直接入会（房间必须已存在——先让房主「创建房间」；否则弹窗提示并退出）
build\client.exe %SRV% --name alice --room 123456789 --auto-join
:: 直接入会并立即共享屏幕（同样校验房间存在性）
build\client.exe %SRV% --name alice --room 123456789 --screen --auto-join
:: 同机双实例（第二个用 --pattern 合成源）
build\client.exe %SRV% --name bob --room 123456789 --pattern --auto-join
```

界面设计文档：`docs/design_ui.md`。

---

## 1. 连接参数（每条命令必带）

你的服务端跑在 WSL，校验 Origin，因此**所有命令都要带 `--origin`**：

```bat
set SRV=--url wss://127.0.0.1:4443 --origin "https://172.18.58.129:4443" --room dev
build\client.exe %SRV% --name alice
```

| 参数 | 说明 |
|---|---|
| `--url` | 信令地址（wss） |
| `--origin` | 服务端校验的 Origin（WSL 部署 = `https://<WSL_IP>:4443`） |
| `--room` / `--name` | 房间号 / 显示名 |
| `--no-audio-fec` | 关闭音频 FEC（默认开：opus inband FEC，fmtp `useinbandfec=1`；libwebrtc 按 RTCP 丢包自动启停编码） |
| `--no-audio-dtx` | 关闭音频 DTX（默认开：fmtp `usedtx=1`，静音期停发包，弱网省带宽） |

## 2. 会中按键

| 键 | 功能 | 说明 |
|---|---|---|
| `m` | 麦克风静音/恢复 | pauseProducer（对端真实暂停） |
| `v` | 摄像头暂停/恢复 | 同上 |
| `c` | **屏幕共享开/关** | appData source=screen，浏览器端显示为屏幕磁贴 |
| `r` | 手动 ICE 重启 | ICE 断连时有 10s 冷却的自动重启 |
| `s` | 打印状态 | 成员/远端流/上行/SVC 状态 |
| `q` | 退出 | 逆序释放 |

## 3. 各功能用法

### 3.1 摄像头 + 麦克风（默认）

```bat
build\client.exe %SRV% --name alice
:: --camera N 指定摄像头序号（默认 0）
```
- 采集 1920x1080@30，编码按硬件自动选择：**Intel QSV / NVIDIA NVENC / AMD VCN（MF H264）→ 软编 VP8/VP9 兜底**，日志 `[编码]` 行可见选择结果。
- 无摄像头/被占用时自动切合成图案源。

### 3.2 合成图案源（无摄像头 / 同机多开 / 延迟测量）

```bat
build\client.exe %SRV% --name bob --pattern
```
- 1080p 彩条 + 毫秒时钟 + 帧号。
- **测端到端延迟**：对端窗口画面里的时钟与本地时钟之差即延迟（同一时钟基准）。

### 3.3 屏幕共享

采集走 webrtc `DesktopCapturer`，**DXGI Duplication 为主后端**（m140 原生包装：
DXGI 逐帧失败自动切 GDI 兜底；日志 `[探针-屏幕] ... 后端=DXGI/GDI` 可见实际后端），
发布为普通视频轨，`appData={source:'screen'}` —— mediasoup-demo 网页端**原生显示为"屏幕共享"磁贴**，服务端零改动。

#### 专用参数

| 参数 | 说明 |
|---|---|
| `--screen [N]` | 启动即共享屏幕，N=显示器序号（默认 0=主屏） |
| `--screen-fps N` | 屏幕流帧率 5–30（默认 20） |

#### 完整启动命令（复制即用）

```bat
:: 前置：服务端在 WSL、校验 Origin —— 每条命令都要带这三段
set SRV=--url wss://127.0.0.1:4443 --origin "https://172.18.58.129:4443" --room dev

:: ① 入会即共享主屏（摄像头 + 麦克风 + 屏幕全开）
build\client.exe %SRV% --name carol --screen

:: ② 指定显示器（N = 显示器序号，0 = 主屏，1 = 副屏）
build\client.exe %SRV% --name carol --screen 1

:: ③ 指定帧率（默认 20；文档/PPT 演示可降 10，共享视频画面建议 20）。共享开启时摄像头流自动降档（30→10fps、分辨率减半），停止共享恢复。
build\client.exe %SRV% --name carol --screen --screen-fps 15

:: ④ 只共享屏幕，不开摄像头和麦克风
build\client.exe %SRV% --name carol --screen --no-video --no-audio

:: ⑤ 同机第二个实例专门共享屏幕（摄像头已被 ① 占用，必须 --no-video）
build\client.exe %SRV% --name dave --screen --no-video --no-audio
```

#### 会中切换（视频过程中开/关屏幕共享）

- **按键盘 `c`**：开 ⇄ 关 循环切换，无需重启进程。
  - 未共享 → 按 `c` 立即采集主屏（monitor 0）并发布；
  - 已在共享 → 按 `c` 向服务端发 `closeProducer`，浏览器端磁贴同步消失；
  - 再次按 `c` 重新采集并发布**新 producer**（新 producerId）。
- 屏幕流与摄像头（`v`）、麦克风（`m`）**互相独立**，切换屏幕共享不影响音视频上行。
- 切换指令走任务队列串行执行，快速连按 `c` 不会产生竞态（按最终状态收敛）。

#### 状态核对（日志 / 按键）

| 操作/现象 | 日志或表现 |
|---|---|
| 开启成功 | `[screen] 屏幕共享已启动 (monitor=0, 20fps)` → `[room] 屏幕共享已发布 (producer=xxx)` |
| 关闭 | `[room] 屏幕共享已停止`，浏览器端"屏幕共享"磁贴消失 |
| 按 `s` 看统计 | 上行状态行 `screen=on/off` |
| 浏览器端验证 | 出现屏幕磁贴（网页端按 appData source=screen 原生识别） |
| 采集器崩溃（自动降级） | `屏幕采集器崩溃 → 关闭屏幕共享降级`，**进程与会议不受影响** |

#### 注意事项

- v1 用裸采集器，**不合成鼠标指针**——远端看不到光标（后续版本可修）。
- 采集器崩溃（SEH 兜底）→ 自动降级：停止屏幕共享、关闭 producer，进程与会议不受影响。
- 帧率与带宽：默认 10fps 适合文档演示；调高用 `--screen-fps`，配合 `s` 观察上行码率。

### 3.4 硬编解码控制

```bat
build\client.exe %SRV% --name dave --no-hw    :: 强制软编（对照测试）
```
- 默认自动：**编码** MF 硬件 H264（三厂）> 软编兜底；**解码** NVDEC 直连（探测升级为
  "真建一次解码器"，驱动缺 PTX JIT 时自动回退）> MF 硬解 > 微软软解 MFT > 内建软解。
- 启动日志判别：
  - `[编码] MF 硬件 H264 可用(Intel® Quick Sync Video...) → 优先级: MF硬件 > 内建软编兜底`
  - `[解码] NVIDIA NVDEC 直连 (...) → 优先级: NVDEC直连 > ...` 或
    `NVDEC 解码器探测创建失败（驱动缺 PTX JIT？）→ 回退 MF 解码`
- 硬解是否生效：任务管理器 → GPU → Video Encode/Decode 占用。

### 3.5 SVC（VP9 分层，弱网自适应）

```bat
build\client.exe %SRV% --name eve --svc L3T3_KEY    :: 或 L1T3 / L1T2
```
- 与硬编模式互斥（SVC 走 VP9 软编）；协商失败自动降级单层。
- 验收看服务端 consumer 分层与弱网降层。

### 3.6 断线自动重连

- 信令断开自动进入重连：指数退避 1s→15s + 抖动，复用 peerId 重入会，
  上行自动重放（保持静音状态），远端流自动恢复；上限 `--reconnect-max N`（默认 30）。
- 日志：`连接断开：第 N/30 次重连...`。
- 注意：mediasoup-demo 无会话保持语义，其他端会经历你的 peerClosed→newPeer。

### 3.7 跨公网（TURN）

```bat
build\client.exe %SRV% --name frank ^
  --stun stun:TURN_IP:3478 ^
  --turn turn:TURN_IP:3478?transport=udp --turn-user <u> --turn-pass <p>
```
- 部署与凭据生成见 `deploy/turn/README.md`；生效判据：客户端日志出现 relay 候选。

### 3.8 同机多开

- 摄像头独占：第二个实例必须 `--pattern` 或 `--no-video`；
- 麦克风共享模式可多开（回声自闻属正常，会议场景建议各自戴耳机）。

---

## 4. 诊断工具

| 工具 | 用法 | 用途 |
|---|---|---|
| `--debug-render` | 命令行开关 | 背缓冲 + GPU 纹理 Y dump（前几帧，写 `backbuffer.pgm`/`gpu_texY.pgm`）、管线视口/剪裁/设备移除探针 |
| `VM_D3D_DEBUG=1` | 环境变量 | 开 D3D11 调试层，Draw 后自动倾倒 InfoQueue 违规消息 |
| `VM_TEST_PATTERN=1` | 环境变量 | 渲染器内置棋盘测试图案（不经纹理上传，隔离上传/光栅问题） |
| `pgm2png.ps1` | `powershell -File pgm2png.ps1 -inPath x.pgm -outPath x.png` | dump 转图 |
| `analyze_pgm.ps1` | 同上 | 像素级列/行剖面 |
| `--verify-cert` | 命令行开关 | 校验服务端证书（默认跳过=自签名兼容） |
| `--allow-tearing` | 命令行开关 | 渲染跳过 vsync（最低延迟，可能撕裂） |
| `--force-tcp` | 命令行开关 | 强制 TCP ICE（注意：WSL 部署需转发 RTC TCP 端口才可用） |

## 5. 常见问题速查

| 现象 | 原因/处理 |
|---|---|
| 连接 403 GO TO HELL | Origin 不匹配 → 带 `--origin "https://<WSL_IP>:4443"` |
| 远端画面 2-3 帧/秒 | **WSL relay 的 UDP 转发大量丢包**（A 的 BWE 崩塌）→ 真实 LAN 测试，或给 WSL 转发 40000-40100/udp |
| `NVDEC 解码器探测创建失败（驱动缺 PTX JIT？）` | OEM 驱动缺 JIT 组件（0x321）→ 升级 NVIDIA 驱动后自动启用；期间走 MF 解码 |
| `NVENC` 无日志/不可用 | System32 缺 nvEncodeAPI64.dll（OEM 驱动未带 NVENC 组件）→ 装完整版 GeForce 驱动 |
| `采集器内部访问违规 / 屏幕采集器崩溃` | SEH 兜底降级生效（采集后端驱动层异常）→ 屏幕共享自动关闭，进程不受影响 |
| 按键 m/v/c 后对端无变化，日志有 `unknown request method` | 服务端把 producer 控制放在 notification 通道 → 客户端已改 Notify（2026-11-13 修复）；确认 exe 为当日构建 |
| 画面黑/花 | 加 `--debug-render` + `VM_D3D_DEBUG=1` 复跑，看 InfoQueue 与 dump |
| 入会失败 join 超时 | 服务端 protoo 端口/房间检查；看服务端日志 |
| 本地预览比例不对 | 属正常 letterbox（帧宽高比 ≠ 窗口时两侧留黑） |

## 6. 各功能当前验证状态（本机 = MX330 + Intel UHD，WSL 服务端）

| 功能 | 状态 |
|---|---|
| 入会/信令（TS 版 v3.27 协议适配） | ✅ 实测 |
| 本地预览渲染（D3D11 零拷贝） | ✅ 实测（修复签名链接错误后） |
| 1080p 采集 + MF 硬编 H264 30fps | ✅ 实测 |
| 屏幕共享 | ✅ 实测（DXGI 1080p@10fps 持续出帧，producer 已发布，score=10） |
| 远端接收链路 | ✅ 打通至解码器（码流到达）；端到端帧率受 WSL UDP 丢包限制，待真实 LAN 验证 |
| NVDEC 硬解 | ⏸ 本机驱动缺 JIT 自动回退 MF；代码就绪，升驱动即用 |
| NVENC 硬编 | ⏸ 本机驱动缺 NVENC 组件（nvEncodeAPI64.dll 不存在）；MF/Intel 路径在用 |
| SVC / TURN | 代码就绪，按 3.5/3.7 验证 |
| 断线重连 | 代码就绪，断网测试验证 |
