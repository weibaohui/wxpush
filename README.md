# wxpush

把提醒文字、图片、音频和视频推送到你的个人微信 —— 一个零依赖的 C99 命令行小程序。

它走腾讯官方的 **iLink / ClawBot** 协议（不是企业微信、不是公众号、不是灰产网关），
协议细节与官方 npm 包 [`@tencent-weixin/openclaw-weixin`](https://www.npmjs.com/package/@tencent-weixin/openclaw-weixin)
2.4.10 及 Rust 协议 SDK 交叉核对。二维码、登录、长轮询、发消息直连
`https://ilinkai.weixin.qq.com/`，媒体文件按协议在本地加密后上传到微信 CDN。

## 三步上手

```bash
make build

# 1. 扫码登录（终端直接显示二维码）
./wxpush login

# 2. 在微信里给 ClawBot 发任意一条消息（必须，见下文）
./wxpush bind              # 默认在 60 秒窗口内反复长轮询
./wxpush bind --wait 120   # 也可以自定义总等待窗口（秒）

# 3. 之后随时推送
./wxpush send "18:30 开会"
echo "该喝水了" | ./wxpush send
./wxpush send -t "提醒" "18:30 开会"
./wxpush send --image /tmp/screenshot.png
./wxpush send -t "语音简报" --audio /tmp/brief.mp3
./wxpush send --video /tmp/clip.mp4
```

`login` 成功后会把 `bot_token` 与登录返回的 `baseurl` 写入
`~/.config/wxpush/conf.ini`（权限 0600）。`bind` 只是提前抓一次
`context_token`；日常 `send` 发现凭据缺失时，会自动完成同样的等待。

## 支持的内容格式

| 类型 | 支持情况 | 说明 |
| --- | --- | --- |
| 纯文本 | 支持 | 参数或 stdin 传入 UTF-8 文本；按 4000 字节自动拆分，以纯文本 `text_item` 发送 |
| 图片 | 支持 `--image` | jpg/jpeg/png/gif/webp/bmp |
| 音频 | 支持 `--audio` | mp3/wav/ogg/opus/m4a/aac/flac/amr/silk；作为可播放的文件附件发送 |
| 视频 | 支持 `--video` | mp4/mov/m4v/webm/mkv/avi；推荐 H.264/AAC MP4 |
| 原生语音气泡 | 实验性 `--voice` | silk/mp3/amr/ogg；当前微信客户端可能不显示第三方语音气泡 |
| 通用文件/文档 | 不支持 | 暂无 `--file` 附件命令，不支持发送 PDF、ZIP、DOCX 等任意文件 |
| Markdown | 不支持渲染 | 不解析 Markdown；`**粗体**`、标题、列表、代码块等会原样作为纯文本发送 |
| HTML | 不支持渲染 | 不解析 HTML；`<b>`、`<a>`、`<div>` 等标签会原样作为纯文本发送，不会生成富文本或网页 |

wxpush 只构造 iLink 的纯文本 / 媒体 item，本身不提供 Markdown 或 HTML
渲染。URL 是否在微信里自动变成可点击链接，取决于微信客户端行为。需要富文本
排版时，可先把内容渲染成图片，再用 `wxpush send --image <path>` 发送。

## bind 的等待策略

iLink 服务端对 `getupdates` 的挂起时长并不固定：同样一次请求可能 0.3 秒
返回，也可能十几秒甚至超过单次客户端超时才返回。因此 `bind` 不再「发一次
长轮询、超时即失败」，而是在一个**总等待窗口**（默认 60 秒，`--wait <秒>`
可改）内反复长轮询：

- 单次长轮询超时默认 35 秒，并跟随响应里的 `longpolling_timeout_ms`；
- 单次请求超时不会超过窗口剩余时间；
- 客户端超时视为**正常空响应**：不打印错误，立即发起下一轮；
- 普通网络 / 协议错误等 2 秒重试（环境变量 `WXPUSH_RETRY_MS` 可覆盖），
  不会因为一次抖动直接失败；
- 窗口结束仍没有消息时，提示「没有收到消息：请先在微信里给 ClawBot
  发一条任意消息」并以退出码 1 结束；
- 若已收到消息，但写回 `conf.ini` 时等待配置锁超时或配置不可写，则单独报告
  「已收到消息，但会话状态未能提交到磁盘」并以退出码 1 结束，不再误报为
  「没有收到消息」。此时凭据只存在于该进程内存，恢复责任是稍后重新运行
  `wxpush bind`；若服务端不再重放这条消息，需要在微信里给 ClawBot 再发一条
  消息后重新绑定；
- `ret == -14` 仍然立即失败，提示重新运行 `wxpush login`。

`send` 在没有 `context_token` 时走的是同一套循环，因此同样能扛住超过
35 秒的服务端挂起。若此路径已收到消息但因写回锁超时/配置不可写而未能落盘，
`send` 会给出警告并继续使用当前进程内存中的凭据完成本次发送；该凭据只对本次
命令有效，其他命令或重启后仍需稍后重新运行 `wxpush bind`（服务端不重放时需让
用户再发一条消息）。

## 为什么必须先给 ClawBot 发一条消息

iLink 协议不允许 bot 凭空主动推送：每条下行消息都必须携带一个
`context_token`，而该 token 只会在**用户先发来消息**时随 `getupdates`
返回。因此：

- 从没和 ClawBot 说过话 → 没有 `context_token` → 发不出去；
- 太久没说话 → token 可能过期 → 重新发一条即可。

### 发送策略

`wxpush send` 默认直接用配置里缓存的 `context_token` 发送，发送前不做任何
`getupdates`，因此没有额外延迟。只有当服务端返回 `ret != 0` 时，才会完整拉一次
`getupdates`（默认最多 40 秒，可用 `WXPUSH_REFRESH_TIMEOUT_MS` 调整）刷新会话
凭据，并重发一次；仍然失败就以退出码 1 结束，并在 stderr 打印 `ret` 与
`errmsg`。刷新和重试都只做一次，不会循环。
`ret == -14` 表示登录凭据 `bot_token` 已失效，此时直接提示重新运行
`wxpush login`，不再重试。

刷新失败不一定意味着没有可用凭据：只要刷新期间内存里已载入**同一会话**的新凭据，
或磁盘上已有其它进程写入的同一会话新凭据，`send` 就会采用新凭据重发一次。该规则
同样适用于刷新 `getupdates` 返回网络错误、HTTP 4xx/5xx、业务 `ret != 0`、长轮询
超时或等锁超时的情况；确实没有更新凭据时才失败，避免用同一份过期凭据无效重发。

重发前会核对当前 `bot_token` 与 `to_user_id` 是否仍与首次发送时一致，只把同一
登录主体和收件人的 `context_token` 更新当作继续原发送的依据。若刷新期间并发
`login` 或其它流程把共享配置切换到了另一个 `bot_token`/`to_user_id`，或者刷新
响应/磁盘上的收件人已变化、凭据不完整，`send` 会明确报错「刷新期间登录会话已
切换……原内容未重发」并停止，不会把原内容改发给新会话。

`sendmessage` 与刷新用的 `getupdates` 若遇到连接/DNS/传输中断等网络错误，最多
尝试 3 次、每次间隔 300 毫秒；API 业务错误、`ret=-14` 以及 HTTP 4xx/5xx
协议错误不重试。`sendmessage` 的请求体一旦已上传，客户端等待超时不会自动重试，
因为服务端可能已经处理并投递成功，重试会产生重复提醒；错误里会明确提示
“请求体已上传，服务端可能已处理”并保留 `curl code=28`。刷新 `getupdates` 的
正常长轮询超时只表示本轮没有新消息，不按网络错误处理。最终失败会区分网络/DNS
诊断（含 `curl code`）、`token` 失效、`ret=-2` 凭据过期与协议/业务错误。

配置里没有 `context_token` 时是另一条路径：`send` 会提示你先在微信里给 ClawBot
发一条消息，并在默认 60 秒的总等待窗口内反复长轮询来获取凭据（与 `bind`
共用同一套循环，见上文「bind 的等待策略」）。

`wxpush daemon` 是可选功能：它是一个常驻长轮询，只接收消息并刷新
`context_token`，本身不发送任何消息。行为与官方 Node SDK
（`@tencent-weixin/openclaw-weixin` 2.4.10）的连续长轮询一致：

- 客户端长轮询超时默认 35 秒，可用 `--poll-timeout <秒>` 或环境变量
  `WXPUSH_POLL_TIMEOUT_MS`（毫秒）覆盖；
- 响应里若带 `longpolling_timeout_ms > 0`，下一轮立即改用该值作为超时；
- 客户端等待超时视为正常空响应：不打印错误、不等待，马上发起下一轮；
- 有消息或空响应后立即继续，无额外等待，并清零连续失败计数；
- 网络 / HTTP / 业务错误（`ret != 0` 且非 `-14`）：连续第 1~2 次失败等
  2 秒重试，第 3 次失败等 30 秒退避并清零计数；
- DNS 解析失败、连接失败与建连超时会打印明确的网络诊断和 curl 错误码；
  只有请求体已发出后的等待超时才视为正常长轮询空响应；
- 每次成功响应都会原子保存最新 `get_updates_buf`，恢复后日志会提示已继续
  长轮询；
- 若已收到消息但写回锁超时/配置不可写，打印「已收到消息，但会话状态未保存到
  磁盘」警告并短暂等待后继续；该更新只保留在进程内存，其他命令或重启后不可见，
  恢复责任同 `bind`（稍后重新运行 `wxpush bind`，服务端不重放时让用户再发一条
  消息）；
- `ret == -14`（`bot_token` 失效）打印提示重新运行 `wxpush login` 并以
  非 0 退出码结束。

`daemon` 与 `send` 通过配置文件共享会话状态：`getupdates` 只在**请求前读取
快照**与**响应后合并写回**两个极短的临界区持有配置锁，HTTP 长轮询期间不持锁，
因此 daemon 正在 35 秒长轮询时，其他进程仍可立即取得 `conf.ini.lock`；`send`
在 `ret=-2` 后触发的刷新也不会被 daemon 阻塞。写回时以磁盘最新配置为基础合并：
`context_token` / `context_token_at` / `to_user_id` 仅在新时间戳不旧于磁盘时
采用，`get_updates_buf` 仅在磁盘游标仍等于本次请求发出的游标时推进（CAS，不会
回退或覆盖更新游标），`bot_token` 等其它字段保留磁盘最新值，避免旧快照整体
覆盖并发写入。`send` 每次发送前也会重新读取 daemon 刚写回的凭据；若刷新轮询
为空/超时/出错但内存或磁盘已有其它进程写入的同一会话新凭据，仍会采用共享新凭据
重发；会话身份变化时不重发。
等待锁的时间计入 bind/send 的总超时预算：读快照临界区受单次轮询预算约束，
写回临界区单次最多等 5 秒，并收敛到 bind/send 总窗口或刷新窗口的剩余时间；
daemon 没有总窗口，写回仍保留最多 5 秒等待。`login` 同样在配置锁内合并最新
游标。若轮询已取得凭据但因写回锁超时或保存失败暂时无法落盘，本次 `send` 仍会
使用内存中的新凭据重发并提示未落盘；`bind` 会明确区分「已收到但未提交」与
「未收到消息」并说明恢复责任；`daemon` 会打印警告后继续轮询。`context_token`
由服务端按时间限制，建议约 100 秒内使用；`status` 会标出已经陈旧的凭据。

## 命令

```
wxpush login [--png <path>]      终端二维码登录；--png 额外导出图片（macOS）
wxpush bind [--wait <秒>]        在总等待窗口（默认 60 秒）内反复长轮询，
                                 等待用户消息并抓取 context_token 与 wxid
wxpush send [选项] [内容]        发送；无参数时从 stdin 读取
wxpush send -t "标题" "内容"     标题与正文以换行分隔
wxpush send --image <path>       发送图片（jpg/jpeg/png/gif/webp/bmp）
wxpush send --audio <path>       发送音频（以可播放的音频文件附件发送）
wxpush send --video <path>       发送视频（建议 H.264/AAC MP4）
wxpush send --voice <path>       发送原生语音气泡（实验性，见下文）
wxpush status                    登录状态、接口地址、配置路径
wxpush daemon [--poll-timeout 35]
                                 常驻长轮询，只刷新 context_token（不发送消息）；
                                 --poll-timeout 为客户端长轮询超时秒数，默认 35
wxpush help [命令...]            显示顶层帮助或指定命令的帮助
```

所有命令与子命令都支持 `-h` / `--help`（例如 `wxpush send --help`），
帮助信息包含命令说明、用法、可用子命令、选项与示例。
`--` 之后的内容按字面处理（例如 `wxpush send -- --help` 会发送文本
`--help`）；作为选项值出现的 `-h` / `--help` 也不会被当作帮助请求（例如
`wxpush send -t --help 正文` 会以 `--help` 为标题发送）。
`wxpush qr` 在 `--` 之前会拒绝所有以 `-` 开头且长度大于 1 的参数（单独的
`-` 仍作为文本）；文本以 `-` 开头时请使用 `--`，例如 `wxpush qr -- -x`。

文本按纯文本发送（不解析 Markdown/HTML），上限 4000 字节（UTF-8 安全边界），
超长会自动拆成多条依次发送。

## 媒体消息

`wxpush send` 支持 `--image`、`--audio`、`--video` 和实验性的 `--voice`。
一次命令只能带一种媒体；可以同时附带 `-t "标题"`、一段说明文字，或通过
stdin 传入说明文字。通用文件（PDF/ZIP/DOCX 等）暂不支持，音频请使用
`--audio` 作为文件附件发送。

| 选项 | 上传 `media_type` | 发送 item | 支持扩展名 | 说明 |
| --- | --- | --- | --- | --- |
| `--image` | `1` | `image_item` | jpg/jpeg/png/gif/webp/bmp | 图片；`mid_size` 为密文大小 |
| `--audio` | `3` | `file_item` | mp3/wav/ogg/opus/m4a/aac/flac/amr/silk | 默认音频路径：作为可播放/可打开的音频文件附件发送 |
| `--video` | `2` | `video_item` | mp4/mov/m4v/webm/mkv/avi | 视频；`video_size` 为密文大小，MP4 会附带解析出的 `play_length`（毫秒） |
| `--voice` | `4` | `voice_item` | silk/mp3/amr/ogg | 实验性原生语音气泡；会解析 `encode_type`、采样率、位深与 `playtime` |

### 为什么音频默认走文件附件

腾讯官方 SDK 与协议实现都包含 `voice_item`，服务端也会接受并返回
`message_id`；但当前微信客户端普遍**不渲染第三方 bot 发出的原生 VOICE 气泡**，
用户侧可能完全看不到。为了让 `--audio` 稳定可用，默认按协议
`media_type=3`（FILE）上传并发送 `file_item`，微信里会显示为可点击播放/打开的
音频文件附件。

`--voice` 仍保留给需要实验原生语音气泡的场景，发送后会明确提示
“微信客户端当前可能不显示第三方语音气泡”。需要可靠送达请优先使用
`--audio`。

### 标题与说明文字

iLink 协议要求一条 `sendmessage` 只包含一个 item，`[text_item, image_item]`
混发会被服务端拒绝。因此带说明的媒体命令会：

1. 先按 4000 字节上限发送说明文字（标题与正文以换行分隔，超长拆成多条）；
2. 再上传并发送媒体消息。

没有标题/说明时只发送一条媒体消息。媒体命令在非交互终端且未提供文字参数时
会读取 stdin；空 stdin 视为无说明。

### 本地校验与加密上传

媒体发送前先做本地校验，失败时不会发起任何 HTTP 请求：

- 文件必须存在、是普通文件且非空；
- 扩展名必须在对应类型白名单内，文件头 magic 必须与扩展名一致；
- 默认单个文件上限 100MB（`WXPUSH_MEDIA_MAX_BYTES` 可调），避免误传超大文件。

上传流程与官方 `@tencent-weixin/openclaw-weixin` 2.4.10 对齐：

1. 计算明文大小 `rawsize`、MD5 `rawfilemd5`，生成随机 16 字节 `filekey` 与
   AES-128 密钥；用 AES-128-ECB + PKCS#7 加密，得到密文大小 `filesize`；
2. 调用 `POST ilink/bot/getuploadurl`，携带 `filekey`、`media_type`、
   `to_user_id`、`rawsize`、`rawfilemd5`、`filesize`、`no_need_thumb=true`、
   `aeskey`（十六进制）与 `base_info.channel_version`；
3. 优先使用响应里的 `upload_full_url`；若只返回 `upload_param`，则拼成
   `<cdn_base_url>/upload?encrypted_query_param=<URL 编码>&filekey=<URL 编码>`，
   `cdn_base_url` 默认 `https://novac2c.cdn.weixin.qq.com/c2c`；
4. 以 `Content-Type: application/octet-stream` POST 密文；成功条件是 HTTP 200
   且响应头含非空 `x-encrypted-param`（作为下载参数）；
5. 发送 `sendmessage`：`CDNMedia.encrypt_query_param` 填下载参数，
   `CDNMedia.aes_key` 填 `base64(十六进制密钥字符串)`，`encrypt_type=1`，
   并携带当前 `context_token` 和对应媒体 item。

### 超时、重试与失败路径

- `getuploadurl`：网络错误、请求超时或 HTTP 5xx 会自动重试一次（共 2 次），
  默认单次超时 15 秒（`WXPUSH_API_TIMEOUT_MS`）；业务失败打印 `ret`/`errcode`/
  `errmsg` 并提示可能是媒体权限、会话过期或频率限制；`ret=-14` 直接提示重新登录。
- CDN 上传：4xx 立即失败（透出 HTTP 状态码与 `x-error-message`/响应正文）；
  5xx、网络错误、超时、缺少 `x-encrypted-param` 最多尝试 3 次，默认单次超时
  120 秒（`WXPUSH_UPLOAD_TIMEOUT_MS`），重试间隔 1 秒
  （`WXPUSH_UPLOAD_RETRY_MS`）。
- `sendmessage`：沿用文字发送策略，连接/DNS/传输中断等网络错误最多重试 3 次
  （间隔 300 毫秒），HTTP 4xx/5xx 与业务错误不重试。请求体已上传后的客户端超时
  不自动重试，避免重复投递。业务失败时完整刷新一次 `getupdates`（刷新同样只对
  网络错误做有界重试，只要内存或磁盘已有新凭据就采用），然后用刷新后的
  `context_token` 重发**同一个已上传 CDN 引用**，不会重复上传；`ret=-14`
  不刷新、不重试。
- 服务端未返回 `message_id` 时退出码仍为 0，但 stderr 会提示消息可能未实际投递。

### 与 daemon 的协作

媒体发送会在本地校验完成后、调用 `getuploadurl` 之前重新读取共享配置，
直接复用 daemon 刚刷新的 `context_token` / `to_user_id`；每条 `sendmessage`
前还会再次读取配置。因此长期运行 `wxpush daemon` 时，CLI 媒体发送不会使用
过期快照。若媒体消息业务失败并触发刷新，重发时复用已上传的 CDN 引用，
不会再次加密上传。daemon 的长轮询期间不持有配置锁，因此媒体发送触发
`ret=-2` 刷新时也不会等待 daemon 长轮询结束。

### 实测限制与已知问题

- 真实 `getuploadurl` 元数据探测：图片请求在 1B / 1MB / 20MB / 100MB / 200MB
  下均返回 `upload_full_url`，该阶段未发现服务端拒绝大小；这不代表 CDN 或
  微信客户端一定能展示同等大小的文件。CLI 默认 100MB 上限是本地安全阀，
  可按需调整，但超大文件会增加内存、上传时长与失败概率。
- 真实 CDN 上传探测：一个 205,794 字节的 PNG 经 AES-128-ECB + PKCS#7 加密为
  205,808 字节后 POST，CDN 返回 HTTP 200 且 `x-encrypted-param` 非空（488 字符），
  与 mock 自测覆盖的流程一致。
- 真实客户端投递需要有效的 `context_token`（先由用户给 ClawBot 发消息）。
  若长期没有新消息，缓存凭据仍可能过期；此时给 ClawBot 发一条消息让 daemon
  刷新凭据，或重试发送即可。`send` 的刷新与重发都受有界时间约束，不会被
  daemon 的长轮询阻塞。
- 图片上传前只校验本地 magic；不同微信版本对 GIF/WebP/BMP 的展示可能不同，
  日常建议使用 PNG/JPG。
- 视频建议使用 H.264 + AAC 的 MP4；微信客户端可能二次压缩或转码。非 MP4 容器
  不解析 `play_length`，该字段会省略。
- 原生 `--voice` 受微信客户端渲染限制（见上文），属于实验性能力；音频请使用
  `--audio`。

## 定时提醒

### launchd（macOS，推荐）

`~/Library/LaunchAgents/com.example.wxpush.plist`：

```xml
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN"
  "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.example.wxpush</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/local/bin/wxpush</string>
    <string>send</string>
    <string>-t</string>
    <string>日程提醒</string>
    <string>18:30 开会</string>
  </array>
  <key>StartCalendarInterval</key>
  <dict>
    <key>Hour</key><integer>18</integer>
    <key>Minute</key><integer>25</integer>
  </dict>
  <key>StandardOutPath</key><string>/tmp/wxpush.log</string>
  <key>StandardErrorPath</key><string>/tmp/wxpush.err</string>
</dict>
</plist>
```

```bash
launchctl load ~/Library/LaunchAgents/com.example.wxpush.plist
```

### crontab（Linux / macOS 均可）

```cron
25 18 * * * /usr/local/bin/wxpush send -t "日程提醒" "18:30 开会" >>/tmp/wxpush.log 2>&1
```

### daemon 常驻 + launchd 自启

```xml
<key>Label</key><string>com.example.wxpush.daemon</string>
<key>ProgramArguments</key>
<array>
  <string>/usr/local/bin/wxpush</string>
  <string>daemon</string>
  <string>--poll-timeout</string>
  <string>35</string>
</array>
<key>RunAtLoad</key><true/>
<key>KeepAlive</key><true/>
```

```bash
launchctl load ~/Library/LaunchAgents/com.example.wxpush.daemon.plist
```

## 配置

`~/.config/wxpush/conf.ini`，`key=value`，权限强制 0600（发现更宽会告警并 chmod）：

| 键 | 说明 |
| --- | --- |
| `ilink.base_url` | 接口地址；登录返回的 `baseurl` 优先 |
| `ilink.cdn_base_url` | 媒体 CDN 基础地址，默认 `https://novac2c.cdn.weixin.qq.com/c2c`；仅当 `getuploadurl` 只返回 `upload_param` 时用于拼接上传 URL |
| `ilink.bot_token` | 登录凭据 |
| `ilink.to_user_id` | 用户 wxid |
| `ilink.context_token` | 会话凭据，发送必需 |
| `ilink.context_token_at` | 上次刷新时间（毫秒时间戳） |
| `ilink.channel_version` | 协议版本，默认 `2.4.10` |
| `ilink.get_updates_buf` | 长轮询游标 |

环境变量：

所有毫秒级超时/退避环境变量（下表带 `_MS` 的项，`WXPUSH_MEDIA_MAX_BYTES`
除外）均有 24 小时上限（86400000 毫秒）；未设置、非数字、尾随字符、溢出或
越界的值会回退默认值，避免截止时间溢出。`WXPUSH_SEND_TIMEOUT_MS`、
`WXPUSH_REFRESH_TIMEOUT_MS`、`WXPUSH_API_TIMEOUT_MS`、
`WXPUSH_UPLOAD_TIMEOUT_MS`、`WXPUSH_UPLOAD_RETRY_MS` 要求正数。

- `WXPUSH_CONF_DIR`：覆盖配置目录（自测用）
- `WXPUSH_ILINK_BASE`：覆盖接口地址（切换网关或联调 mock）
- `WXPUSH_CDN_BASE`：覆盖媒体 CDN 基础地址
- `WXPUSH_POLL_TIMEOUT_MS`：长轮询单次超时（毫秒，默认 35000；daemon 的
  `--poll-timeout` 优先）
- `WXPUSH_BIND_WAIT_MS`：bind / send 等凭据的总等待窗口（毫秒，默认 60000；
  `bind --wait` 优先，主要用于自测）
- `WXPUSH_SEND_TIMEOUT_MS`：`sendmessage` 单次请求超时（毫秒，默认 20000）；
  请求体已上传后的超时不会自动重试
- `WXPUSH_REFRESH_TIMEOUT_MS`：业务失败后刷新 `getupdates` 的总窗口（毫秒，
  默认 40000）
- `WXPUSH_RETRY_MS` / `WXPUSH_BACKOFF_MS`：失败重试 / 退避等待毫秒数
  （默认 2000 / 30000；仅用于长轮询与 daemon，`WXPUSH_BACKOFF_MS` 仅 daemon
  使用，主要用于自测）
- `WXPUSH_MEDIA_MAX_BYTES`：本地媒体文件大小上限（字节，默认 104857600）
- `WXPUSH_API_TIMEOUT_MS`：`getuploadurl` 等 API 单次超时（毫秒，默认 15000）
- `WXPUSH_UPLOAD_TIMEOUT_MS`：CDN 上传单次超时（毫秒，默认 120000）
- `WXPUSH_UPLOAD_RETRY_MS`：CDN 上传 / `getuploadurl` 重试间隔（毫秒，默认 1000）

## 退出码

| 退出码 | 含义 |
| --- | --- |
| 0 | 成功（`send` 会打印一行「已发送」） |
| 1 | 未登录、无 `context_token`、网络错误、协议错误、token 失效 |

## 常见错误

- **`bot_token 已失效，请重新运行 wxpush login`**：服务端返回 `ret == -14`。
  不要重试发送，重新扫码登录即可。
- **`还没登录，请先运行 wxpush login`**：配置里没有 `bot_token`。
- **`没有收到消息：请先在微信里给 ClawBot 发一条任意消息`**：
  缺少 `context_token`，这是协议限制，不是 bug。
- **`已收到消息，但会话状态未能提交到磁盘`**：`bind`/`send` 已收到新会话凭据，
  但写回 `conf.ini` 时等待配置锁超时或配置不可写，凭据只保留在当前进程内存。
  稍后重新运行 `wxpush bind` 重试持久化；若服务端不再重放原消息，需在微信里再给
  ClawBot 发一条消息。
- **`发送失败：刷新期间登录会话已切换……原内容未重发`**：刷新期间共享配置中的
  `bot_token` 或 `to_user_id` 已变化。为防原内容误发给新会话，本次不重发；确认
  当前登录和收件人后重新运行 `wxpush send`。
- **`获取上传地址失败：ret=... errmsg=...（可能是媒体权限...）`**：
  `getuploadurl` 业务失败；检查登录态、会话是否过期、账号是否具备媒体权限或
  是否触发频率限制。`ret=-14` 需要重新运行 `wxpush login`。
- **`CDN 上传被拒绝：HTTP 4xx：...`**：CDN 明确拒绝（格式/大小/权限等），不会
  重试；错误里会带 `x-error-message` 或响应正文。
- **`CDN 上传失败：...（已尝试 3 次）`**：CDN 5xx、网络错误、超时或响应缺少
  `x-encrypted-param`；检查网络/代理与 `WXPUSH_UPLOAD_TIMEOUT_MS`。
- **`文件内容与扩展名不符` / `文件过大`**：本地媒体校验失败，未发起任何网络
  请求；检查文件格式或调整 `WXPUSH_MEDIA_MAX_BYTES`。
- **`ret=-3 errmsg=...` 之类**：业务失败，stderr 会原样打印 `ret` 与 `errmsg`。
- **`ret=-2 errmsg=prepare failed`**：通常是 `context_token` 缺失或已过期。
  stderr 会同时显示该凭据的刷新时间；`send` 会尝试刷新一次（传输错误有界重试），
  只要刷新期间内存或磁盘已有新凭据就采用并重发一次；若仍失败会区分网络/DNS、
  长轮询未收到新消息、凭据过期和服务端错误，并提示在微信里给 ClawBot 发一条
  新消息。
- **`网络错误：Couldn't resolve host name（curl code=6...）`**：DNS 解析失败。
  检查网络、DNS 或 `ilink.base_url`；`send` 对传输错误最多尝试 3 次，daemon
  会按既有节流自动重试，恢复后继续轮询。
- **`发送请求超时：请求体已上传，服务端可能已处理...`**：`sendmessage` 已发出
  请求但客户端未等到响应；服务端可能已投递成功，为避免重复提醒不会自动重试。
  可先确认微信是否已收到，再决定是否重新发送。
- **终端二维码显示错位**：换等宽字体；或 `wxpush login --png /tmp/qr.png`
  在 macOS 上导出 PNG 并自动打开。

## 协议版本说明

`base_info.channel_version` 取值 `2.4.10`（与官方包版本一致）。
`iLink-App-ClientVersion` 按官方 `buildClientVersion` 计算：

```
(major << 16) | (minor << 8) | patch
= (2 << 16) | (4 << 8) | 10 = 132106
```

公共头固定为 `iLink-App-Id: bot`；带鉴权的 POST 额外发送
`AuthorizationType: ilink_bot_token`、`Authorization: Bearer <token>`、
`X-WECHAT-UIN: base64(随机 uint32 的十进制字符串)`。登录取码与状态轮询是
GET，只带公共头。

媒体发送使用 `ilink/bot/getuploadurl` 与 CDN `/upload`；CDN 上传只带
`Content-Type: application/octet-stream`，不携带 bot 鉴权头，媒体引用、
`aes_key`、`encrypt_type` 与 `context_token` 都在随后的 `sendmessage` 中传递。

官方后续若调整版本号或字段，只需改 `src/ilink.h` 里的
`WXPUSH_CHANNEL_VERSION`；若响应结构变化，需要同步调整解析逻辑。

## 构建与测试

```bash
make build   # clang -std=c99 -Wall -Wextra -O2，零警告
make test    # tests/selftest.sh，启动本地 mock iLink 服务器
make clean
```

自测覆盖：登录取码参数、配置落盘与 0600、baseurl 采用；bind 的
`context_token`/`from_user_id`/游标提取；bind 首次请求超时后下一轮成功、
窗口内无消息退出的循环行为、普通错误后重试、`-14` 只请求一次；sendmessage
逐字段校验；发送前不发 `getupdates`；首次发送失败后刷新并重发成功；连续失败
透出 `ret`/`errmsg`；`ret=-2` 的凭据年龄、刷新结果和状态提示；请求头与
`X-WECHAT-UIN`；`ret=-14` 不刷新、不重试；
无会话凭据时 send 走同一套等待循环；管道输入；未登录；4000 字节拆分；
二维码字符与行宽；daemon 的连续空响应无等待、客户端超时立即重发且无警告、
`longpolling_timeout_ms` 更新超时、失败重试与退避、`-14` 退出、收到消息后
写入 `context_token`、空响应也落盘游标、daemon 长时间运行后 send 采用最新
凭据、daemon 与 send 并发时合并写回、等待锁受总窗口约束、daemon 刷新后
send 的轮询为空仍使用共享新凭据重试、长轮询期间不持锁（并发进程可立即取锁、
send 在 daemon 长轮询时完成刷新重发）、`ret=-2` 刷新成功后新凭据落盘、
sendmessage/刷新传输错误有界重试与持续失败诊断、`ret=-2` 叠加网络失败诊断、
刷新返回 `ret=-5`/HTTP 500 时采用内存或磁盘新凭据重发、无新凭据时不重发并
保留协议错误诊断、刷新返回 `-14` 不重发、刷新长轮询超时按未收到新消息诊断、
sendmessage 上传后超时不自动重试、刷新退避约 300 毫秒、
写回锁等待收敛到 bind 总窗口且超时后 send 仍用内存新凭据重发、
旧快照晚写回不覆盖新凭据且游标 CAS 不回退、daemon 传输错误按既有节流恢复、
login 合并并发配置、未落盘凭据发送、未来时间戳诊断，以及独立的
`conf_merge_check` 合并单元测试。媒体部分覆盖 MD5/AES-128-ECB/PKCS#7 向量与往返、
`getuploadurl` 字段、上传密文解密还原、图片/音频/视频/原生语音 item 字段、
标题与 stdin 说明的文字先发、`upload_param` 回退与 URL 编码、
`WXPUSH_CDN_BASE` 覆盖、CDN 4xx/5xx/超时/缺头与 3 次重试、`getuploadurl`
瞬时错误重试与各类业务失败、媒体发送失败刷新重发不重传、缺 `message_id` 提示、
本地校验错误不发 HTTP、daemon 刷新后 media 复用最新 `context_token`。
真实扫码与真实微信客户端投递不参与自动化测试。

## 代码结构

```
src/main.c            CLI 解析与命令分发
src/conf.c conf.h     配置读写、配置锁与登录/轮询提交协调（0600、原子替换）
src/http.c http.h     libcurl 封装（毫秒超时、超时标志、二进制 POST、响应头抓取），错误透出 HTTP code + body 前 200 字节
src/crypto.c crypto.h MD5、AES-128-ECB、PKCS#7 填充（不引入 OpenSSL）
src/ilink.c ilink.h   协议请求层、getupdates、sendmessage
src/wait.c            bind / send 共用的总等待窗口循环长轮询
src/daemon.c          daemon 连续长轮询循环（超时、longpolling_timeout_ms、重试/退避）
src/login.c           扫码登录流程（拆分自 ilink.c，保持单文件 <300 行）
src/send.c send.h     结构化 sendmessage item 构造、发送与失败刷新重试、4000 字节切分
src/media.c media.h   本地校验、媒体元数据解析、getuploadurl、CDN 加密上传与发送
src/qr.c qr.h         ANSI 半块字符二维码；macOS 下 ImageIO 导出 PNG
src/util.c util.h     base64、随机数、时间戳、UTF-8 切分、URL 编码
src/third_party/yyjson/     JSON（MIT）
src/third_party/qrcodegen/  QR 编码（Nayuki, MIT）
tests/mock_ilink.py         标准库 mock 服务器（含脚本化长轮询、上传与 CDN 模式）
tests/crypto_check.c        MD5/AES 自检与密文解密辅助
tests/selftest.sh           端到端自测
```
