# Gamecap

[English](README.md) | **简体中文**

OBS Studio 游戏数据采集插件：在录制游戏画面的同时实现帧级对齐的键鼠输入采集，并支持后台分段自动上传。

---

## 环境要求

| 项目 | 要求 |
|---|---|
| **操作系统** | Windows 10/11（64 位）或 macOS 12.5 及以上（支持 Apple 芯片与 Intel） |
| **OBS Studio** | **31.0 及以上版本** |
| **录制类型** | 标准（不可使用「自定义输出（FFmpeg）」） |
| **录像格式** | 推荐使用 **MKV**（OBS 33+ 同时支持 MKV、混合 MP4、混合 MOV） |

> [!WARNING]
> **OBS 33 之前的版本必须使用 MKV 格式。** 旧版 OBS 写入混合 MP4 / MOV 分段时会丢失每段最后一帧，导致帧日志与视频无法对齐。

---

## 安装指南

### Windows

1. 关闭 OBS Studio。
2. 在 PowerShell 中直接从 GitHub 安装或更新 *（若提示权限不足，请以管理员身份打开 PowerShell）*：
   ```powershell
   irm https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.ps1 | iex
   ```
   同时预填上传配置（未配置时 `-BaseUrl` 默认为 `http://117.135.59.65:10325`；不带参数重跑即可升级插件并保留已有配置）：
   ```powershell
   & ([scriptblock]::Create((irm https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.ps1))) `
     -Token YOUR_TOKEN -Contributor YOUR_NAME
   ```
   *（也支持 `-BaseUrl http://117.135.59.65:10325`、`-Version`、`-ObsDir "D:\Portable\OBS Studio"`、`-PluginRoot` 与 `-Uninstall`。）*

   或下载并解压发布压缩包，双击 `install.bat`（或在 PowerShell 中运行 `powershell -ExecutionPolicy Bypass -File .\install.ps1`）。
3. 启动 OBS Studio。菜单栏中出现 **工具 → Gamecap 设置…** 即表示安装成功。

<details>
<summary>手动安装与卸载（Windows）</summary>

- **手动安装**：将 `gamecap` 文件夹复制到 `C:\ProgramData\obs-studio\plugins\`（资源管理器地址栏粘贴 `%ProgramData%\obs-studio\plugins`）。便携模式 OBS 请将 `gamecap\bin\64bit\*` 复制到 `<OBS>\obs-plugins\64bit\`，将 `gamecap\data\*` 复制到 `<OBS>\data\obs-plugins\gamecap\`。
- **卸载**：关闭 OBS 后执行 `& ([scriptblock]::Create((irm https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.ps1))) -Uninstall`（或手动删除 `C:\ProgramData\obs-studio\plugins\gamecap`），配置与历史录像会被保留。

</details>

### macOS

1. 退出 OBS Studio。
2. 在「终端」直接从 GitHub 安装或更新（支持重复执行，会自动移除系统隔离属性）：
   ```bash
   curl -fsSL https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.sh | sh
   ```
   同时预填上传配置（未配置时 `--base-url` 默认为 `http://117.135.59.65:10325`；不带参数重跑即可升级插件并保留已有配置）：
   ```bash
   curl -fsSL https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.sh | sh -s -- \
     --token YOUR_TOKEN --contributor YOUR_NAME
   ```
   *（也支持 `--base-url http://117.135.59.65:10325`、`--version`、`--plugin-root` 与 `--uninstall`。）*

   或下载并解压发布压缩包，在解压目录中运行 `bash install.sh`。
3. 启动 OBS Studio，确认菜单栏出现 **工具 → Gamecap 设置…**。
4. 授予 **输入监控** 权限，否则无法采集键盘输入：
   - 打开 **系统设置 → 隐私与安全性 → 输入监控**
   - 开启 **OBS** 的开关
   - **重新启动 OBS Studio**

   *（可在 **工具 → Gamecap 设置…** 的「输入监控权限」一栏查看当前授权状态。）*

<details>
<summary>手动安装与卸载（macOS）</summary>

- **手动安装**：将 `gamecap.plugin` 复制到 `~/Library/Application Support/obs-studio/plugins/`，再执行：
  ```bash
  xattr -dr com.apple.quarantine ~/Library/Application\ Support/obs-studio/plugins/gamecap.plugin
  ```
- **卸载**：退出 OBS 后执行 `curl -fsSL https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.sh | sh -s -- --uninstall`（或手动删除 `~/Library/Application Support/obs-studio/plugins/gamecap.plugin`），配置与历史录像会被保留。

</details>

---

## 快速开始

1. **先启动要录制的游戏。**
2. 在 OBS Studio 中打开 **工具 → Gamecap 设置…**：
   - **游戏窗口**：选择当前运行的游戏。*（若列表中未显示，点击「刷新窗口列表」。）*
   - **服务器地址**：填入管理员提供的服务端地址（留空则仅本地保存，不上传也不删除）。
   - **贡献者令牌**与**昵称**：管理员发了令牌的话，填入令牌和你想显示的名字，各填一次即可。点 **保存并检查上传**，「上传状态」显示「已连接服务器，令牌有效」就说明填对了。
   - 点击 **确定**。
3. 像平时一样在 OBS 中 **开始录制** 与 **停止录制**。

> [!IMPORTANT]
> - **服务器地址必须包含 `http://` 前缀**（例如 `http://192.168.1.10:8080`），缺少协议头会导致上传失败。
> - **macOS 必须手动选择游戏。** macOS 没有自动「游戏捕获」模式，未选择游戏时不会记录任何键鼠输入。

### 自动化流程说明

- **自动配置场景与音频**：选定游戏并点击确定后，插件会自动将当前场景的采集源指向该游戏（若不存在则自动新建：Windows 为「游戏捕获」，macOS 为「macOS 屏幕采集」），同时仅录制该游戏声音并在混音器中静音桌面音频与麦克风。
- **边录边传**：录制按约 60 秒自动分段，每完成一段即在后台上传至服务器。
- **停止录制后可放心关闭 OBS**：点击「停止录制」并待按钮恢复为「开始录制」后，即可直接关闭 OBS。上传程序作为独立后台进程运行，会继续将剩余分段全部上传并完成清理后自行退出；若中途关机或断网，下次打开 OBS 时会自动断点续传。
- **自动清理本地文件**：分段经服务器确认接收后，本地副本会按保留期（默认 10 分钟）自动清理。**未被服务器确认的文件永远不会被删除。**

---

## OBS 录制设置要求

- **录制类型**：必须为 **标准**，请勿使用「自定义输出（FFmpeg）」。
- **录像质量**：请勿选择 **无损**（该模式下插件无法采集）。「与串流画质相同」可用，但插件不会接管编码器设置。
- **录像格式**：OBS 33 之前必须使用 **MKV**；OBS 33 及以上支持 MKV、混合 MP4、混合 MOV。
- **录像编码**：插件默认自动切换为本机硬件 **HEVC** 编码器（同画质下体积比 H.264 小约两成）；无硬件 HEVC 编码器时保持 OBS 原配置不变。
- **带宽说明**：1080p60「高质量，中等文件大小」档位下，HEVC 码率约 8–10 Mbps（复杂画面略高）。若上行带宽低于录制码率，不会丢数据，未传分段会在本地排队并在录制结束后继续补传。

---

## 设置项说明

在 **工具 → Gamecap 设置…** 中修改。除「录像编码」需重启 OBS 外，其余修改在下次开始录制时生效。

| 设置项 | 默认值 | 说明 |
|---|---|---|
| **游戏窗口** | 自动 *(Win)* / 未选择 *(macOS)* | 指定要录制的游戏。Windows 选「自动」时不改动场景，跟随现有「游戏捕获」源。 |
| **服务器地址** | 空 | 服务端地址，须含协议头，如 `http://192.168.1.10:8080`。留空则仅存本地，不上传不删除。 |
| **贡献者令牌** | 空 | 管理员发给你的令牌，用来说明这些录像是谁上传的。填一次即可；服务器没有启用令牌时留空。 |
| **昵称** | 空 | 你上传的录像显示的名字。填一次即可；以后改了昵称，已经上传的录像也跟着改名。 |
| **保存并检查上传** | — | 立即保存以上三项，并向服务器确认能否上传，结果显示在「上传状态」里。 |
| **上传状态** | — | 上传是否正常：已连接（以及显示成什么名字）、令牌不认识或被停用、缺少昵称、连不上服务器。传不上去的录像留在本机，问题解决后自动补传。 |
| **录制时采集键鼠输入** | 开 | 总开关。关闭后插件在录制过程中不执行任何操作。 |
| **分段时长** | 60 秒 | 单段目标时长，实际在之后的第一个关键帧处切分。 |
| **上传后本地保留** | 10 分钟 | 分段获服务器确认后，延迟多久自动删除本机视频与日志。 |
| **会话目录** | `<OBS 录像路径>/gamecap` | 会话存放根目录（`sessions/<session_id>/`）。启用采集时录像将写入此目录而非 OBS 默认录像路径。 |
| **只录所选游戏的声音** | 开 | 仅采集所选游戏音频，并在混音器中静音全局桌面音频与麦克风（可随时手动取消静音）。 |
| **录像编码** | HEVC | 自动启用本机硬件 HEVC 编码器，或选「不改动 OBS 的设置」。修改后需重启 OBS 生效。 |
| **录制分辨率** | 1080p | 把 OBS 的输出（缩放）分辨率设为该高度，宽度按画布比例计算，不会超过画布：720p / 1080p / 1440p / 2160p，或选「不改动 OBS 的设置」。点确定后立即生效（正在录制或推流时除外）。 |
| **本地占用告警阈值** | 50 GB | 本地未上传录像超过此容量时在日志中告警，但不会删除未上传数据。 |
| **自动更新 Gamecap** | 开 | 在后台检查 GitHub 新版本，并在关闭 OBS 后自动安装更新。 |
| **插件版本** | — | 当前安装版本及待安装更新状态。 |

- **配置文件路径**：
  - Windows：`%APPDATA%\obs-studio\plugin_config\gamecap\config.json`
  - macOS：`~/Library/Application Support/obs-studio/plugin_config/gamecap/config.json`
- **上传日志**（排查上传进度与报错）：`<会话目录>/uploader.log`

---

## 注意事项与已知限制

> [!CAUTION]
> **隐私提示**：只要所选游戏窗口处于前台，插件就会记录所有键盘与鼠标输入。**游戏内的聊天内容与登录账号/密码输入也会被一并记录，请注意避免在录制期间输入敏感信息。**

- **仅前台采集**：切换至其他程序时自动暂停输入采集，切回游戏后恢复。
- **macOS 游戏重启后黑屏**：屏幕采集源绑定当前游戏进程；若重启游戏后画面变黑，重新打开 **工具 → Gamecap 设置…** 点击一次 **确定** 即可恢复。
- **非游戏桌面程序（Windows）**：自动配置使用「游戏捕获」源，对普通桌面软件可能黑屏；如需录制非游戏窗口请手动添加「窗口捕获」源。
- **macOS 键码与输入差异**：`Command` 映射为 Windows 键，`Option` 映射为 `Alt`；滚轮数值含系统滚动加速；光标坐标按所采集整块屏幕归一化。
- **Windows 鼠标采样粒度**：Windows 11 会将后台程序的 Raw Input 鼠标位移合并为约 8 ms 粒度（位移合并而非丢弃）；键盘输入不受影响。
- **未进行商业代码签名**：Windows 个别杀毒软件可能误报拦截，需手动放行；尚未针对各游戏反作弊系统逐一评估。

---

## 本地会话目录结构

每次录制会在 `<会话目录>/sessions/<session_id>/` 下创建独立目录（可通过 **工具 → Gamecap：打开会话目录** 快速打开）：

```text
<会话目录>/sessions/<session_id>/
  2026-12-10 01-48-56.mkv            # 分段视频文件（约每 60 秒一段）
  seg_00000.frames / .events / .json # 每段的帧时间戳、输入事件与元信息
  meta.json                          # 会话元数据
  manifest.json                      # 正常停止录制时生成
```

---

*服务端部署与运维、数据格式规范、上传协议以及源码构建/开发文档，请参阅源码仓库中的 `server/README.md` 及 `docs/` 目录（`data-format.md`、`upload-protocol.md`、`development.md`）。*
