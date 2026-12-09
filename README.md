# gamecap

用 OBS 录游戏画面，同时记录键盘和鼠标输入，并保证输入事件和视频帧能精确对上。录制按时长分段，边录边上传到 server。

- `client/plugin`：OBS 插件（C++）。记录每一帧的合成时刻和游戏窗口聚焦时的键鼠输入，按段写到本地。
- `client/uploader`：上传进程（Go）。把关闭的分段传到 server，确认后按保留期清理本地文件。
- `server`：存储服务（Python）。接收上传、校验、存盘，并把完成的会话转成 Lumine2-data 的格式；同一个项目里还有读取、校验、按帧聚合的命令行工具。见 [server/README.md](server/README.md)。
- `docs`：[本地数据格式](docs/data-format.md)、[上传协议](docs/upload-protocol.md)。

## 工作方式

对齐只依赖一件事：输入事件和视频帧用同一个时钟打时间戳。

- 插件给 OBS 的录制输出注册逐包回调，拿到每个写进文件的视频帧的合成时刻。
- 输入通过 Raw Input 采集，收到的瞬间用同一个时钟记时。只在游戏窗口位于前台时记录。
- 插件每到设定时长就让 OBS 在下一个关键帧处换文件。每段对应一个视频文件、一份帧时间戳、一份事件日志，三者覆盖同一时间区间。
- "游戏窗口"取自当前场景里游戏捕获源挂钩到的进程，也可以在配置里手动指定进程名。

## 环境要求

- Windows，OBS Studio 31 或更新（开发和测试用的是 33.0.3）。
- OBS 的录制类型用"标准"，不要用"自定义输出（FFmpeg）"。录像格式 MKV 或混合 MP4 都可以。
- 录像编码默认用 HEVC，需要支持硬件 HEVC 编码的显卡（NVIDIA GTX 10 系及以后、较新的 AMD 显卡）。没有时自动沿用 OBS 原来的编码器。H.264、HEVC、AV1 三种编码下的对齐和导出都经过测试。
- 构建需要 Visual Studio 2022 或更新（C++ 桌面工作负载）和 Go 1.22 或更新。

## 构建

在 PowerShell 里：

```powershell
# 插件。首次运行会下载与本机 OBS 版本匹配的头文件，并从已安装的 OBS 生成导入库
client\plugin\scripts\build.ps1 -ObsDir "D:\path\to\OBS Studio"

# 上传进程
cd client\uploader
go build -o dist\gamecap-uploader.exe .
```

OBS 是用安装包装的话可以省略 `-ObsDir`，脚本会从注册表找。

仓库放在 WSL 里时，从 WSL 调用同样的脚本即可：

```bash
powershell.exe -ExecutionPolicy Bypass -File "$(wslpath -w client/plugin/scripts/build.ps1)" -ObsDir 'D:\path\to\OBS Studio'
client/uploader/wsl-go.sh build
```

## 安装

关闭 OBS 后运行：

```powershell
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\install.ps1
```

直接运行 `install.ps1` 可能被 PowerShell 的执行策略拦下（脚本没有签名；仓库在 WSL 里时还会被当成网络位置），所以用上面的写法。构建脚本同理。

文件装到 `%ProgramData%\obs-studio\plugins\gamecap`，不改动 OBS 的安装目录。卸载用 `install.ps1 -Uninstall`。

安装脚本不需要知道 OBS 装在哪里：这个目录是 OBS 约定的全机插件位置，任何非便携模式的 OBS 启动时都会扫描它。只有构建需要 OBS 目录。

### 给别人用

别人不需要这个仓库，也不需要编译工具。打一个压缩包发给对方：

```powershell
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\package.ps1
```

生成 `client\plugin\dist\gamecap-<版本>-windows-x64.zip`，里面有插件、上传程序和一份安装说明（`INSTALL.txt`）。对方把其中的 `gamecap` 文件夹复制到 `C:\ProgramData\obs-studio\plugins\` 下，重启 OBS 即可。

## 使用

1. 打开游戏，在"工具 > Gamecap 设置…"的"游戏窗口"里选它，确定。插件会把当前场景的"游戏捕获"源指向这个游戏，场景里没有就新建一个。"只录所选游戏的声音"开着时（默认），还会加入"应用程序音频捕获"指向这个游戏，并把全局的桌面音频和麦克风静音。
2. 正常开始和停止录制。插件启用时，每次录制都是一个采集会话。
3. 设置在 OBS 菜单"工具 > Gamecap 设置…"里改，改动在下次开始录制时生效。"工具"菜单里另有一项用来打开会话目录。

设置保存在 `%APPDATA%\obs-studio\plugin_config\gamecap\config.json`，也可以直接编辑这个文件。各项含义：

| 键 | 默认 | 含义 |
|---|---|---|
| `enabled` | `true` | 关闭后插件不做任何事 |
| `segment_seconds` | `60` | 分段时长，实际在其后的第一个关键帧处切换 |
| `retention_minutes` | `10` | 分段上传成功后，本地文件保留多久 |
| `server_url` | 空 | server 地址。留空则只存本地，不上传也不删除 |
| `data_dir` | OBS 录像路径下的 `gamecap` | 会话（视频和日志）存放的位置 |
| `target_exes` | 空 | 要录制的游戏的进程名。设置窗口里是"游戏窗口"下拉列表，从正在运行的程序中选；选定后当前场景的游戏捕获源也会指向它（没有就新建）。留空表示自动，跟随现有游戏捕获源 |
| `game_audio_only` | `true` | 选定游戏时是否同时设置声音：只录该游戏，静音桌面音频和麦克风 |
| `video_codec` | `hevc` | 录像编码。`hevc`：把 OBS 的录像编码器设成本机的硬件 HEVC 编码器；`keep`：不改动 OBS 的设置。改动后重启 OBS 生效 |
| `disk_quota_gb` | `50` | 本地占用超过此值时在上传日志里告警，不会删除未上传的数据 |
| `client_id` | 自动生成 | 这台机器的标识 |

注意：

- 启用采集时，视频不写到 OBS 的录像路径，而是和日志一起放在会话目录里：`<data_dir>\sessions\<会话 ID>\`，文件名沿用 OBS 的命名规则。配置了 `server_url` 后，这些文件在上传成功并过了保留期后会被删除。
- 没有游戏捕获源挂钩、也没配 `target_exes` 时，不会记录任何输入，只有帧时间戳。
- 窗口捕获源不会被自动当作游戏，因为它可能指向任意程序。要用它就把进程名写进 `target_exes`。
- 游戏内聊天和登录框里输入的内容也会被记录。

## 测试

```bash
# 核心逻辑的单元测试（任何 C++17 编译器）
client/plugin/tests/run-core-tests.sh

# 上传进程的测试
client/uploader/wsl-go.sh test ./...        # WSL
go test ./...                               # Windows

# 集成测试：不启动 OBS 界面，直接驱动本机的 libobs 录一段带分段的视频，
# 再核对帧时间戳日志和视频文件的实际帧数。需要先用 build.ps1 -Tests 构建
client/plugin/tests/run-obs-harness.sh "/mnt/d/path/to/OBS Studio" ffmpeg_muxer mkv
client/plugin/tests/run-obs-harness.sh "/mnt/d/path/to/OBS Studio" mp4_output mp4
```

```bash
# server 和数据工具的测试
cd server && uv run pytest
```

Windows 上集成测试用 `client\plugin\tests\run-obs-harness.ps1 -ObsDir <OBS 目录>`。

## CI 与发布

- 每次推送和 PR 都会跑 `.github/workflows/ci.yml`：server 测试、插件核心单元测试、上传进程测试（Windows 和 Linux）、插件的 Windows 构建和 OBS 集成测试。CI 机器上没有 OBS，脚本会下载官方发布包。
- 发布新版本：改 `client/plugin/src/obs/version.h` 里的版本号，提交后打同名标签并推送，例如 `git tag v0.1.0 && git push origin v0.1.0`。`.github/workflows/release.yml` 会构建并把安装包挂到 GitHub Release 上。标签和版本号不一致时发布会失败。

录完一个会话后可以在本机直接检查、聚合或导出，不需要 server：

```bash
cd server
uv run gamecap-verify <会话目录>
uv run gamecap-aggregate <会话目录> -o frames.jsonl
uv run gamecap-export-lumine <会话目录> <输出目录>
```
