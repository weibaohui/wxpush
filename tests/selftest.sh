#!/usr/bin/env bash
# wxpush 自测：用 mock iLink 服务器跑通 login / bind / send 的协议细节。
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN="$ROOT/wxpush"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/wxpush-test.XXXXXX")
LOG="$WORK/mock.log"
PORTFILE="$WORK/port"
MOCK_PID=""
DAEMON_PID=""
PORT=""
PASS=0
FAIL=0
RC=0

ok() { PASS=$((PASS + 1)); printf '  ok   %s\n' "$1"; }
bad() { FAIL=$((FAIL + 1)); printf '  FAIL %s\n' "$1"; }

stop_mock() {
    if [ -n "$MOCK_PID" ]; then
        kill "$MOCK_PID" 2>/dev/null
        wait "$MOCK_PID" 2>/dev/null
        MOCK_PID=""
    fi
}

stop_daemon() {
    if [ -n "$DAEMON_PID" ]; then
        kill "$DAEMON_PID" 2>/dev/null
        wait "$DAEMON_PID" 2>/dev/null
        DAEMON_PID=""
    fi
}

cleanup() {
    stop_daemon
    stop_mock
    rm -rf "$WORK"
}
trap cleanup EXIT

start_mock() {
    local um="${1:-message}" sm="${2:-ok}" qm="${3:-confirmed}"
    local script="${4:-}"
    stop_mock
    rm -f "$LOG" "$PORTFILE"
    MOCK_LOG="$LOG" MOCK_UPDATES="$um" MOCK_SEND="$sm" MOCK_QR="$qm" \
        MOCK_UPDATES_SCRIPT="$script" \
        python3 "$ROOT/tests/mock_ilink.py" --port-file "$PORTFILE" \
        >"$WORK/mock.out" 2>&1 &
    MOCK_PID=$!
    for _ in $(seq 1 100); do
        [ -s "$PORTFILE" ] && break
        sleep 0.05
    done
    PORT=$(cat "$PORTFILE")
    export WXPUSH_ILINK_BASE="http://127.0.0.1:$PORT"
}

# 生成一份已登录（可选已绑定）的配置
write_conf() {
    local dir="$1" token="${2-seed-token}" ctx="${3-}" wxid="${4-}"
    mkdir -p "$dir"
    chmod 700 "$dir"
    cat >"$dir/conf.ini" <<EOF
ilink.base_url=$WXPUSH_ILINK_BASE/
ilink.bot_token=$token
ilink.to_user_id=$wxid
ilink.context_token=$ctx
ilink.context_token_at=0
ilink.channel_version=2.4.10
ilink.get_updates_buf=
EOF
    chmod 600 "$dir/conf.ini"
}

run() {
    "$BIN" "$@" >"$WORK/out" 2>"$WORK/err"
    RC=$?
}

assert_rc() {
    if [ "$RC" -eq "$1" ]; then ok "$2"; else bad "$2（实际 rc=$RC）"; fi
}

assert_rc_nonzero() {
    if [ "$RC" -ne 0 ]; then ok "$1"; else bad "$1（实际 rc=0）"; fi
}

assert_out_has() {
    if grep -qF -- "$1" "$WORK/out"; then ok "$2"; else bad "$2"; fi
}

assert_err_has() {
    if grep -qF -- "$1" "$WORK/err"; then ok "$2"; else bad "$2"; fi
}

assert_err_not_has() {
    if grep -qF -- "$1" "$WORK/err"; then
        bad "$2（stderr 含「$1」：$(tr '\n' ' ' <"$WORK/err")）"
    else
        ok "$2"
    fi
}

assert_conf() {
    if grep -qxF -- "$1" "$WXPUSH_CONF_DIR/conf.ini"; then ok "$2"; else bad "$2"; fi
}

# $1 描述，$2 一段 python 代码；日志路径通过 LOG 环境变量传入
check_log() {
    if LOG="$LOG" python3 -c "$2"; then ok "$1"; else bad "$1"; fi
}

conf_mode() {
    stat -f '%Lp' "$1" 2>/dev/null || stat -c '%a' "$1" 2>/dev/null
}

# ---- daemon 辅助：后台进程、日志等待与请求间隔断言 ----

count_updates() { grep -c '/getupdates' "$LOG" 2>/dev/null || true; }

wait_updates() { # $1 需要的 getupdates 次数，$2 最多等待的 50ms 轮数
    local need="$1" tries="${2:-100}" i
    for ((i = 0; i < tries; i++)); do
        [ "$(count_updates)" -ge "$need" ] && return 0
        sleep 0.05
    done
    return 1
}

start_daemon() {
    stop_daemon
    : >"$WORK/dout"
    : >"$WORK/derr"
    "$BIN" daemon "$@" >"$WORK/dout" 2>"$WORK/derr" &
    DAEMON_PID=$!
}

# $1 描述，$2 次数，$3 等待轮数
check_updates() {
    if wait_updates "$2" "${3:-100}"; then
        ok "$1"
    else
        bad "$1（只有 $(count_updates) 次 getupdates）"
    fi
}

# $1 起始下标 $2 结束下标（0 起）$3 描述 $4 最小间隔秒 $5 最大间隔秒
check_gap() {
    if LOG="$LOG" python3 - "$1" "$2" "$4" "$5" <<'PY'
import json, os, sys
a, b = int(sys.argv[1]), int(sys.argv[2])
lo, hi = float(sys.argv[3]), float(sys.argv[4])
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
if len(u) <= max(a, b):
    sys.exit(1)
gap = u[b]["ts"] - u[a]["ts"]
sys.exit(0 if lo <= gap <= hi else 1)
PY
    then
        ok "$3"
    else
        bad "$3"
    fi
}

assert_derr_no_err() {
    if grep -qE '警告|错误' "$WORK/derr"; then
        bad "$1（stderr 有错误：$(tr '\n' ' ' <"$WORK/derr")）"
    else
        ok "$1"
    fi
}

assert_derr_has() {
    if grep -qF -- "$1" "$WORK/derr"; then ok "$2"; else bad "$2"; fi
}

assert_dout_has() {
    if grep -qF -- "$1" "$WORK/dout"; then ok "$2"; else bad "$2"; fi
}

assert_daemon_alive() {
    if [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        ok "$1"
    else
        bad "$1（daemon 已退出）"
    fi
}

echo "== 1. login：取码、落盘、baseurl 采用 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c1"
run login
assert_rc 0 "login 退出码为 0"
assert_out_has "登录成功" "login 输出成功提示"
assert_conf "ilink.bot_token=mock-token-abc123" "bot_token 已写入配置"
assert_conf "ilink.base_url=http://127.0.0.1:$PORT/" "baseurl 被采用"
assert_conf "ilink.channel_version=2.4.10" "channel_version 已写入"
if [ "$(conf_mode "$WXPUSH_CONF_DIR/conf.ini")" = "600" ]; then
    ok "配置文件权限为 0600"
else
    bad "配置文件权限不是 0600（$(conf_mode "$WXPUSH_CONF_DIR/conf.ini")）"
fi
check_log "取码请求带 bot_type=3" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
r = [e for e in es if e["path"].endswith("/get_bot_qrcode")]
sys.exit(0 if r and r[0]["query"].get("bot_type") == ["3"] else 1)
'
check_log "取码 GET 只带公共头" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
r = [e for e in es if e["path"].endswith("/get_bot_qrcode")][0]
h = r["headers"]
sys.exit(0 if "authorization" not in h and h.get("ilink-app-id") == "bot" else 1)
'
stop_mock

echo "== 1b. login：提交时保留并发写入的最新配置字段 =="
start_mock empty ok
export WXPUSH_CONF_DIR="$WORK/c1b"
write_conf "$WXPUSH_CONF_DIR" mock-token-abc123 ctx-old wxid_user_1
python3 - "$WXPUSH_CONF_DIR/conf.ini.lock" >"$WORK/lock.ready" <<'PY' &
import fcntl, sys, time
with open(sys.argv[1], "a") as fp:
    fcntl.lockf(fp, fcntl.LOCK_EX)
    print("locked", flush=True)
    time.sleep(1.5)
PY
HOLDER_PID=$!
for ((i = 0; i < 100; i++)); do
    [ -s "$WORK/lock.ready" ] && break
    sleep 0.05
done
"$BIN" login >"$WORK/login.out" 2>"$WORK/login.err" &
LOGIN_PID=$!
for ((i = 0; i < 100; i++)); do
    grep -qF "get_qrcode_status" "$LOG" 2>/dev/null && break
    sleep 0.05
done
grep -v '^ilink.get_updates_buf=' "$WXPUSH_CONF_DIR/conf.ini" \
    >"$WXPUSH_CONF_DIR/conf.ini.new"
printf 'ilink.get_updates_buf=buf-login-keep\n' \
    >>"$WXPUSH_CONF_DIR/conf.ini.new"
mv "$WXPUSH_CONF_DIR/conf.ini.new" "$WXPUSH_CONF_DIR/conf.ini"
wait "$HOLDER_PID"
wait "$LOGIN_PID"
RC=$?
assert_rc 0 "等待配置锁后 login 成功"
assert_conf "ilink.bot_token=mock-token-abc123" "login 保存新 bot_token"
assert_conf "ilink.get_updates_buf=buf-login-keep" "login 保留并发提交的游标"
stop_mock

echo "== 2. bind：提取 context_token / from_user_id / 游标 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c2"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
run bind
assert_rc 0 "bind 退出码为 0"
assert_out_has "绑定成功" "bind 输出绑定成功"
assert_conf "ilink.to_user_id=wxid_user_1" "from_user_id 写入配置"
assert_conf "ilink.context_token=ctx-token-1" "context_token 写入配置"
assert_conf "ilink.get_updates_buf=buf-2" "轮询游标写入配置"
check_log "getupdates 请求含 base_info.channel_version" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
r = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if r and r[0]["method"] == "POST"
         and r[0]["body"]["base_info"]["channel_version"] == "2.4.10" else 1)
'
check_log "getupdates 带 Bearer token" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
r = [e for e in es if e["path"].endswith("/getupdates")][0]
sys.exit(0 if r["headers"].get("authorization") == "Bearer seed-token" else 1)
'
stop_mock

echo "== 2a. bind：首次请求超过客户端超时，下一轮拿到消息 =="
SCRIPT_2A="$WORK/script_2a.json"
cat >"$SCRIPT_2A" <<'EOF'
[
  {"delay_ms": 1500, "json": {"ret": 0, "msgs": []}},
  {"json": {"ret": 0, "get_updates_buf": "buf-2a", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_2a",
     "context_token": "ctx-token-2a",
     "item_list": [{"type": 1, "text_item": {"text": "hi"}}]}
  ]}}
]
EOF
start_mock script ok confirmed "$SCRIPT_2A"
export WXPUSH_CONF_DIR="$WORK/c2a"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
export WXPUSH_POLL_TIMEOUT_MS=500
run bind --wait 10
unset WXPUSH_POLL_TIMEOUT_MS
assert_rc 0 "超时后下一轮拿到消息，bind 成功"
assert_out_has "绑定成功" "输出绑定成功"
assert_conf "ilink.context_token=ctx-token-2a" "新 context_token 写入配置"
assert_err_not_has "请求超时" "客户端超时不打印「请求超时」"
check_log "超时后至少发出两次 getupdates" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) >= 2 else 1)
'
stop_mock

echo "== 2b. bind：窗口内一直无消息，结束后提示去微信发消息 =="
SCRIPT_2B="$WORK/script_2b.json"
cat >"$SCRIPT_2B" <<'EOF'
[
  {"delay_ms": 250, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_2B"
export WXPUSH_CONF_DIR="$WORK/c2b"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
run bind --wait 2
assert_rc_nonzero "窗口结束无消息时退出码非 0"
assert_err_has "没有收到消息" "提示没有收到消息"
assert_err_has "ClawBot" "提示先给 ClawBot 发消息"
check_log "窗口内循环请求次数 > 1" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) > 1 else 1)
'
stop_mock

echo "== 2c. bind：一次普通错误后重试成功 =="
SCRIPT_2C="$WORK/script_2c.json"
cat >"$SCRIPT_2C" <<'EOF'
[
  {"json": {"ret": -5, "errmsg": "mock transient failure"}},
  {"json": {"ret": 0, "get_updates_buf": "buf-2c", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_2c",
     "context_token": "ctx-token-2c",
     "item_list": [{"type": 1, "text_item": {"text": "hi"}}]}
  ]}}
]
EOF
start_mock script ok confirmed "$SCRIPT_2C"
export WXPUSH_CONF_DIR="$WORK/c2c"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
export WXPUSH_RETRY_MS=200
run bind --wait 5
unset WXPUSH_RETRY_MS
assert_rc 0 "普通错误后重试成功"
assert_conf "ilink.context_token=ctx-token-2c" "重试后写入 context_token"
assert_err_has "mock transient failure" "错误以警告形式打印"
check_log "错误后恰好重试一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 2 else 1)
'
check_gap 0 1 "重试间隔约 200ms" 0.15 1.0
stop_mock

echo "== 2d. bind：ret=-14 只请求一次并提示重新登录 =="
start_mock expired ok
export WXPUSH_CONF_DIR="$WORK/c2d"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
run bind --wait 5
assert_rc_nonzero "-14 时 bind 退出码非 0"
assert_err_has "重新运行 wxpush login" "-14 时提示重新运行 login"
check_log "-14 时只请求一次 getupdates" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 1 else 1)
'
stop_mock

echo "== 3. send：sendmessage 字段逐项校验 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c3"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run send "hello world"
assert_rc 0 "send 退出码为 0"
assert_out_has "已发送" "send 输出已发送"
check_log "sendmessage 报文完整" '
import json, os, re, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
if len(s) != 1:
    sys.exit(1)
b = s[0]["body"]
m = b["msg"]
ok = (m["to_user_id"] == "wxid_user_1"
      and m["from_user_id"] == ""
      and re.fullmatch("[0-9a-f]{32}", m["client_id"]) is not None
      and m["message_type"] == 2
      and m["message_state"] == 2
      and m["context_token"] == "ctx-token-1"
      and m["item_list"][0]["type"] == 1
      and m["item_list"][0]["text_item"]["text"] == "hello world"
      and b["base_info"]["channel_version"] == "2.4.10")
sys.exit(0 if ok else 1)
'
check_log "发送前没有 getupdates 请求" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 0 else 1)
'
check_log "请求头与 X-WECHAT-UIN 正确" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")][0]
h = s["headers"]
ok = (h.get("ilink-app-id") == "bot"
      and h.get("ilink-app-clientversion") == "132106"
      and h.get("authorizationtype") == "ilink_bot_token"
      and h.get("authorization") == "Bearer seed-token"
      and h.get("content-type") == "application/json"
      and s["uin_decoded"] is not None
      and s["uin_decoded"].isdigit())
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 4. ret=-14：提示重新登录且不重试 =="
start_mock message expired
export WXPUSH_CONF_DIR="$WORK/c4"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run send "x"
assert_rc_nonzero "-14 时退出码非 0"
assert_err_has "重新" "-14 时提示重新登录"
assert_err_has "wxpush login" "-14 时提示重新运行 login"
check_log "-14 时只尝试一次发送且不刷新" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 0 else 1)
'
stop_mock

echo "== 5. sendmessage ret!=0：刷新一次后重发，仍失败则透出 errmsg =="
start_mock message error
export WXPUSH_CONF_DIR="$WORK/c5"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run send "x"
assert_rc_nonzero "业务失败时退出码非 0"
assert_err_has "mock send failure" "stderr 含 errmsg"
assert_err_has "-3" "stderr 含 ret 码"
check_log "恰好发送两次且只刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 2 and len(u) == 1 else 1)
'
stop_mock

echo "== 5b. 首次发送失败后刷新并重发成功 =="
start_mock message fail-once
export WXPUSH_CONF_DIR="$WORK/c5b"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run send "retry me"
assert_rc 0 "刷新后重发成功退出码为 0"
assert_out_has "已发送" "重发成功后输出已发送"
check_log "日志里恰好两条 sendmessage" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(s) == 2 else 1)
'
check_log "失败后才 getupdates，随后重发" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
paths = [e["path"].rsplit("/", 1)[-1] for e in es]
want = ["sendmessage", "getupdates", "sendmessage"]
got = [p for p in paths if p in want]
sys.exit(0 if got == want else 1)
'
stop_mock

echo "== 5c. ret=-2：给出会话凭据与刷新诊断 =="
start_mock empty prepare
export WXPUSH_CONF_DIR="$WORK/c5c"
write_conf "$WXPUSH_CONF_DIR" seed-token stale-token wxid_user_1
OLD_AT=$((($(date +%s) - 200) * 1000))
grep -v '^ilink.context_token_at=' "$WXPUSH_CONF_DIR/conf.ini" \
    >"$WXPUSH_CONF_DIR/conf.ini.new"
printf 'ilink.context_token_at=%s\n' "$OLD_AT" \
    >>"$WXPUSH_CONF_DIR/conf.ini.new"
mv "$WXPUSH_CONF_DIR/conf.ini.new" "$WXPUSH_CONF_DIR/conf.ini"
run send "diagnose me"
assert_rc_nonzero "-2 时退出码非 0"
assert_err_has "prepare failed" "-2 时保留服务端 errmsg"
assert_err_has "context_token 缺失或已过期" "-2 时说明凭据含义"
assert_err_has "秒前刷新" "-2 时显示凭据年龄"
assert_err_has "没有收到可用消息" "-2 时说明刷新结果"
check_log "-2 时发送一次并尝试刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
if len(s) == 1 and len(u) == 1:
    sys.exit(0)
print(f"send={len(s)} updates={len(u)}", file=sys.stderr)
sys.exit(1)
'
run status
assert_rc 0 "status 正常输出"
assert_out_has "可能已过期" "status 标出陈旧会话凭据"
stop_mock

echo "== 5d. 未来时间戳：凭据年龄显示未知 =="
start_mock empty prepare
export WXPUSH_CONF_DIR="$WORK/c5d"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-future wxid_user_1
FUTURE_AT=$((($(date +%s) + 1000) * 1000))
grep -v '^ilink.context_token_at=' "$WXPUSH_CONF_DIR/conf.ini" \
    >"$WXPUSH_CONF_DIR/conf.ini.new"
printf 'ilink.context_token_at=%s\n' "$FUTURE_AT" \
    >>"$WXPUSH_CONF_DIR/conf.ini.new"
mv "$WXPUSH_CONF_DIR/conf.ini.new" "$WXPUSH_CONF_DIR/conf.ini"
run send "future timestamp"
assert_rc_nonzero "未来时间戳下发送失败"
assert_err_has "刷新时间未知" "send 将未来时间戳显示为未知"
assert_err_not_has "0 秒前刷新" "send 不把未来时间戳显示为刚刷新"
run status
assert_rc 0 "未来时间戳下 status 正常"
assert_out_has "刷新时间未知" "status 将未来时间戳显示为未知"
stop_mock

echo "== 6. 无 context_token 且窗口内无消息：反复等待后提示去微信发消息 =="
SCRIPT_6="$WORK/script_6.json"
cat >"$SCRIPT_6" <<'EOF'
[
  {"delay_ms": 200, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_6"
export WXPUSH_CONF_DIR="$WORK/c6"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
export WXPUSH_BIND_WAIT_MS=700 WXPUSH_POLL_TIMEOUT_MS=1000
run send "x"
unset WXPUSH_BIND_WAIT_MS WXPUSH_POLL_TIMEOUT_MS
assert_rc_nonzero "无会话凭据时退出码非 0"
assert_err_has "ClawBot" "提示给 ClawBot 发消息"
assert_err_has "微信" "提示在微信里操作"
check_log "窗口内多次 getupdates 且不发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(u) > 1 and len(s) == 0 else 1)
'
stop_mock

echo "== 6b. send 无 token：先超时、下一轮拿到消息后发送成功 =="
SCRIPT_6B="$WORK/script_6b.json"
cat >"$SCRIPT_6B" <<'EOF'
[
  {"delay_ms": 1500, "json": {"ret": 0, "msgs": []}},
  {"json": {"ret": 0, "get_updates_buf": "buf-6b", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_6b",
     "context_token": "ctx-token-6b",
     "item_list": [{"type": 1, "text_item": {"text": "hi"}}]}
  ]}}
]
EOF
start_mock script ok confirmed "$SCRIPT_6B"
export WXPUSH_CONF_DIR="$WORK/c6b"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
export WXPUSH_POLL_TIMEOUT_MS=500 WXPUSH_BIND_WAIT_MS=10000
run send "retry path"
unset WXPUSH_POLL_TIMEOUT_MS WXPUSH_BIND_WAIT_MS
assert_rc 0 "超时后拿到凭据并发送成功"
assert_out_has "已发送" "输出已发送"
assert_conf "ilink.context_token=ctx-token-6b" "send 写入新 context_token"
assert_err_not_has "请求超时" "ensure_context 超时不打印错误"
check_log "两次 getupdates 后发送一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(u) >= 2 and len(s) == 1 else 1)
'
stop_mock

echo "== 6c. 配置保存失败时仍使用刚取得的内存凭据发送 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c6c"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
: >"$WXPUSH_CONF_DIR/conf.ini.lock"
chmod 600 "$WXPUSH_CONF_DIR/conf.ini.lock"
chmod 500 "$WXPUSH_CONF_DIR"
run send "send without persistence"
RC_SAVED=$RC
chmod 700 "$WXPUSH_CONF_DIR"
RC=$RC_SAVED
assert_rc 0 "配置不可写时仍成功发送"
assert_out_has "已发送" "未落盘凭据完成发送"
assert_err_has "无法保存会话游标" "保存失败给出警告"
check_log "发送使用刚取得但未落盘的 context_token" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(s) == 1 and s[0]["body"]["msg"]["context_token"] == "ctx-token-1" else 1)
'
stop_mock

echo "== 7. 管道输入 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c7"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
printf '来自管道的内容\n' | "$BIN" send >"$WORK/out" 2>"$WORK/err"
RC=$?
assert_rc 0 "管道 send 退出码为 0"
check_log "管道内容完整" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
t = s[0]["body"]["msg"]["item_list"][0]["text_item"]["text"] if s else ""
sys.exit(0 if t == "来自管道的内容" else 1)
'
stop_mock

echo "== 8. 未登录 =="
export WXPUSH_CONF_DIR="$WORK/c8"
write_conf "$WXPUSH_CONF_DIR" "" "" ""
run send "x"
assert_rc_nonzero "未登录时退出码非 0"
assert_err_has "还没登录" "提示先运行 login"

echo "== 9. 超长文本按 4000 字节拆分 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c9"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
python3 -c 'import sys; sys.stdout.write("a" * 9000)' >"$WORK/long.txt"
"$BIN" send <"$WORK/long.txt" >"$WORK/out" 2>"$WORK/err"
RC=$?
assert_rc 0 "超长文本发送退出码为 0"
check_log "拆成 3 条且内容拼接一致" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
texts = [e["body"]["msg"]["item_list"][0]["text_item"]["text"] for e in s]
sys.exit(0 if [len(t) for t in texts] == [4000, 4000, 1000]
         and "".join(texts) == "a" * 9000 else 1)
'
stop_mock

echo "== 10. 终端二维码渲染 =="
"$BIN" qr "https://example.com/fixed" >"$WORK/qr.txt" 2>&1
RC=$?
assert_rc 0 "qr 命令退出码为 0"
if python3 - "$WORK/qr.txt" <<'PY'
import sys
lines = [l for l in open(sys.argv[1], encoding="utf-8").read().splitlines() if l]
if len(lines) < 5:
    sys.exit(1)
if len({len(l) for l in lines}) != 1:
    sys.exit(1)
allowed = set("▀▄█ ")
if any(set(l) - allowed for l in lines):
    sys.exit(1)
sys.exit(0)
PY
then
    ok "二维码非空、行宽一致、字符合法"
else
    bad "二维码渲染不符合预期"
fi

echo "== 11. make install 到临时目录 =="
INSTALL_TMP="$WORK/install"
if make -C "$ROOT" install INSTALL_DIR="$INSTALL_TMP" \
    >"$WORK/install.out" 2>&1; then
    ok "make install 退出码为 0"
else
    bad "make install 失败"
fi
if [ -x "$INSTALL_TMP/wxpush" ]; then
    ok "安装后的 wxpush 存在且可执行"
else
    bad "安装目录里没有可执行的 wxpush"
fi
if grep -qF "$INSTALL_TMP/wxpush" "$WORK/install.out"; then
    ok "输出打印实际安装路径"
else
    bad "未打印实际安装路径"
fi

echo "== 12a. daemon：连续成功空响应之间无 sleep =="
SCRIPT_A="$WORK/script_a.json"
cat >"$SCRIPT_A" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-a", "msgs": []}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_A"
export WXPUSH_CONF_DIR="$WORK/c12a"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
start_daemon --poll-timeout 5
check_updates "连续发出两次空响应请求" 2 100
stop_daemon
check_gap 0 1 "两次空响应请求间隔 < 0.5s（无 sleep）" 0 0.5
assert_derr_no_err "空响应不打印警告"
assert_conf "ilink.get_updates_buf=buf-a" "空响应游标写入共享配置"
stop_mock

echo "== 12a1. bind：等待轮询锁的时间计入总等待窗口 =="
SCRIPT_A1="$WORK/script_a1.json"
cat >"$SCRIPT_A1" <<'EOF'
[
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_A1"
export WXPUSH_CONF_DIR="$WORK/c12a1"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
start_daemon --poll-timeout 10
check_updates "daemon 已持锁开始长轮询" 1 100
T0=$(python3 -c 'import time; print(time.time())')
run bind --wait 1
T1=$(python3 -c 'import time; print(time.time())')
assert_rc_nonzero "锁被占用时 bind 按窗口失败"
if python3 -c "import sys; sys.exit(0 if 0.7 <= $T1 - $T0 <= 2.0 else 1)"; then
    ok "bind 总耗时受 1 秒窗口约束"
else
    bad "bind 等待锁超过总窗口"
fi
check_log "bind 在预算耗尽后不再发起 HTTP 请求" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 1 else 1)
'
stop_daemon
stop_mock

echo "== 12a2. daemon 后 send：使用 daemon 刷新的最新凭据 =="
SCRIPT_H="$WORK/script_h.json"
cat >"$SCRIPT_H" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-h1", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-h1", "item_list": []}
  ]}},
  {"json": {"ret": 0, "get_updates_buf": "buf-h2", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-h2", "item_list": []}
  ]}},
  {"json": {"ret": 0, "get_updates_buf": "buf-h3", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-h3", "item_list": []}
  ]}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_H"
export WXPUSH_CONF_DIR="$WORK/c12h"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-old wxid_user_1
start_daemon --poll-timeout 5
check_updates "daemon 连续处理多条消息" 4 120
stop_daemon
assert_conf "ilink.context_token=ctx-token-h3" "daemon 保存最新 context_token"
assert_conf "ilink.get_updates_buf=buf-h3" "daemon 保存最新游标"
run send "daemon handoff"
assert_rc 0 "daemon 运行后 send 成功"
check_log "send 使用 daemon 的最新 context_token" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(s) == 1 and s[0]["body"]["msg"]["context_token"] == "ctx-token-h3" else 1)
'
stop_mock

echo "== 12a3. daemon 与 send 并发：共享游标并刷新重发 =="
SCRIPT_I="$WORK/script_i.json"
cat >"$SCRIPT_I" <<'EOF'
[
  {"delay_ms": 2000, "json": {"ret": 0,
   "get_updates_buf": "buf-i-empty", "msgs": []}},
  {"json": {"ret": 0, "get_updates_buf": "buf-i-live", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-live", "item_list": []}
  ]}}
]
EOF
start_mock script fail-once confirmed "$SCRIPT_I"
export WXPUSH_CONF_DIR="$WORK/c12i"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-old wxid_user_1
start_daemon --poll-timeout 10
check_updates "daemon 先开始长轮询" 1 100
run send "concurrent refresh"
assert_rc 0 "并发时 send 刷新后成功"
assert_conf "ilink.context_token=ctx-token-live" "并发 send 使用共享凭据"
run send "second while daemon runs"
assert_rc 0 "daemon 运行时连续第二次发送成功"
check_log "send 重试与连续发送均使用新 context_token" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
ok = (len(s) == 3 and len(u) >= 2
      and all(x["body"]["msg"]["context_token"] == "ctx-token-live" for x in s[-2:]))
sys.exit(0 if ok else 1)
'
stop_daemon
stop_mock

echo "== 12a4. daemon 刷新后 send 轮询为空：仍用共享新凭据重试 =="
SCRIPT_A4="$WORK/script_a4.json"
cat >"$SCRIPT_A4" <<'EOF'
[
  {"delay_ms": 1500, "json": {"ret": 0,
   "get_updates_buf": "buf-hand-0", "msgs": []}},
  {"json": {"ret": 0, "get_updates_buf": "buf-hand-live", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-live", "item_list": []}
  ]}},
  {"json": {"ret": 0, "get_updates_buf": "buf-hand-live", "msgs": []}}
]
EOF
export MOCK_SEND_WAIT_UPDATES=2
start_mock script fail-once confirmed "$SCRIPT_A4"
unset MOCK_SEND_WAIT_UPDATES
export WXPUSH_CONF_DIR="$WORK/c12a4"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-old wxid_user_1
start_daemon --poll-timeout 10
check_updates "daemon 持锁等待首次空响应" 1 100
run send "handoff refresh"
assert_rc 0 "send 在自身轮询为空时仍重试成功"
assert_conf "ilink.context_token=ctx-token-live" "send 采用 daemon 保存的新凭据"
check_log "后续请求携带前一次保存的游标，且重试使用新凭据" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
cursors = [e["body"]["get_updates_buf"] for e in u]
ok = (
    len(s) == 2
    and s[-1]["body"]["msg"]["context_token"] == "ctx-token-live"
    and len(cursors) >= 3
    and cursors[0] == ""
    and cursors[1] == "buf-hand-0"
    and all(c == "buf-hand-live" for c in cursors[2:])
)
sys.exit(0 if ok else 1)
'
stop_daemon
stop_mock

echo "== 12b. daemon：客户端超时视为空响应，立即继续且不报错 =="
SCRIPT_B="$WORK/script_b.json"
cat >"$SCRIPT_B" <<'EOF'
[
  {"delay_ms": 2000, "json": {"ret": 0, "msgs": []}},
  {"json": {"ret": 0, "get_updates_buf": "buf-b", "msgs": []}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_B"
export WXPUSH_CONF_DIR="$WORK/c12b"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
start_daemon --poll-timeout 1
check_updates "超时后立即发下一请求并继续" 3 120
assert_daemon_alive "超时后 daemon 仍在运行"
stop_daemon
check_gap 0 1 "第 1 次约 1s 后超时重发" 0.75 2.5
check_gap 1 2 "正常响应后立即继续" 0 0.5
assert_derr_no_err "客户端超时不打印警告/错误"
stop_mock

echo "== 12c. daemon：响应 longpolling_timeout_ms 更新下一轮超时 =="
SCRIPT_C="$WORK/script_c.json"
cat >"$SCRIPT_C" <<'EOF'
[
  {"json": {"ret": 0, "msgs": [], "longpolling_timeout_ms": 1000}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_C"
export WXPUSH_CONF_DIR="$WORK/c12c"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
start_daemon --poll-timeout 10
check_updates "按 1000ms 超时后发下一请求" 3 120
stop_daemon
check_gap 1 2 "下一轮使用服务端返回的 1000ms 超时" 0.7 2.5
assert_derr_no_err "更新超时后仍无警告"
stop_mock

echo "== 12d. daemon：错误重试 2 次后第 3 次退避，之后恢复 =="
SCRIPT_D="$WORK/script_d.json"
cat >"$SCRIPT_D" <<'EOF'
[
  {"json": {"ret": -5, "errmsg": "mock fail 1"}},
  {"json": {"ret": -5, "errmsg": "mock fail 2"}},
  {"json": {"ret": -5, "errmsg": "mock fail 3"}},
  {"json": {"ret": 0, "get_updates_buf": "buf-ok", "msgs": []}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_D"
export WXPUSH_CONF_DIR="$WORK/c12d"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
export WXPUSH_RETRY_MS=200 WXPUSH_BACKOFF_MS=800
start_daemon --poll-timeout 5
unset WXPUSH_RETRY_MS WXPUSH_BACKOFF_MS
check_updates "错误后重试并在第 4 次成功" 5 150
assert_daemon_alive "多次失败后 daemon 未退出"
stop_daemon
check_gap 0 1 "第 1 次失败后约 200ms 重试" 0.15 1.0
check_gap 1 2 "第 2 次失败后约 200ms 重试" 0.15 1.0
check_gap 2 3 "第 3 次失败后约 800ms 退避" 0.65 2.5
check_gap 3 4 "成功后立即继续且计数清零" 0 0.5
assert_derr_has "mock fail 1" "失败时打印警告到 stderr"
stop_mock

echo "== 12e. daemon：ret=-14 提示重新登录并退出非 0 =="
SCRIPT_E="$WORK/script_e.json"
cat >"$SCRIPT_E" <<'EOF'
[
  {"json": {"ret": -14, "errmsg": "session timeout"}}
]
EOF
start_mock script ok confirmed "$SCRIPT_E"
export WXPUSH_CONF_DIR="$WORK/c12e"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run daemon --poll-timeout 1
assert_rc_nonzero "-14 时 daemon 退出码非 0"
assert_err_has "重新" "-14 时提示重新登录"
assert_err_has "wxpush login" "-14 时提示重新运行 login"
check_log "-14 时只请求一次 getupdates" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 1 else 1)
'
stop_mock

echo "== 12f. daemon：收到消息后写入 context_token =="
SCRIPT_F="$WORK/script_f.json"
cat >"$SCRIPT_F" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-f", "msgs": [
    {"message_type": 2, "from_user_id": "wxid_bot_self",
     "context_token": "ctx-echo", "item_list": []},
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-1",
     "item_list": [{"type": 1, "text_item": {"text": "hi"}}]}
  ]}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_F"
export WXPUSH_CONF_DIR="$WORK/c12f"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
start_daemon --poll-timeout 5
check_updates "收到消息后继续下一次轮询" 2 100
stop_daemon
assert_conf "ilink.context_token=ctx-token-1" "daemon 写入 context_token"
assert_conf "ilink.to_user_id=wxid_user_1" "daemon 写入 from_user_id"
assert_conf "ilink.get_updates_buf=buf-f" "daemon 写入轮询游标"
assert_dout_has "已刷新 context_token" "daemon 打印已刷新提示"
stop_mock

echo "== 12g. daemon：WXPUSH_POLL_TIMEOUT_MS 覆盖默认超时 =="
SCRIPT_G="$WORK/script_g.json"
cat >"$SCRIPT_G" <<'EOF'
[
  {"delay_ms": 2000, "json": {"ret": 0, "msgs": []}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_G"
export WXPUSH_CONF_DIR="$WORK/c12g"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
export WXPUSH_POLL_TIMEOUT_MS=1000
start_daemon
unset WXPUSH_POLL_TIMEOUT_MS
check_updates "环境变量超时后发出下一请求" 2 100
stop_daemon
check_gap 0 1 "通过环境变量设置约 1s 超时" 0.75 2.5
assert_derr_no_err "环境变量超时不打印警告"
stop_mock

echo "== 12j. daemon：网络错误可诊断，恢复后继续长轮询 =="
start_mock empty ok
export WXPUSH_CONF_DIR="$WORK/c12j"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
unset WXPUSH_ILINK_BASE
grep -v '^ilink.base_url=' "$WXPUSH_CONF_DIR/conf.ini" \
    >"$WXPUSH_CONF_DIR/conf.ini.new"
printf 'ilink.base_url=http://127.0.0.1:1/\n' \
    >>"$WXPUSH_CONF_DIR/conf.ini.new"
mv "$WXPUSH_CONF_DIR/conf.ini.new" "$WXPUSH_CONF_DIR/conf.ini"
export WXPUSH_RETRY_MS=100 WXPUSH_BACKOFF_MS=200
start_daemon --poll-timeout 2
for ((i = 0; i < 100; i++)); do
    grep -qF "curl code=7" "$WORK/derr" && break
    sleep 0.05
done
unset WXPUSH_RETRY_MS WXPUSH_BACKOFF_MS
assert_derr_has "无法建立到服务端的连接" "连接失败给出可读诊断"
assert_daemon_alive "连接失败后 daemon 继续重试"
export WXPUSH_ILINK_BASE="http://127.0.0.1:$PORT"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
unset WXPUSH_ILINK_BASE
check_updates "服务端恢复后继续轮询" 1 100
for ((i = 0; i < 100; i++)); do
    grep -qF "已恢复" "$WORK/derr" && break
    sleep 0.05
done
stop_daemon
assert_derr_has "已恢复" "恢复后打印继续轮询提示"
stop_mock

echo
echo "通过 ${PASS}，失败 ${FAIL}"
[ "$FAIL" -eq 0 ]
