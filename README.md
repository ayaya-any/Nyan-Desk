# Nyan-Desk

基于 **C++20 + CMake + Qt 6 (Widgets) + Windows 11 Fluent Design (Mica / Acrylic)** 实现的 Windows 远程桌面控制软件。

## 核心特性

- **Windows 11 原生 Fluent Design 界面**
  - 调用 Windows 11 DWM API 实现 **Mica / Mica Alt / Acrylic** 原生桌面材质、圆角窗口、系统深色/浅色主题与系统强调色自动同步。
  - 纯 C++20 自绘 Fluent 控件库（`FluentWindow`、`FluentCard`、`FluentButton`、`FluentToggleSwitch`、`FluentLineEdit`、`FluentComboBox`、`FluentBadge`、`FluentNavButton`、`FluentToast`）。
- **一体化主控 / 被控架构**
  - 单一可执行程序同时具备被控端（Host）与主控端（Client）能力，支持 IP:端口 + 临时随机密码 / 无人值守固定密码直连。
  - 支持 **UDP 局域网设备自动发现**、历史连接管理、常用设备收藏、接入人工弹窗确认以及运行中动态调整会话权限。
- **高性能桌面采集与双视频编解码**
  - **DXGI Desktop Duplication** 硬件桌面采集，异常时自动无缝回退至 **GDI BitBlt**，支持多显示器实时切换与光标合成。
  - **Windows Media Foundation H.264** 低延迟硬件/软件流编码与 **64×64 脏矩形 Tile-Delta 自适应编码** 双模式，支持运行中热切换画质与帧率。
- **完整键鼠、音频与双向文件传输**
  - **SendInput** 虚拟桌面多屏绝对坐标映射与原生 Win32 硬件扫描码透传，支持 `Ctrl+Shift+Esc`、`Win+D`、`Alt+Tab`、`Win+L` 等系统组合键。
  - **WASAPI 环回音频采集 + 立体声 IMA-ADPCM 4:1 低延迟编码 + WASAPI 渲染播放**。
  - **双向剪贴板文本同步**（内置防回环去重）。
  - **双向流式文件传输**：支持双栏文件管理器与直接拖拽本地文件到远程桌面窗口上传，分块传输并附带 **SHA-256 完整性校验**。
- **端到端加密安全**
  - 基于 Windows CNG (`bcrypt`)：**ECDH-P256 临时密钥交换 + HKDF-SHA256 会话密钥派生 + HMAC-SHA256 密码证明 + 每帧 AES-256-GCM 认证加密**。

## 编译构建（Windows 11 + MSVC 2022 + Qt 6）

```powershell
# 使用 VS 2022 开发者命令环境（或调用 vcvars64.bat）
cmake --preset win-msvc-release
cmake --build --preset win-msvc-release
ctest --test-dir build/release --output-on-failure
```

部署 Qt 运行时依赖：

```powershell
D:\Qt\6.12.0\msvc2022_64\bin\windeployqt.exe --release build\release\NyanDesk.exe
```

## 自动发布（GitHub Actions）

项目已配置 [.github/workflows/release.yml](.github/workflows/release.yml)，推送 `v*` 标签（如 `v0.1.0`）时会自动在 Windows Runner 上编译 Release 版本、运行无头核心测试、调用 `windeployqt` 打包绿色便携版 ZIP 并发布至 GitHub Releases（附带 `SHA256SUMS.txt`）：

```powershell
git tag v0.1.0
git push origin v0.1.0
```
