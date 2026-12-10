# gamecap

用 OBS 录游戏，同时记录键盘和鼠标输入，并保证每个输入事件都能对应到确切的视频帧。录制按时长分段，边录边上传到 server；server 校验后存盘，并转换成 [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) 的格式。

| 目录 | 内容 |
|---|---|
| `client/plugin` | OBS 插件（C++，Windows 和 macOS）：逐帧时间戳、键鼠采集、分段、设置窗口 |
| `client/uploader` | 上传进程（Go）：分块续传，上传确认后按保留期清理本地文件 |
| `server` | 存储服务和数据工具（Python）：接收、校验、导出，见 [server/README.md](server/README.md) |
| `docs` | [本地数据格式](docs/data-format.md)、[上传协议](docs/upload-protocol.md) |

## 录制端：安装和使用

要求 OBS Studio 31 或更新，系统是 Windows 10/11 64 位，或 macOS 12.5 及以上（Apple 芯片和 Intel 都支持）。两个系统录出来的数据格式相同。

### 安装（Windows）

1. 从 [Releases](https://github.com/sii-avalanche/gamecap/releases) 下载 `gamecap-<版本>-windows-x64.zip`。
2. 关闭 OBS，把压缩包里的 `gamecap` 文件夹复制到 `C:\ProgramData\obs-studio\plugins\` 下（没有这个文件夹就新建）。
3. 启动 OBS。"工具"菜单里出现"Gamecap 设置…"就是装好了。

这个位置和 OBS 装在哪里无关。便携模式的 OBS 不读取它，放法见压缩包里的 `INSTALL.txt`。卸载时删掉这个文件夹即可。

### 安装（macOS）

1. 从 [Releases](https://github.com/sii-avalanche/gamecap/releases) 下载 `gamecap-<版本>-macos-universal.zip`。
2. 退出 OBS，把压缩包里的 `gamecap.plugin` 复制到 `~/Library/Application Support/obs-studio/plugins/` 下（没有这个文件夹就新建）。
3. 插件没有经过 Apple 公证，下载下来的包要先去掉隔离标记，否则 OBS 加载不了：

   ```bash
   xattr -dr com.apple.quarantine ~/Library/Application\ Support/obs-studio/plugins/gamecap.plugin
   ```

4. 启动 OBS。"工具"菜单里出现"Gamecap 设置…"就是装好了。
5. 在"系统设置 → 隐私与安全性 → 输入监控"里打开 OBS 的开关，然后重新启动 OBS。没有这个权限时录不到键盘输入；"Gamecap 设置"窗口里的"输入监控权限"一行会显示当前状态。

卸载时删掉 `gamecap.plugin` 即可。

macOS 上和 Windows 不同的地方：

- **必须在设置里选游戏。** macOS 的 OBS 没有"游戏捕获"源，也就没有"自动"模式。没选游戏时不记录任何键鼠输入。
- **画面来自"macOS 屏幕采集"源。** 选中游戏并确定后，插件把当前场景里的这个源设成按应用采集所选游戏：画面是整块屏幕，上面只有这个游戏的窗口。游戏的声音由同一个源带出，不另加音频源。
- **键码换算成 PC 键盘的编码。** Command 记作 Windows 键，Option 记作 Alt，细节见[数据格式文档](docs/data-format.md)。

### 第一次使用

1. 先打开游戏，再打开 OBS 的"工具 → Gamecap 设置…"。
2. 在"游戏窗口"里选中这个游戏，填上"服务器地址"（没有 server 就留空），点确定。
3. 正常开始和停止录制。

点确定时，插件会替你把场景配好：

- 当前场景的"游戏捕获"源指向所选游戏，场景里没有就新建一个（macOS 上是"macOS 屏幕采集"源）。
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

设置保存在 `%APPDATA%\obs-studio\plugin_config\gamecap\config.json`（macOS 上是 `~/Library/Application Support/obs-studio/plugin_config/gamecap/config.json`），各键的名字见 [client/plugin/src/obs/config.cpp](client/plugin/src/obs/config.cpp)。

### 对 OBS 设置的要求

- 录制类型用"标准"，不要用"自定义输出（FFmpeg）"。
- 录像质量不要选"无损"（那种模式下插件无法采集）。选"与串流画质相同"时能采集，但插件无法替你设置录像编码。
- 录像格式 MKV、混合 MP4、混合 MOV 都可以。OBS 33 之前的版本请用 MKV：那些版本写混合 MP4 / MOV 时，每个文件会漏掉最后一帧，帧日志就和视频对不上了。插件会在日志里提醒。
- 录像编码默认由插件设成 HEVC，需要支持硬件 HEVC 编码的显卡（NVIDIA GTX 10 系及以后、较新的 AMD 显卡）。没有时沿用 OBS 原来的编码器。macOS 上用系统自带的硬件 HEVC 编码器。

码率由 OBS 的录像质量设置决定。实测 1080p60、"高质量，中等文件大小"档位下，H.264 约 10 到 12 Mbps，HEVC 再小两成左右；画面复杂的游戏会更高。上行带宽低于码率时不会丢数据，只是本地积压，录完后继续传。

## 服务端

```bash
cd server
uv run gamecap-server --data /srv/gamecap --port 8080
```

录制还在进行时，每收到一段就把已到达的部分导出成可以播放的形式；收到完整的会话后自动校验，并导出成 Lumine2-data 的布局（一个 MP4 加两个事件文件）。多台机器可以同时上传。存储布局、导出与原数据集的差异、查询接口都在 [server/README.md](server/README.md) 里。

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
- 输入在 Windows 上通过 Raw Input 采集，收到的瞬间用同一个时钟记时；在 macOS 上通过只读的事件监听采集，直接使用系统给每个事件打的时间戳，它和 OBS 用的是同一个时钟。
- 插件每到设定时长就让 OBS 在下一个关键帧处换文件。每段对应一个视频文件、一份帧时间戳、一份事件日志，三者覆盖同一时间区间。
- server 入库时核对帧日志和视频里的实际帧数，对不上的会话会被标记。

在一段真实录制上的测量：帧间隔与 1/60 秒没有偏差；鼠标移动到画面变化的延迟是 2 到 3 帧，各段一致，没有随时间漂移。这个延迟是游戏处理输入、渲染、被采集的真实耗时。

## 已知的限制

- **鼠标事件的时间粒度约 8 毫秒。** Windows 11 会对后台程序读取的原始鼠标输入做合并和限速，录制时 OBS 正是后台程序。位移按系统的说法是合并后发出而不是丢弃；Lumine2-data 的数据也是这个粒度。键盘不受影响。
- **录制结尾可能少一两帧。** 开了 B 帧的编码器在停止录制时，最后几帧不一定连续。帧日志如实记录，处理方法见数据格式文档。
- **游戏内聊天和登录框里输入的内容也会被记录**，因为插件无法区分。
- **自动配置场景只认"游戏捕获"源。** 它对游戏最可靠，对普通桌面程序会是黑屏；要录非游戏窗口得自己加"窗口捕获"源。
- **macOS 的键鼠采集还没有在真实游戏里验证过。** 录制、分段、帧时间戳在 macOS 上有自动化测试；键鼠采集依赖系统权限和真实的输入设备，只做过光标和焦点的检查。第一次用之前，建议先用 `input_probe`（见"开发"一节）对着游戏看一眼。
- **macOS 上游戏重新启动后，画面可能是黑的。** 屏幕采集源绑定的是当时那个游戏进程。遇到时重新打开"Gamecap 设置"点一次确定，插件会让采集源重新找到游戏。
- **macOS 上滚轮的数值包含系统的滚动加速。** 快速滚动时一格可能大于 120。鼠标位移不受影响，取的是未加速的原始值；个别设备不提供原始值时改用加速后的位移，并在事件上标出。
- **macOS 上用按应用采集时，光标坐标是相对整块屏幕的。** 游戏不是全屏时，画面里游戏窗口之外的部分是黑的，光标坐标仍按整块屏幕归一化，和画面一致。
- **没有评估反作弊的影响。** Raw Input 是被动读取，游戏捕获也在主流反作弊的白名单里，但没有逐个游戏验证。
- **二进制没有数字签名**，个别杀毒软件可能拦截。

## 开发

### 构建（Windows）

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

### 构建（macOS）

需要 Xcode 命令行工具、当前版本的 Go（Go 1.22 构建出的程序在新的 macOS 上无法启动），以及一份 OBS.app（已安装的，或用 `client/plugin/scripts/fetch-obs.sh` 下载的官方发布包）。

```bash
cd client/plugin
scripts/build-uploader.sh        # 上传进程，通用二进制
scripts/build.sh --tests         # 插件和测试程序。首次运行会下载与该 OBS 版本匹配的头文件
scripts/install.sh               # 装到本机（先退出 OBS）；--uninstall 卸载
scripts/package.sh               # 打成发布用的压缩包
```

`build.sh` 默认找 `/Applications/OBS.app` 和 Steam 里的 OBS，按本机架构构建；用 `--obs` 指定别的 OBS.app。要构建通用二进制，用 `--obs-arm64` 和 `--obs-x86_64` 分别给出两种架构的 OBS.app。插件只做了临时签名，没有公证。

构建出的插件只能在不低于所用 OBS 版本的 OBS 里加载，所以发布包是针对 OBS 31.0 构建的；给自己用时针对本机的 OBS 构建即可。

`dist/input_probe <游戏的 bundle id 或可执行文件名> [秒数]` 不经过 OBS，直接把采集到的键鼠事件打印出来，用来确认权限、键码换算、鼠标原始位移和光标锁定的判断在某个游戏上是否正常。运行它的终端需要"输入监控"权限。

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

macOS 上是 `client/plugin/tests/run-obs-harness-mac.sh`，先用 `scripts/build.sh --tests` 构建：

```bash
client/plugin/tests/run-obs-harness-mac.sh                          # MKV，x264
client/plugin/tests/run-obs-harness-mac.sh mov_output mov           # 混合 MOV
client/plugin/tests/run-obs-harness-mac.sh ffmpeg_muxer mkv 17 5 com.apple.videotoolbox.videoencoder.ave.hevc
```

键鼠采集、焦点判断、设置窗口和场景的自动配置依赖真实的 OBS 界面和游戏，自动化测试覆盖不到，改动后需要实际录一段确认。

### CI 与发布

- 每次推送和 PR 都会跑 [`.github/workflows/ci.yml`](.github/workflows/ci.yml)：上面三组测试，加上插件在 Windows 和 macOS 上的构建和集成测试。CI 机器上没有 OBS，会下载官方发布包。构建针对支持的最低版本 OBS 31.0：OBS 会拒绝加载用更新版本编译的插件，所以不能用新版本构建。构建出的同一份二进制还会放进更新的 OBS 里各跑一遍集成测试（Windows 上是 31.1、32.2、33.0，macOS 上是 33.0）。
- 发布新版本：改 `client/plugin/src/obs/version.h` 里的版本号并提交，然后打同名标签推送，例如 `git tag v0.2.0 && git push origin v0.2.0`。[`release.yml`](.github/workflows/release.yml) 会构建 Windows 和 macOS 两个安装包并挂到 Release 上。标签和版本号不一致时发布会失败。
