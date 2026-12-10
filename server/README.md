# server

接收上传进程送来的会话，校验后存盘，并把完成的会话转换成 [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) 的格式。同一个 Python 项目里还有读取、校验、聚合会话的命令行工具。

## 运行

需要 [uv](https://docs.astral.sh/uv/)，Python 和依赖由它安装：

```bash
cd server
uv run gamecap-server --data /srv/gamecap --port 8080
```

然后在每台录制机的 OBS 里，把"工具 → Gamecap 设置…"的"服务器地址"填成 `http://<这台机器的地址>:8080`。

| 参数 | 默认 | 含义 |
|---|---|---|
| `--data` | 必填 | 存放会话的目录 |
| `--host` | `0.0.0.0` | 监听地址 |
| `--port` | `8080` | 监听端口 |
| `--export-dir` | `<data>/exports/lumine` | Lumine2 格式的导出位置 |
| `--no-export` | | 只存储和校验，不转换 |

**目前没有鉴权**，任何能访问这个端口的人都能上传。只应在可信网络里使用。

## 存储布局

```
<data>/
  sessions/<session_id>/
    meta.json, manifest.json
    seg_00000.json / .frames / .events
    2026-12-10 01-48-56.mkv            视频，文件名沿用录制端的
    server.json                        归属、每段的校验和、校验报告、导出结果
    .upload/                           接收中的文件，会话完成后清除
  exports/lumine/<游戏的可执行文件名>/
    <session_id>.mp4
    <session_id>.macroEvents.jsonl
    <session_id>.mouseMoveToMacroEvents.jsonl
```

会话目录和录制端本机的布局相同（见 [docs/data-format.md](../docs/data-format.md)），所以下面的工具对两边都能用。原始数据是唯一的事实来源，导出文件随时可以重新生成。

## 会话完成后做什么

上传进程确认会话后，后台任务依次执行：

1. **校验**：帧记录数与视频实际帧数一致、段与段首尾相接、每段从关键帧开始、事件落在所属段的时间范围内。结果写进 `server.json`，有问题的会话标记为未通过，但数据照常保留。
2. **导出**：把各段视频无损拼成一个 MP4，把事件转成 Lumine2 的两个 JSONL。

导出目录按游戏的可执行文件名命名（`yuanshen.exe` 的会话在 `yuanshen/` 下），不用窗口标题：标题会随语言和版本变化。读不到可执行文件名时才退回到标题。macOS 上录的会话按应用名称命名（`Baba Is You` 的会话在 `baba_is_you/` 下），因为那里的可执行文件常常是引擎的名字。

录制停止的瞬间，最后一段的视频和帧记录偶尔会差一两帧（原因见 [docs/data-format.md](../docs/data-format.md)）。这种会话校验仍算通过，差值记在 `validation.tail_diff` 和会话摘要的 `tail_diff` 里，导出时只保留两边都有的帧。

server 重启时会补做上次没做完的步骤：没校验的补校验，校验过但没导出的只补导出。导出出错的会话不会自动重试。

## 导出格式与原数据集的差异

文件命名、字段、键码、时间单位都按 Lumine2-data 的说明生成。有三处无法通过转换消除：

- **没有按键自动重复**。Lumine2 的数据里按住一个键会有一连串重复的按下事件，我们每次按下只有一条。
- **只有游戏在前台时才有输入**。失去焦点时，导出会给所有按住的键和鼠标键补一条抬起；回到游戏时仍按着的键补一条按下，保证事件流自身一致。
- **光标绝对坐标只在光标可见时有**（菜单界面），已从游戏窗口尺寸换算到视频分辨率。Lumine2 是全程记录屏幕坐标。

视频方面，时间戳按帧记录重建，第 n 帧精确位于 n/60 秒；不重新编码，码率和编码参数保持录制时的原样。

## 命令行工具

```bash
uv run gamecap-verify <会话目录>                 # 一致性检查
uv run gamecap-aggregate <会话目录> -o out.jsonl  # 每帧一条记录
uv run gamecap-export-lumine <会话目录> <输出目录> # 单独导出一个会话
```

## 查询

```bash
curl http://localhost:8080/api/v1/sessions                # 所有会话的摘要
curl http://localhost:8080/api/v1/sessions/<session_id>   # 单个会话的详情
```

## 测试

```bash
uv run pytest
```

测试会用真实的编码器生成小段视频，再走一遍上传、校验、导出的完整流程。协议本身见 [docs/upload-protocol.md](../docs/upload-protocol.md)。
