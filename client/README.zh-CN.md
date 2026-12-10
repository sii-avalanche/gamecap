# Gamecap Client

[English](README.md) | **简体中文**

Gamecap 客户端组件，由 **OBS Studio 插件**（`plugin/`，C++17）与 **后台上传进程**（`uploader/`，Go）两部分组成。支持 Windows 10/11（64 位）与 macOS 12.5+（Apple 芯片与 Intel），要求 OBS Studio 31.0 及以上。

> [!NOTE]
> 如需安装插件并开始录制，请直接参阅面向录制人员的指南：[README.zh-CN.md](../README.zh-CN.md)。

---

## 架构设计

客户端刻意拆分为两个独立进程，确保网络抖动、重试或服务端故障永远不会影响 OBS 的录制帧率与稳定性：

| 组件 | 语言 | 职责 |
|---|---|---|
| `plugin/` | C++17 / Obj-C++ | OBS 输出挂钩、逐包视频帧合成时间戳、系统级键鼠采集、关键帧对齐切段、自动配置场景/音频/编码器、设置窗口 |
| `uploader/` | Go | 独立单实例后台进程：扫描会话目录、8 MiB 分块断点续传与 SHA-256 校验、会话确认、按保留期清理已确认本地文件 |

### 目录结构

```text
client/
  plugin/
    src/
      core/       # 跨平台核心：二进制格式、输入状态机、macOS 键码映射、异步 SessionWriter
      obs/        # OBS 模块入口、输出与逐包回调、配置读写、编码器策略、Qt 设置对话框
      win/        # Windows Raw Input 采集、WASAPI 进程音频、Win32 上传进程拉起
      mac/        # macOS CGEventTap 采集、ScreenCaptureKit 源配置、posix_spawn 拉起
    data/locale/  # 多语言界面文案（en-US.ini、zh-CN.ini）
    scripts/
      release/    # 打入发布压缩包的幂等安装脚本（install.ps1 / .bat / .sh）
      *.ps1/*.sh  # 开发者 SDK 拉取、编译、本地调试安装与发版打包脚本
    tests/        # C++ 核心单元测试、无界面 libobs 集成测试、macOS input_probe
  uploader/
    main.go       # 守护循环、单实例锁、父进程 PID 监控、uploader.log 轮转
    uploader.go   # 分段与会话上传状态机、异常中断处理、保留期清理
    client.go     # HTTP v1 上传协议客户端（8 MiB 分块续传）
    session.go    # 本地会话目录与上传标记读取
    config.go     # 与插件共享的 config.json 解析
```

---

## 运行生命周期

1. **OBS 加载完成**：插件以独立进程组拉起 `gamecap-uploader`（Windows 使用 `CREATE_NEW_PROCESS_GROUP`，macOS 使用 `POSIX_SPAWN_SETPGROUP`），传入 `--config <config.json> --parent-pid <obs_pid>`。同一数据目录已有实例运行时新实例立即退出。
2. **开始录制**：在 `<data_dir>/sessions/<session_id>/` 写入 `meta.json`，挂载 OBS 录制输出的逐包回调，并以同一单调时钟开始采集前台游戏的键鼠事件。
3. **录制进行中**：每满 `segment_seconds` 在下一个关键帧切换新视频文件；前一段视频文件句柄关闭后，`gamecap-uploader` 立即将该段 `frames`、`events`、`video` 上传并封存。
4. **停止录制**：插件收尾最后一段并原子写入 `manifest.json`，上传进程传完剩余段后调用 `POST /api/v1/sessions/{sid}/complete`。
5. **关闭 OBS 后**：`gamecap-uploader` 不会随 OBS 退出，而是继续在后台完成全部上传与本地保留期清理后再自行退出（若持续断网/报错超过 30 分钟则退出，下次打开 OBS 时自动断点续传）。未被服务端确认的文件永远不会被删除。

---

## 编译与打包

> [!IMPORTANT]
> OBS 会拒绝加载使用更高版本 SDK 编译的插件，因此官方发布包统一基于 **OBS 31.0** 构建。

### Windows

需要 Visual Studio 2022+（C++ 桌面工作负载）、Go 1.22+ 及一份 OBS（或用 `client\plugin\scripts\fetch-obs.ps1` 下载）：

```powershell
# 编译插件（首次运行自动下载对应版本 OBS 头文件并生成导入库）
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\build.ps1 -ObsDir "D:\path\to\OBS Studio"

# 编译上传进程
cd client\uploader
go build -o dist\gamecap-uploader.exe .

# 开发者本地安装（先关闭 OBS）或打发布压缩包
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\install.ps1
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\package.ps1
```

在 WSL 中可使用 `client/uploader/wsl-go.sh build`，并通过 `powershell.exe` 调用 `build.ps1`。

### macOS

需要 Xcode 命令行工具、当前稳定版 Go（Go 1.22 产出的二进制缺少 `LC_UUID`，在新版 macOS 上无法启动）及 `OBS.app`（或用 `client/plugin/scripts/fetch-obs.sh` 下载）：

```bash
cd client/plugin
scripts/build-uploader.sh        # 通用架构上传进程
scripts/build.sh --tests         # 插件与测试程序（通用二进制请传 --obs-arm64 / --obs-x86_64）
scripts/install.sh               # 开发者本地安装（先退出 OBS）
scripts/package.sh               # 生成发布压缩包（含 install.sh、INSTALL.txt 与双语 README）
```

---

## 测试与排查

```bash
client/plugin/tests/run-core-tests.sh   # C++ 核心逻辑单元测试
cd client/uploader && go test ./...     # 上传进程单元测试与协议测试
```

无界面 `libobs` 集成测试（需先带 `-Tests` / `--tests` 编译）：

```powershell
# Windows
client\plugin\tests\run-obs-harness.ps1 -ObsDir "D:\path\to\OBS Studio"
```

```bash
# macOS
client/plugin/tests/run-obs-harness-mac.sh
```

排查工具与日志：
- **macOS 原生输入探测**（不启动 OBS 直接核对输入监控权限、键码换算与鼠标位移）：
  ```bash
  client/plugin/dist/input_probe <bundle_id_或可执行文件名> [秒数]
  ```
- **配置与上传日志**：
  - Windows：`%APPDATA%\obs-studio\plugin_config\gamecap\config.json` 与 `<data_dir>\uploader.log`
  - macOS：`~/Library/Application Support/obs-studio/plugin_config/gamecap/config.json` 与 `<data_dir>/uploader.log`

---

## 相关文档

- [README.zh-CN.md](../README.zh-CN.md) — 录制端安装与使用指南
- [server/README.zh-CN.md](../server/README.zh-CN.md) — 服务端部署与运维说明
- [docs/data-format.md](../docs/data-format.md) — 本地二进制与 JSON 数据格式规范
- [docs/upload-protocol.md](../docs/upload-protocol.md) — HTTP 上传协议（v1）
- [docs/development.md](../docs/development.md) — 完整构建、测试矩阵与 CI/发版流程
