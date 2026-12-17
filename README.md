# wxpush

把一行提醒文字推送到你的个人微信 —— 一个零依赖的 C99 命令行小程序。

它走腾讯官方的 **iLink / ClawBot** 协议（不是企业微信、不是公众号、不是灰产网关），
协议细节与官方 npm 包 [`@tencent-weixin/openclaw-weixin`](https://www.npmjs.com/package/@tencent-weixin/openclaw-weixin)
2.4.10 及 Rust 协议 SDK 交叉核对。二维码、登录、长轮询、发消息全部直连
`https://ilinkai.weixin.qq.com/`。

## 三步上手

```bash
make build

# 1. 扫码登录（终端直接显示二维码）
./wxpush login

# 2. 在微信里给 ClawBot 发任意一条消息（必须，见下文）
./wxpush bind

# 3. 之后随时推送
./wxpush send "18:30 开会"
echo "该喝水了" | ./wxpush send
./wxpush send -t "提醒" "18:30 开会"
```

`login` 成功后会把 `bot_token` 与登录返回的 `baseurl` 写入
`~/.config/wxpush/conf.ini`（权限 0600）。`bind` 只是提前抓一次
`context_token`；日常 `send` 发现凭据缺失时，会自动完成同样的等待。

## 为什么必须先给 ClawBot 发一条消息

iLink 协议不允许 bot 凭空主动推送：每条下行消息都必须携带一个
`context_token`，而该 token 只会在**用户先发来消息**时随 `getupdates`
返回。因此：

- 从没和 ClawBot 说过话 → 没有 `context_token` → 发不出去；
- 太久没说话 → token 可能过期 → 重新发一条即可。

### 发送策略

`wxpush send` 默认直接用配置里缓存的 `context_token` 发送，发送前不做任何
`getupdates`，因此没有额外延迟。只有当服务端返回 `ret != 0` 时，才会完整拉一次
`getupdates`（最多 40 秒）刷新会话凭据，并重发一次；仍然失败就以退出码 1 结束，
并在 stderr 打印 `ret` 与 `errmsg`。刷新和重试都只做一次，不会循环。
`ret == -14` 表示登录凭据 `bot_token` 已失效，此时直接提示重新运行
`wxpush login`，不再重试。

配置里没有 `context_token` 时是另一条路径：`send` 会提示你先在微信里给 ClawBot
发一条消息，并阻塞等待最多 40 秒来获取凭据。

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
- `ret == -14`（`bot_token` 失效）打印提示重新运行 `wxpush login` 并以
  非 0 退出码结束。

## 命令

```
wxpush login [--png <path>]      终端二维码登录；--png 额外导出图片（macOS）
wxpush bind                      等待用户消息，抓取 context_token 与 wxid
wxpush send [选项] [内容]        发送；无参数时从 stdin 读取
wxpush send -t "标题" "内容"     标题与正文以换行分隔
wxpush status                    登录状态、接口地址、配置路径
wxpush daemon [--poll-timeout 35]
                                 常驻长轮询，只刷新 context_token（不发送消息）；
                                 --poll-timeout 为客户端长轮询超时秒数，默认 35
wxpush help
```

文本上限 4000 字节（UTF-8 安全边界），超长会自动拆成多条依次发送。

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
| `ilink.bot_token` | 登录凭据 |
| `ilink.to_user_id` | 用户 wxid |
| `ilink.context_token` | 会话凭据，发送必需 |
| `ilink.context_token_at` | 上次刷新时间（毫秒时间戳） |
| `ilink.channel_version` | 协议版本，默认 `2.4.10` |
| `ilink.get_updates_buf` | 长轮询游标 |

环境变量：

- `WXPUSH_CONF_DIR`：覆盖配置目录（自测用）
- `WXPUSH_ILINK_BASE`：覆盖接口地址（切换网关或联调 mock）
- `WXPUSH_POLL_TIMEOUT_MS`：daemon 初始长轮询超时（毫秒，默认 35000；
  `--poll-timeout` 优先）
- `WXPUSH_RETRY_MS` / `WXPUSH_BACKOFF_MS`：daemon 失败重试 / 退避等待毫秒数
  （默认 2000 / 30000，主要用于自测）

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
- **`ret=-3 errmsg=...` 之类**：业务失败，stderr 会原样打印 `ret` 与 `errmsg`。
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

官方后续若调整版本号或字段，只需改 `src/ilink.h` 里的
`WXPUSH_CHANNEL_VERSION`；若响应结构变化，需要同步调整解析逻辑。

## 构建与测试

```bash
make build   # clang -std=c99 -Wall -Wextra -O2，零警告
make test    # tests/selftest.sh，启动本地 mock iLink 服务器
make clean
```

自测覆盖：登录取码参数、配置落盘与 0600、baseurl 采用；bind 的
`context_token`/`from_user_id`/游标提取；sendmessage 逐字段校验；发送前不发
`getupdates`；首次发送失败后刷新并重发成功；连续失败透出 `ret`/`errmsg`；
请求头与 `X-WECHAT-UIN`；`ret=-14` 不刷新、不重试；无会话凭据提示；管道输入；
未登录；4000 字节拆分；二维码字符与行宽；daemon 的连续空响应无等待、客户端
超时立即重发且无警告、`longpolling_timeout_ms` 更新超时、失败重试与退避、
`-14` 退出、收到消息后写入 `context_token`。真实扫码不参与自动化测试。

## 代码结构

```
src/main.c            CLI 解析与命令分发
src/conf.c conf.h     配置读写（0600、原子替换）
src/http.c http.h     libcurl 封装（毫秒超时、超时标志），错误透出 HTTP code + body 前 200 字节
src/ilink.c ilink.h   协议请求层、getupdates、sendmessage
src/daemon.c          daemon 连续长轮询循环（超时、longpolling_timeout_ms、重试/退避）
src/login.c           扫码登录流程（拆分自 ilink.c，保持单文件 <300 行）
src/send.c send.h     sendmessage 报文构造、发送与失败刷新重试、4000 字节切分
src/qr.c qr.h         ANSI 半块字符二维码；macOS 下 ImageIO 导出 PNG
src/util.c util.h     base64、随机数、时间戳、UTF-8 切分、URL 编码
src/third_party/yyjson/     JSON（MIT）
src/third_party/qrcodegen/  QR 编码（Nayuki, MIT）
tests/mock_ilink.py         标准库 mock 服务器（含脚本化长轮询）
tests/selftest.sh           端到端自测
```
