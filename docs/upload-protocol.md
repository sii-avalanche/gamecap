# 上传协议（版本 1）

上传进程（`client/uploader`）按这份协议把会话送到 server（`server/`）。两边各有一套针对这份协议的测试。

- 基地址：配置里的 `server_url`，所有路径以 `/api/v1` 开头。
- 目前没有鉴权。每个请求带 `X-Gamecap-Client: <client_id>` 和 `User-Agent: gamecap-uploader/<版本>`，供 server 区分来源。
- 成功一律返回 2xx。除特别说明外，其他状态码表示失败，客户端稍后重试整个步骤。
- 所有操作都可以安全重复，客户端在任何一步中断后都会从头检查并续传。

## 一个会话的上传顺序

1. 上传 `meta.json`。内容变化时会再传一次。
2. 对每个已关闭的段，按序号依次：上传 `frames`、`events`、`video` 三个文件，然后确认该段。
3. 所有段确认后，确认会话。

录制进行中就会执行第 1、2 步；第 3 步在录制结束后执行。

## 接口

### `PUT /sessions/{sid}/meta`

请求体是 `meta.json` 的原文。重复调用时覆盖。

### `GET /sessions/{sid}/segments/{idx}/files/{kind}`

`kind` 为 `video`、`frames` 或 `events`。返回 server 已收到的字节数：

```json
{"size": 1048576}
```

文件不存在时返回 404，客户端按 0 处理。

### `PUT /sessions/{sid}/segments/{idx}/files/{kind}?offset=N`

请求体是从第 N 字节开始的一块数据（默认每块 8 MiB，带 `Content-Length`）。

- `offset` 等于 server 当前已收到的字节数时，追加并返回 `{"size": 新的总字节数}`。
- 不相等时返回 409 和 `{"size": 当前字节数}`，客户端从这个位置继续。同一个文件同一时间只接受一个请求写入，另一个也会得到 409。
- server 的磁盘快满时返回 507 和 `{"free_bytes": 剩余字节数}`，不写入任何数据。客户端按普通失败处理：保留本地文件，稍后重试。
- 请求中途断开时，已经收到的部分保留。客户端重试前先用上面的 `GET` 问清 server 收到了多少。

### `DELETE /sessions/{sid}/segments/{idx}/files/{kind}`

丢弃该文件已收到的内容。客户端在校验失败、或 server 上的内容比本地文件还长时调用，然后从头重传。文件不存在时返回 404 也视为成功。

### `POST /sessions/{sid}/segments/{idx}/complete`

```json
{
  "segment": { "...": "seg_NNNNN.json 的原文" },
  "files": {
    "frames": {"size": 7216, "sha256": "..."},
    "events": {"size": 127720, "sha256": "..."},
    "video":  {"size": 104857600, "sha256": "..."}
  }
}
```

server 核对每个文件的大小和 SHA-256：

- 全部一致：封存该段，返回 2xx。返回之前这一段已经写到 server 的磁盘上。
- 有不一致：返回 422 和 `{"mismatch": ["video"]}`。客户端删除这些文件并重传。

如果用户在上传前删掉了本地视频，`files` 里就没有 `video`，只上传两个日志文件。

### `POST /sessions/{sid}/complete`

```json
{
  "manifest": { "...": "manifest.json 的原文，异常结束时为 null" },
  "aborted": false,
  "segments": [0, 1, 2]
}
```

- `segments` 是已上传的段序号。
- `aborted` 为真表示 OBS 在录制中途退出：已关闭的段都已上传，最后那个未完成的段没有上传，仍留在用户本机。

另外两种情况：

- 列出的 `segments` 里有 server 没封存的段时，返回 409 和 `{"missing": [...]}`。
- 对已经确认过的会话再次调用，返回 2xx，不做任何事。

### 只读接口

- `GET /sessions`：所有会话的摘要（状态、游戏、段数、帧数、大小、校验结果、结尾帧数差 `tail_diff`、已可播放的段数 `partial_segments`、是否已导出），以及后台任务的排队情况 `jobs`。
- `GET /sessions/{sid}`：单个会话的摘要和完整状态，包括校验报告和导出文件的位置。
- `GET /healthz`（不带 `/api/v1` 前缀）：存活检查，同时返回磁盘剩余空间 `free_bytes` 和是否还在接收上传 `accepting_uploads`。

### 会话归属

第一次请求某个会话的客户端成为它的所有者。其他 `client_id` 再访问同一个会话 ID 会得到 409。

## server 入库时做的校验

协议本身只保证文件完整。下面这些检查能发现对齐被破坏的会话，在会话确认后由后台任务执行，不通过就标记异常而不是拒收：

- 视频实际帧数等于该段的 `frame_count`。最后一段允许相差不超过 2 帧：这种会话仍算通过，差值单独记在 `tail_diff` 里（见数据格式文档）。
- 段序号连续，且每段的 `first_pts` 等于上一段的 `first_pts + frame_count × timebase_num`。
- 每段的 `first_cts_ns` 等于上一段的 `end_cts_ns`。
- 每段视频的第一帧是关键帧。

实现在 `server/src/gamecap/verify.py`，也可以用 `gamecap-verify` 命令对任意会话目录单独运行。

## 客户端的本地清理

段被确认后，上传进程在本地记下确认时间，过了保留期（默认 10 分钟）才删除该段的视频和日志。会话确认且所有段都已清理后，删除会话目录。没有被 server 确认的文件永远不会被删除；没有配置 `server_url` 时什么都不删。
