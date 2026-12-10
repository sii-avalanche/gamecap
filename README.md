# gamecap

用 OBS 录游戏，同时记录键盘和鼠标输入，并保证每个输入事件都能对应到确切的视频帧。录制按时长分段，边录边上传到 server；server 校验后存盘，并转换成 [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) 的格式。

| 目录 | 内容 |
|---|---|
| `client/plugin` | OBS 插件（C++）：逐帧时间戳、键鼠采集、分段、设置窗口 |
| `client/uploader` | 上传进程（Go）：分块续传，上传确认后按保留期清理本地文件 |
| `server` | 存储服务和数据工具（Python）：接收、校验、导出，见 [server/README.md](server/README.md) |
| `docs` | [本地数据格式](docs/data-format.md)、[上传协议](docs/upload-protocol.md) |

## 录制端：安装和使用

要求 Windows 10/11 64 位，OBS Studio 31 或更新。

### 安装

1. 从 [Releases](https://github.com/sii-avalanche/gamecap/releases) 下载 `gamecap-<版本>-windows-x64.zip`。
2. 关闭 OBS，把压缩包里的 `gamecap` 文件夹复制到 `C:\ProgramData\obs-studio\plugins\` 下（没有这个文件夹就新建）。
3. 启动 OBS。"工具"菜单里出现"Gamecap 设置…"就是装好了。

这个位置和 OBS 装在哪里无关。便携模式的 OBS 不读取它，放法见压缩包里的 `INSTALL.txt`。卸载时删掉这个文件夹即可。

### 第一次使用

1. 先打开游戏，再打开 OBS 的"工具 → Gamecap 设置…"。
2. 在"游戏窗口"里选中这个游戏，填上"服务器地址"（没有 server 就留空），点确定。
3. 正常开始和停止录制。

点确定时，插件会替你把场景配好：

- 当前场景的"游戏捕获"源指向所选游戏，场景里没有就新建一个。
- 加入"应用程序音频捕获"只录这个游戏的声音，并把全局的桌面音频和麦克风静音（可在设置里关掉这一项）。

之后每次录制都是一个采集会话。只有游戏窗口在前台时才记录键鼠输入，切到别的程序时不记录。

### 录下来的东西在哪

每次录制一个文件夹，视频和日志都在里面：

```
<会话目录>\sessions\20261210-014856-5fe17858\
  2026-12-10 01-48-56.mkv            每 60 秒左右一段视频
  2026-12-10 01-49-57.mkv
  seg_00000.frames / .events / .json 每段对应的帧时间戳、输入事件、描述
  meta.json, manifest.json
```

会话目录默认是 OBS 录像路径下的 `gamecap` 文件夹，可在设置里改。启用采集时，录像不再写到 OBS 原来的录像路径。

填了服务器地址后，每段录完就会上传；server 确认收到后，本地文件保留 10 分钟（可调）再删除。没填服务器地址时只存本地，不上传也不删除。

### 设置

在"工具 → Gamecap 设置…"里改，鼠标悬停有说明。改动在下次开始录制时生效。

| 设置项 | 默认 | 含义 |
|---|---|---|
| 录制时采集键鼠输入 | 开 | 总开关，关闭后插件不做任何事 |
| 分段时长 | 60 秒 | 实际在其后的第一个关键帧处切换，所以每段会略长 |
| 服务器地址 | 空 | 例如 `http://192.168.1.10:8080`。留空则只存本地 |
| 上传后本地保留 | 10 分钟 | 上传确认后多久删除本地文件 |
| 会话目录 | OBS 录像路径下的 `gamecap` | 视频和日志存放的位置 |
| 游戏窗口 | 自动 | 要录的游戏。"自动"表示不改动场景，跟随现有的游戏捕获源 |
| 只录所选游戏的声音 | 开 | 选定游戏时是否同时设置音频源并静音全局设备 |
| 录像编码 | HEVC | 把 OBS 的录像编码器设成本机的硬件 HEVC 编码器；也可选"不改动 OBS 的设置"。改动后重启 OBS 生效 |
| 本地占用告警阈值 | 50 GB | 未上传的录制超过此值时在日志里告警，不会删除未上传的数据 |

设置保存在 `%APPDATA%\obs-studio\plugin_config\gamecap\config.json`，各键的名字见 [client/plugin/src/obs/config.cpp](client/plugin/src/obs/config.cpp)。

### 对 OBS 设置的要求

- 录制类型用"标准"，不要用"自定义输出（FFmpeg）"。
- 录像质量不要选"无损"（那种模式下插件无法采集）。选"与串流画质相同"时能采集，但插件无法替你设置录像编码。
- 录像格式 MKV 或混合 MP4 都可以。OBS 33 之前的版本请用 MKV：那些版本写混合 MP4 时，每个文件会漏掉最后一帧，帧日志就和视频对不上了。插件会在日志里提醒。
- 录像编码默认由插件设成 HEVC，需要支持硬件 HEVC 编码的显卡（NVIDIA GTX 10 系及以后、较新的 AMD 显卡）。没有时沿用 OBS 原来的编码器。

码率由 OBS 的录像质量设置决定。实测 1080p60、"高质量，中等文件大小"档位下，H.264 约 10 到 12 Mbps，HEVC 再小两成左右；画面复杂的游戏会更高。上行带宽低于码率时不会丢数据，只是本地积压，录完后继续传。

## 服务端

```bash
cd server
uv run gamecap-server --data /srv/gamecap --port 8080
```

收到完整的会话后自动校验，并导出成 Lumine2-data 的布局（一个 MP4 加两个事件文件）。存储布局、导出与原数据集的差异、查询接口都在 [server/README.md](server/README.md) 里。

**目前没有鉴权**，只应在可信网络里使用。

不架 server 也能用：在录制机上对会话目录直接运行同一套工具。

```bash
cd server
uv run gamecap-verify <会话目录>                  # 一致性检查，含视频实际帧数
uv run gamecap-aggregate <会话目录> -o out.jsonl   # 每帧一条记录
uv run gamecap-export-lumine <会话目录> <输出目录>  # 导出成 Lumine2 格式
```

## 对齐是怎么做到的

只依赖一件事：输入事件和视频帧用同一个时钟打时间戳。

- 插件给 OBS 的录制输出注册逐包回调，拿到每个写进文件的视频帧的合成时刻。
- 输入通过 Raw Input 采集，收到的瞬间用同一个时钟记时。
- 插件每到设定时长就让 OBS 在下一个关键帧处换文件。每段对应一个视频文件、一份帧时间戳、一份事件日志，三者覆盖同一时间区间。
- server 入库时核对帧日志和视频里的实际帧数，对不上的会话会被标记。

在一段真实录制上的测量：帧间隔与 1/60 秒没有偏差；鼠标移动到画面变化的延迟是 2 到 3 帧，各段一致，没有随时间漂移。这个延迟是游戏处理输入、渲染、被采集的真实耗时。

## 已知的限制

- **鼠标事件的时间粒度约 8 毫秒。** Windows 11 会对后台程序读取的原始鼠标输入做合并和限速，录制时 OBS 正是后台程序。位移按系统的说法是合并后发出而不是丢弃；Lumine2-data 的数据也是这个粒度。键盘不受影响。
- **录制结尾可能少一两帧。** 开了 B 帧的编码器在停止录制时，最后几帧不一定连续。帧日志如实记录，处理方法见数据格式文档。
- **游戏内聊天和登录框里输入的内容也会被记录**，因为插件无法区分。
- **自动配置场景只认"游戏捕获"源。** 它对游戏最可靠，对普通桌面程序会是黑屏；要录非游戏窗口得自己加"窗口捕获"源。
- **没有评估反作弊的影响。** Raw Input 是被动读取，游戏捕获也在主流反作弊的白名单里，但没有逐个游戏验证。
- **二进制没有数字签名**，个别杀毒软件可能拦截。

## 开发

### 构建

需要 Visual Studio 2022 或更新（C++ 桌面工作负载）、Go 1.22 或更新，以及一份 OBS（已安装的，或用 `client\plugin\scripts\fetch-obs.ps1` 下载的官方发布包）。

```powershell
# 插件。首次运行会下载与该 OBS 版本匹配的头文件，并从它的 DLL 生成导入库
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\build.ps1 -ObsDir "D:\path\to\OBS Studio"

# 上传进程
cd client\uploader
go build -o dist\gamecap-uploader.exe .

# 装到本机（先关闭 OBS），或打成发布用的压缩包
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\install.ps1
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\package.ps1
```

脚本没有签名，直接运行可能被 PowerShell 的执行策略拦下，所以用 `-ExecutionPolicy Bypass` 的写法。OBS 是用安装包装的话可以省略 `-ObsDir`。

仓库放在 WSL 里时，从 WSL 调用同样的脚本：

```bash
powershell.exe -ExecutionPolicy Bypass -File "$(wslpath -w client/plugin/scripts/build.ps1)" -ObsDir 'D:\path\to\OBS Studio'
client/uploader/wsl-go.sh build
```

### 测试

```bash
client/plugin/tests/run-core-tests.sh        # 插件核心逻辑（任何 C++17 编译器）
cd server && uv run pytest                   # server 和数据工具
cd client/uploader && go test ./...          # 上传进程（WSL 里用 ./wsl-go.sh test ./...）
```

集成测试不启动 OBS 界面，直接驱动 libobs 录一段带分段的视频，再核对帧日志和视频文件的实际帧数。需要先用 `build.ps1 -Tests` 构建：

```powershell
client\plugin\tests\run-obs-harness.ps1 -ObsDir "D:\path\to\OBS Studio"
client\plugin\tests\run-obs-harness.ps1 -ObsDir "D:\path\to\OBS Studio" -OutputId mp4_output -Ext mp4
```

WSL 里对应的是 `client/plugin/tests/run-obs-harness.sh`，还可以指定编码器（如 `obs_nvenc_hevc_tex`）和回放一段视频作为画面。

键鼠采集、焦点判断、设置窗口和场景的自动配置依赖真实的 OBS 界面和游戏，自动化测试覆盖不到，改动后需要实际录一段确认。

### CI 与发布

- 每次推送和 PR 都会跑 [`.github/workflows/ci.yml`](.github/workflows/ci.yml)：上面三组测试，加上插件的 Windows 构建和集成测试。CI 机器上没有 OBS，会下载官方发布包。构建针对支持的最低版本 OBS 31.0：OBS 会拒绝加载用更新版本编译的插件，所以不能用新版本构建。构建出的同一份二进制还会放进 OBS 31.1、32.2、33.0 里各跑一遍集成测试。
- 发布新版本：改 `client/plugin/src/obs/version.h` 里的版本号并提交，然后打同名标签推送，例如 `git tag v0.2.0 && git push origin v0.2.0`。[`release.yml`](.github/workflows/release.yml) 会构建并把安装包挂到 Release 上。标签和版本号不一致时发布会失败。
