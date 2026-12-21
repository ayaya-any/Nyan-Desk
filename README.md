# Nyan-Desk

基于 **Rust + GPUI Kit（GPUI Fast D3D11 `DynamicTexture`）+ Material Design 3（Material You）+ Nyan-Desk-Core** 构建的高性能 Windows 一体化远程桌面控制软件（单文件绿色便携版，同时具备主控端与被控端能力，零外部 Qt 运行时依赖）。

## 核心特性

- **Material Design 3（Material You）原生桌面界面**
  - 与 `Nyan-Desk-Service`、`Nyan-Desk-android` 统一的设计语言与色板体系：内置 **海洋蓝（Ocean）**、**喵紫（Violet）**、**翠青（Emerald）**、**珊瑚粉（Rose）** 4 套 Material You 动态主题色，支持跟随系统 / 浅色 / 深色模式与完整 5 级色调表面层级实时切换。
  - **自适应工作区壳层**：可折叠为图标窄栏的 M3 导航抽屉、胶囊选中指示器、底部快捷外观面板及 Windows 系统托盘集成。
  - **面向桌面任务的信息架构**：双列主控/被控首页控制台、结构化等宽遥测 KPI 的被控会话监控、4 大分组系统设置卡片、可收起 M3 远程会话控制栏以及双栏文件传输视图。
- **一体化主控 / 被控与跨网互联**
  - **局域网直连**：默认双栈监听 `[::]:19527`（同时兼容 IPv6 / IPv4 直连），支持 UDP `45819` 局域网设备自动发现、本机一键回环测试、历史连接管理与星标收藏、接入前人工弹窗审批及会话中实时权限开关（含动态音频启停）。
  - **跨网 9 位设备码互联（对接 `Nyan-Desk-Service`）**：支持同账号在线设备一键免密直连（自动规范化设备码）、3 端口 STUN 步长探测、UPnP / NAT-PMP / PCP 主动端口映射与多策略 NAT 穿透（`PortPredict`、`BirthdaySpray`、双对称 NAT 保留 Global IPv6 双栈优先）。
  - **秒连中继 + 无感 P2P 热升级**：优先快速建立加密中继出画面，后台非阻塞异步完成 `"NYUP"` HMAC-SHA256 双向鉴权与 Make-Before-Break 1500ms 宽限零丢帧热切至 P2P 直连，支持 20s 应用层 TCP 活性检测与优雅断连通知。
- **高帧率低延迟音视频与零拷贝 GPU 渲染**
  - **屏幕采集**：优先使用 **DXGI Desktop Duplication**（支持 D3D11 GPU 零拷贝与脏矩形捕获），不可用时自动回落至 **GDI**；支持多显示器合法性校验切换、切换显示器或 DXGI 恢复后自动重绑 D3D11 编码设备与最高 **120 FPS** 采集。
  - **多编码器与弱网自适应**：自动按客户端解码能力协商与降级 **AV1 > H.265 (HEVC) > H.264** Windows Media Foundation 硬件管线，同时保留 **Tile-Delta** 清晰模式；支持 **静止画面 4:4:4 无损补帧（Hybrid）**、**H.265 4:4:4 色度优先（含 CPU 路径 DRS 缩放）** 以及基于 200ms 遥测的 **闭环自适应码率与动态分辨率缩放（ABR + DRS，静止桌面不误降画质）**。
  - **零拷贝画面渲染**：借助 GPUI Fast 原生 D3D11 `DynamicTexture` 直接上传 BGRA8 帧与连续帧序校验的 Tile-Delta 脏矩形局部区域，无纹理图集抖动与脏块残留。
  - **音频与弱网抗丢包**：WASAPI 环回音频采集与播放，默认采用动态码率 **Opus（16–48 kbps + FEC + DTX）** 并兼容 **IMA-ADPCM**；P2P UDP 直连支持 512 分片零队头阻塞数据报 + **GF(256) Cauchy RS-FEC** 前向纠错、基于 `PKT_MEDIA_ACK` 的媒体带宽估计与 4 级严格 QoS 调度（`Critical > Audio > Video > Bulk`）。
- **键鼠操控、双向文件传输与端到端安全**
  - **精准键鼠透传**：`SendInput` 多屏归一化坐标映射、完整修饰键（`Shift`/`Ctrl`/`Alt`/`Win`/`CapsLock`）与硬件扫描码透传、原生比例垂直/水平滚轮、X1/X2 侧键及画布外释放防卡键；内置 `Ctrl+Alt+Del`、任务管理器（`Ctrl+Shift+Esc`）、锁屏、显示桌面（`Win+D`）、`Alt+Tab` 组合键，支持桌面 PNG 一键截图与双向文本剪贴板同步。
  - **双栏安全文件传输**：TCP/UDP 统一 Bulk 低优背压队列（不阻塞远程画面），全链路 **SHA-256 完整性校验 + 落盘确认 ACK**、并发唯一临时文件与权限拒绝明确反馈。
  - **端到端加密安全**：采用 **ECDH-P256** 临时密钥交换 + **AES-256-GCM** 全帧认证加密、强制 **ECDSA-P256** 长期主机签名与预期目标绑定 **TOFU** 防劫持、**PBKDF2-HMAC-SHA256（10,000 轮）** 无人值守固定密码存储，以及完整校验 TLS 1.2/1.3 握手签名的 **rustls TLS 1.3** 信令加密与服务端证书 SHA-256 指纹固定。

## 工作区结构

本仓库为 Rust Cargo Workspace，并与跨端核心库 `Nyan-Desk-Core` 通过同级相对路径联动：

```text
<workspace-root>/
├── Nyan-Desk-Core/          # 三端共享协议、加密、编解码与传输核心（nyan-wire/crypto/codec/transport）
└── Nyan-Desk/
    ├── apps/nyan-desktop/   # Windows 桌面端（GPUI Kit + M3 主题/界面、远程画布、托盘与 UI 集成测试）
    └── crates/
        ├── nyan-session/    # 会话引擎、配置持久化、LAN 发现、Rendezvous/NAT 穿透与主/被控调度
        ├── nyan-win-capture/# DXGI Desktop Duplication 与 GDI 屏幕捕获
        ├── nyan-win-media/  # Windows Media Foundation 硬件编解码（AV1/HEVC/H.264）与 WASAPI 音频
        └── nyan-win-input/  # SendInput 键鼠注入与系统安全注意序列（SAS）
```

## 编译、测试与运行

### 环境要求

- Windows 10 / 11（x64）
- Visual Studio 2022（含「使用 C++ 的桌面开发」MSVC 工具链与 Windows SDK）
- Rust Stable（`x86_64-pc-windows-msvc`）
- 同级目录检出 `Nyan-Desk-Core`：

```powershell
git clone https://github.com/ayaya-any/Nyan-Desk-Core.git
git clone https://github.com/ayaya-any/Nyan-Desk.git
```

### 常用命令

在 Visual Studio 2022 开发者命令提示符（或已导入 `vcvars64.bat` 的终端）中执行：

```powershell
cd Nyan-Desk

# 运行无头 GPUI Kit UI 集成测试（验证 M3 主题/色板切换、导航、侧边栏折叠与弹窗）
cargo test -p nyan-desktop --test ui_tests

# 运行工作区全部单元测试
cargo test --workspace

# 静态检查
cargo clippy --workspace --all-targets

# 构建绿色单文件 Release 可执行程序（自动嵌入图标、Common Controls v6 清单与 8 MB 主线程栈配置）
cargo build --release --bin NyanDesk
```

构建产物位于 `target\release\NyanDesk.exe`，双击即可运行。

## 配置与快捷键

- **配置文件路径**：`%APPDATA%\NyanDesk\settings.json`（自动保存设备码、主题模式与 Material You 色板种子、编解码偏好、TOFU 指纹、历史收藏与中继服务配置）。
- **远程会话快捷键**：按 `F11` 或 `Ctrl + Alt + F` 切换全屏模式。

## 自动发布（GitHub Actions）

项目已配置 [.github/workflows/release.yml](.github/workflows/release.yml)。推送 `v*` 标签（例如 `v0.2.2`）后，GitHub Actions 会在 `windows-latest` 上自动执行：

1. 检出 `Nyan-Desk` 与 `Nyan-Desk-Core` 并校验 `Cargo.toml` 版本号；
2. 运行 `Nyan-Desk-Core` 单元测试与 `nyan-desktop` 无头 UI 集成测试；
3. 编译 `NyanDesk.exe`（Release）并校验内嵌清单包含 `Microsoft.Windows.Common-Controls 6.0.0.0`；
4. 打包绿色便携版 `Nyan-Desk-<tag>-windows-x64.zip` 与 `SHA256SUMS.txt` 并发布至 GitHub Releases。

```powershell
git tag -a v0.2.2 -m "Release v0.2.2"
git push origin master v0.2.2
```
