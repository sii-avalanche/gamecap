# Gamecap Server

[English](README.md) | **简体中文**

Gamecap 服务端：负责并发接收多台录制机的分段上传，在接收过程中实时产出可播放的增量导出，会话完成后执行帧级一致性校验，并转换为 [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) 格式。同一 Python 包内也提供面向本地会话目录的离线命令行工具。

---

## 快速启动

需要 Python >= 3.10 及 [uv](https://docs.astral.sh/uv/)：

```bash
cd server
uv sync --frozen
uv run --no-sync gamecap-server --data /srv/gamecap --port 8080
```

在每台录制机的 OBS 中打开 **工具 → Gamecap 设置…**，将「服务器地址」设为 `http://<服务端地址>:8080`。

> [!CAUTION]
> - **无内置鉴权**：任何能访问该端口的客户端均可上传数据。仅应在可信内网或受控代理后部署。
> - **仅限单进程运行**：会话锁与后台任务队列均位于进程内存中，严禁针对同一 `--data` 目录启动多个进程或容器多副本。

---

## 启动参数

| 参数 | 默认值 | 说明 |
|---|---|---|
| `--data` | *（必填）* | 原始会话存储根目录 |
| `--host` | `0.0.0.0` | 监听地址 |
| `--port` | `8080` | 监听端口 |
| `--export-dir` | `<data>/exports/lumine` | Lumine2 格式导出根目录 |
| `--no-export` | `false` | 仅存储与校验，关闭所有导出 |
| `--no-partial-export` | `false` | 仅在会话完成后导出，关闭接收中的逐段 HLS 增量导出 |
| `--workers` | `min(CPU 核数, 4)` | 增量分段导出的并发子进程数 |
| `--finish-workers` | `1` | 已完成会话校验与最终合并的并发子进程数 |
| `--min-free-gb` | `5.0` | 最低磁盘剩余空间（GiB）；低于此值时上传返回 `507` 且导出暂缓 |
| `--tokens` | *（不启用）* | 令牌文件；给出后只接受带有效令牌的上传（见下节），文件不存在时自动创建 |

---

## 贡献者与令牌

想区分不同人上传的数据时，给每个人发一个令牌，并让 server 只接受带令牌的上传：

```bash
# 生成 3 个令牌（打印出来，同时写进文件）
uv run gamecap-server token add --tokens /srv/gamecap/tokens.json -n 3 --note "第一批"

# 带上 --tokens 启动后，没有有效令牌的上传会被拒绝
uv run gamecap-server --data /srv/gamecap --tokens /srv/gamecap/tokens.json

uv run gamecap-server token list    --tokens /srv/gamecap/tokens.json   # 编号、状态、令牌、昵称、备注
uv run gamecap-server token disable --tokens /srv/gamecap/tokens.json <令牌、编号或昵称>
uv run gamecap-server token enable  --tokens /srv/gamecap/tokens.json <令牌、编号或昵称>
```

- **令牌文件是明文 JSON**，可以直接用编辑器改（增删令牌、把 `enabled` 改成 `false`、写备注）。server 每次校验前检查文件是否变化，改完不用重启。文件权限为仅所有者可读写；能读到它的人可以冒充任何贡献者，不要放进导出目录。
- **昵称由录制者自己填**。录制者在插件设置里填令牌和昵称各一次；令牌第一次使用时昵称写进令牌文件，以后录制者改了昵称，文件和他已经上传的所有数据都跟着改。在文件里手工改昵称不会长久：录制者下次上传时会被他填的昵称覆盖。
- **导出目录里的说明文件**：每个会话旁边有一个 `<session_id>.json`，其中 `contributor` 是昵称，`contributor_id` 是由令牌算出来的 8 位编号（昵称重复时靠它区分）。这个文件里别人写的其他字段（如 `split`、`keys`）会保留。查看页面用它显示每个视频是谁贡献的。
- **不带 `--tokens` 启动**时行为和以前一样，不校验；录制者填了昵称的话照样记录和显示，但没有人核实过。
- **启用后旧版客户端无法上传**，录像留在录制机本地不会丢，升级并填好令牌后自动补传。
- 令牌随请求明文传输。server 暴露在公网时，请在前面加一层 HTTPS 反向代理。

---

## 存储布局

```text
<data>/
  sessions/<session_id>/
    meta.json, manifest.json
    seg_00000.json / .frames / .events
    2026-12-10 01-48-56.mkv             # 分段视频（沿用录制端文件名）
    server.json                         # 归属、校验和、校验报告与导出状态
    .upload/                            # 接收中临时文件（完成后清理）

<export-dir>/
  <game>/
    <session_id>.mp4                    # 最终无损合并视频
    <session_id>.macroEvents.jsonl
    <session_id>.mouseMoveToMacroEvents.jsonl
    <session_id>.json                   # 说明文件：贡献者昵称与编号（其他工具写入的字段会保留）
    <session_id>.m3u8                   # 接收中的临时 HLS 播放列表（完成后删除）
    <session_id>.parts/                 # 接收中的临时 CMAF 分段（完成后删除）
```

- **唯一事实来源**：原始会话目录与录制端本地格式完全一致（见 [docs/data-format.md](../docs/data-format.md)），导出结果随时可重新生成。
- **游戏目录命名规则**：
  - **Windows**：优先取可执行文件名（如 `yuanshen.exe` → `yuanshen/`），避免窗口标题随语言/版本变化；缺失时回退到窗口标题。
  - **macOS**：优先取应用名称（如 `Baba Is You` → `baba_is_you/`），避免底层引擎名冲突。

---

## 处理流程

### 1. 接收中增量导出（HLS）

默认开启（可用 `--no-partial-export` 关闭）。每封存一个分段，服务端立即延长可播放预览：

1. 将该段无损重封装为分片 MP4（CMAF）写入 `<session_id>.parts/`，时间戳对齐到会话统一 `n / fps` 时间轴，同一会话各段共享同一份 `init-*.mp4` 头。
2. 原子重写两个事件 JSONL，包含截至当前所有已到达分段的事件。
3. 原子替换 `<session_id>.m3u8`（HLS VOD 点播列表，按关键帧切分为不少于 2 秒的字节范围片段 `#EXT-X-BYTERANGE`，起播和拖动进度只需拉取单个 GOP，无需等待整段 60 秒视频下载完毕）。

说明：
- 播放列表可直接由 `ffmpeg`、PyAV、Safari 或 `hls.js` 读取；单段处理开销仅与该段大小有关，与会话总时长无关。
- 分段严格按序导出；若某段无法导出（如缺失视频），增量导出停在其前（原因记入 `server.json` 的 `partial.failed`），不影响会话完成后的校验与最终导出。
- 通过 `ffmpeg` 读取含 B 帧的 HLS 播放列表时，整体可能存在 1–2 帧显示偏移（浏览器与最终 MP4 无此偏移）；分段边界音频可能存在约 10 ms 的半包空隙。

### 2. 会话完成、校验与最终导出

收到客户端 `POST /api/v1/sessions/{sid}/complete` 后依次执行：

1. **一致性校验**：核对视频实际帧数与 `.frames` 记录数、段间 PTS/CTS 连续性、关键帧起始与事件时间范围，结果写入 `server.json`（不通过仅标记，不丢弃数据）。
   - 最后一段因停止时机导致的 1–2 帧尾部差异视为通过，记录在 `validation.tail_diff`，导出时仅保留两边共有帧。
2. **最终导出**：将所有分段视频无损拼接（stream copy，不重编码）为 `<session_id>.mp4`，写出最终 JSONL，并清理临时 `.m3u8` 和 `.parts/`。
3. **重启断点恢复**：启动时自动补跑未完成任务（活跃会话未导出分段、已收完未校验会话、已校验未导出会话）；已失败的导出不自动重试。

---

## 并发与数据可靠性保证

- **流式写盘**：上传分片边收边落盘，不在内存中攒整块数据，多机高并发上传时内存占用保持平稳；断线重连后从服务端已收字节位置续传。
- **子进程隔离**：分段导出、校验与最终合并均在独立子进程内运行，损坏视频导致底层解码库崩溃时不会影响主进程和其他会话。
- **双队列隔离**：同一会话内串行保序，不同会话并行处理（`--workers`）；长会话最终合并走独立队列（`--finish-workers`），避免阻塞其他机器新到分段。
- **落盘确认**：向客户端返回封存确认前强制 `fsync` 落盘，确保录制端按保留期清理本地副本前数据已安全持久化。
- **磁盘空间保护**：剩余空间低于 `--min-free-gb` 时，上传返回 HTTP `507`（客户端保留本地文件稍后重试），导出任务暂缓并每 10 分钟复检，空间恢复后自动补跑。

---

## 监控与查询接口

```bash
curl http://localhost:8080/healthz                      # 存活检查与磁盘状态
curl http://localhost:8080/api/v1/sessions              # 会话摘要、任务队列与磁盘状态
curl http://localhost:8080/api/v1/sessions/<session_id> # 单个会话详情
```

`GET /api/v1/sessions` 关键运维指标：
- `jobs`：`advance`（增量导出）与 `finish`（完成校验合并）的等待/运行计数，以及最长等待时间 `oldest_waiting_s`（持续增长说明应调大 `--workers`）。
- 会话级 `pending_segments` / `partial_segments`：活跃录制的增量导出进度与积压。
- `disk`：`free_bytes`、`min_free_bytes` 与 `accepting_uploads`（同时暴露于 `GET /healthz`）。

---

## 与 Lumine2-data 原数据集的差异

命名、字段、Windows 虚拟键码与毫秒时间单位均按 [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) 规范生成，以下三项采集层差异无法通过转换消除：

- **无按键自动重复**：长按按键仅记一次按下事件，不含系统连发重复事件。
- **仅前台采集**：游戏失焦时为所有按住的键鼠补发抬起事件，回到前台时为仍按住的输入补发按下事件，保证事件流自洽。
- **光标可见性**：绝对光标坐标仅在光标可见（如菜单）时记录，并已由游戏窗口尺寸换算至视频分辨率。

视频全程不重编码，码率与编码参数保持录制原样，时间戳精确重建为 `n / fps`。

---

## 离线命令行工具与测试

以下命令可直接对本机或服务端任意会话目录运行：

```bash
uv run gamecap-verify <会话目录> [--strict-tail]   # 一致性与视频实际帧数校验
uv run gamecap-aggregate <会话目录> -o out.jsonl   # 按帧聚合输出 JSONL
uv run gamecap-export-lumine <会话目录> <输出目录>  # 单独导出为 Lumine2 格式
```

运行完整测试套件（合成真实编码视频并端到端覆盖上传、校验与导出）：

```bash
uv run pytest
```

协议与格式细节见 [docs/upload-protocol.md](../docs/upload-protocol.md) 与 [docs/data-format.md](../docs/data-format.md)。
