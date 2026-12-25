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
    local up="${5:-full_url}" cdn="${6:-ok}"
    stop_mock
    rm -f "$LOG" "$PORTFILE"
    MOCK_LOG="$LOG" MOCK_UPDATES="$um" MOCK_SEND="$sm" MOCK_QR="$qm" \
        MOCK_UPDATES_SCRIPT="$script" \
        MOCK_UPLOAD="$up" MOCK_CDN="$cdn" \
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
ilink.cdn_base_url=$WXPUSH_ILINK_BASE/c2c
ilink.bot_token=$token
ilink.to_user_id=$wxid
ilink.context_token=$ctx
ilink.context_token_at=0
ilink.channel_version=2.4.10
ilink.get_updates_buf=
EOF
    chmod 600 "$dir/conf.ini"
}

# 原子改写会话凭据字段：$1 配置路径，$2 context_token，$3 to_user_id，$4 时间戳
set_conf_session() {
    python3 - "$1" "$2" "$3" "$4" <<'PY'
import os, sys
path, ctx, user, ts = sys.argv[1:5]
repl = {
    "ilink.context_token": ctx,
    "ilink.to_user_id": user,
    "ilink.context_token_at": ts,
}
lines = []
with open(path, encoding="utf-8") as fp:
    for line in fp:
        key = line.split("=", 1)[0]
        if key in repl:
            line = f"{key}={repl[key]}\n"
        lines.append(line)
tmp = path + ".new"
with open(tmp, "w", encoding="utf-8") as fp:
    fp.writelines(lines)
os.chmod(tmp, 0o600)
os.replace(tmp, path)
PY
}

# 原子改写配置中的任意字段：$1 配置路径，其余参数为 key=value
set_conf_fields() {
    local path="$1"
    shift
    python3 - "$path" "$@" <<'PY'
import os, sys
path = sys.argv[1]
repl = {}
for arg in sys.argv[2:]:
    key, val = arg.split("=", 1)
    repl[key] = val
lines = []
with open(path, encoding="utf-8") as fp:
    for line in fp:
        key = line.split("=", 1)[0]
        if key in repl:
            line = f"{key}={repl[key]}\n"
        lines.append(line)
tmp = path + ".new"
with open(tmp, "w", encoding="utf-8") as fp:
    fp.writelines(lines)
os.chmod(tmp, 0o600)
os.replace(tmp, path)
PY
}

run() {
    "$BIN" "$@" >"$WORK/out" 2>"$WORK/err"
    RC=$?
}

run_stdin() {
    local input="$1"
    shift
    printf '%s' "$input" | "$BIN" "$@" >"$WORK/out" 2>"$WORK/err"
    RC=$?
}

assert_rc() {
    if [ "$RC" -eq "$1" ]; then ok "$2"; else bad "$2（实际 rc=${RC}）"; fi
}

assert_rc_nonzero() {
    if [ "$RC" -ne 0 ]; then ok "$1"; else bad "$1（实际 rc=0）"; fi
}

assert_out_has() {
    if grep -qF -- "$1" "$WORK/out"; then ok "$2"; else bad "$2"; fi
}

assert_file_has() {
    if grep -qF -- "$2" "$1"; then ok "$3"; else bad "$3"; fi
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

wait_log_has() { # $1 路径片段，$2 最多等待的 50ms 轮数
    local needle="$1" tries="${2:-100}" i
    for ((i = 0; i < tries; i++)); do
        grep -qF -- "$needle" "$LOG" 2>/dev/null && return 0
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

echo "== 2e. bind：超大等待窗口回退默认值，截止时间不溢出 =="
start_mock message ok
export WXPUSH_CONF_DIR="$WORK/c2e"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
export WXPUSH_BIND_WAIT_MS=9223372036854775807
T0=$(python3 -c 'import time; print(time.time())')
run bind
T1=$(python3 -c 'import time; print(time.time())')
unset WXPUSH_BIND_WAIT_MS
assert_rc 0 "超大 WXPUSH_BIND_WAIT_MS 回退默认 60 秒窗口并绑定成功"
assert_out_has "绑定成功" "回退默认窗口后输出绑定成功"
assert_conf "ilink.context_token=ctx-token-1" "回退默认窗口后正常写入凭据"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 2.0 else 1)"; then
    ok "有消息时立即完成，不受溢出值影响"
else
    bad "超大等待窗口导致 bind 等待或溢出"
fi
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

echo "== 5e. ret=-2：刷新拿到新 context_token 后重发成功并落盘 =="
SCRIPT_5E="$WORK/script_5e.json"
cat >"$SCRIPT_5E" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-5e", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-5e", "item_list": []}
  ]}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_5E"
export WXPUSH_CONF_DIR="$WORK/c5e"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh me"
assert_rc 0 "ret=-2 刷新后重发成功"
assert_out_has "已发送" "ret=-2 重发成功后输出已发送"
assert_conf "ilink.context_token=ctx-token-5e" "新 context_token 落盘"
assert_conf "ilink.to_user_id=wxid_user_1" "同一收件人保持不变"
assert_conf "ilink.get_updates_buf=buf-5e" "新游标落盘"
check_log "首次 ret=-2 后刷新一次并携带新凭据重发" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
ok = (len(s) == 2 and len(u) == 1
      and s[0]["body"]["msg"]["context_token"] == "ctx-token-stale"
      and s[1]["body"]["msg"]["context_token"] == "ctx-token-5e")
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 5f. sendmessage 传输错误：有界重试后成功 =="
start_mock empty drop-twice
export WXPUSH_CONF_DIR="$WORK/c5f"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run send "network retry"
assert_rc 0 "连续两次连接中断后重试成功"
assert_out_has "已发送" "重试成功后输出已发送"
assert_err_has "发送请求网络失败" "重试前打印网络失败警告"
check_log "sendmessage 共尝试 3 次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(s) == 3 else 1)
'
stop_mock

echo "== 5g. 刷新 getupdates 传输错误：有界重试后刷新成功 =="
SCRIPT_5G="$WORK/script_5g.json"
cat >"$SCRIPT_5G" <<'EOF'
[
  {"drop": true},
  {"json": {"ret": 0, "get_updates_buf": "buf-5g", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-5g", "item_list": []}
  ]}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_5G"
export WXPUSH_CONF_DIR="$WORK/c5g"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh retry"
assert_rc 0 "刷新 getupdates 首次传输错误后重试成功"
assert_out_has "已发送" "刷新重试后成功输出已发送"
assert_conf "ilink.context_token=ctx-token-5g" "刷新重试后新凭据落盘"
assert_err_has "刷新会话凭据网络失败" "刷新传输错误打印重试警告"
check_log "getupdates 尝试 2 次，sendmessage 为失败加重发共 2 次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 2 and len(s) == 2
         and s[-1]["body"]["msg"]["context_token"] == "ctx-token-5g" else 1)
'
check_gap 0 1 "刷新传输错误后约 300ms 重试" 0.2 1.0
stop_mock

echo "== 5g2. 刷新连续两次传输错误：退避保持约 300ms =="
SCRIPT_5G2="$WORK/script_5g2.json"
cat >"$SCRIPT_5G2" <<'EOF'
[
  {"drop": true},
  {"drop": true},
  {"json": {"ret": 0, "get_updates_buf": "buf-5g2", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-5g2", "item_list": []}
  ]}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_5G2"
export WXPUSH_CONF_DIR="$WORK/c5g2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh retry twice"
assert_rc 0 "刷新连续两次传输错误后第三次成功"
assert_out_has "已发送" "两次退避后重发成功"
assert_conf "ilink.context_token=ctx-token-5g2" "第三次刷新写入新凭据"
check_log "getupdates 三次、sendmessage 失败加成功共两次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 3 and len(s) == 2
         and s[-1]["body"]["msg"]["context_token"] == "ctx-token-5g2" else 1)
'
check_gap 0 1 "第一次刷新重试间隔约 300ms" 0.2 1.0
check_gap 1 2 "第二次刷新重试间隔仍约 300ms" 0.2 1.0
stop_mock

echo "== 5h. 持续传输失败：有界重试后给出可读网络诊断 =="
start_mock empty drop
export WXPUSH_CONF_DIR="$WORK/c5h"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
T0=$(python3 -c 'import time; print(time.time())')
run send "always drop"
T1=$(python3 -c 'import time; print(time.time())')
assert_rc_nonzero "持续传输失败退出码非 0"
assert_err_has "网络错误" "最终错误包含网络错误诊断"
assert_err_has "curl code=" "最终错误包含 curl code"
assert_err_has "已尝试 3 次" "最终错误标明有界重试次数"
assert_err_not_has "等待会话锁超时" "不输出误导性的等锁超时"
assert_err_not_has "会话配置锁" "不输出配置锁错误"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 3.0 else 1)"; then
    ok "传输重试总耗时受有界退避约束"
else
    bad "传输重试耗时过长"
fi
check_log "sendmessage 共尝试 3 次后停止" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(s) == 3 else 1)
'
stop_mock

echo "== 5h2. 持续连接失败：curl code 与连接诊断可读 =="
export WXPUSH_CONF_DIR="$WORK/c5h2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
unset WXPUSH_ILINK_BASE
grep -v '^ilink.base_url=' "$WXPUSH_CONF_DIR/conf.ini" \
    >"$WXPUSH_CONF_DIR/conf.ini.new"
printf 'ilink.base_url=http://127.0.0.1:1/\n' \
    >>"$WXPUSH_CONF_DIR/conf.ini.new"
mv "$WXPUSH_CONF_DIR/conf.ini.new" "$WXPUSH_CONF_DIR/conf.ini"
run send "connect refused"
assert_rc_nonzero "连接被拒绝时退出码非 0"
assert_err_has "网络错误" "连接失败给出网络诊断"
assert_err_has "curl code=7" "连接失败包含 curl code"
assert_err_has "无法建立到服务端的连接" "连接失败给出可读说明"
assert_err_not_has "等待会话锁超时" "连接失败不输出等锁超时"

echo "== 5h3. HTTP 5xx 协议错误：不重试、不刷新 =="
start_mock empty http500
export WXPUSH_CONF_DIR="$WORK/c5h3"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
run send "http 500"
assert_rc_nonzero "HTTP 500 退出码非 0"
assert_err_has "HTTP 500" "透出 HTTP 状态码"
check_log "HTTP 500 只请求一次 sendmessage 且不刷新" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 0 else 1)
'
stop_mock

echo "== 5i. ret=-2 刷新持续网络失败：区分凭据过期与网络错误 =="
SCRIPT_5I="$WORK/script_5i.json"
cat >"$SCRIPT_5I" <<'EOF'
[
  {"drop": true}
]
EOF
start_mock script prepare confirmed "$SCRIPT_5I"
export WXPUSH_CONF_DIR="$WORK/c5i"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "prepare plus network down"
assert_rc_nonzero "ret=-2 且刷新网络失败时退出码非 0"
assert_err_has "prepare failed" "保留 ret=-2 errmsg"
assert_err_has "context_token 缺失或已过期" "说明凭据过期含义"
assert_err_has "刷新会话凭据失败" "标明刷新阶段失败"
assert_err_has "网络错误" "区分出网络错误"
assert_err_has "curl code=" "包含 curl code"
assert_err_not_has "等待会话锁超时" "不输出误导性的等锁超时"
check_log "首次发送 1 次，getupdates 有界重试 3 次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 3 else 1)
'
stop_mock

echo "== 5j. ret=-2 刷新返回 ret=-5：采用刷新快照已载入的新凭据重发 =="
SCRIPT_5J="$WORK/script_5j.json"
cat >"$SCRIPT_5J" <<'EOF'
[
  {"json": {"ret": -5, "errmsg": "mock refresh failure"}}
]
EOF
export WXPUSH_CONF_DIR="$WORK/c5j"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
export MOCK_SEND_DELAY_MS=600
start_mock script prepare-once confirmed "$SCRIPT_5J"
unset MOCK_SEND_DELAY_MS
"$BIN" send "refresh error with loaded creds" >"$WORK/out" 2>"$WORK/err" &
SEND_PID=$!
if wait_log_has "/sendmessage" 100; then
    ok "首次 sendmessage 已发出"
else
    bad "等待首次 sendmessage 超时"
fi
set_conf_session "$WXPUSH_CONF_DIR/conf.ini" ctx-token-5j wxid_user_1 \
    "$(python3 -c 'import time; print(int(time.time() * 1000))')"
wait "$SEND_PID"
RC=$?
assert_rc 0 "刷新 ret=-5 但快照已载入新凭据时重发成功"
assert_out_has "已发送" "重发成功后输出已发送"
assert_err_not_has "刷新会话凭据失败" "不输出刷新失败诊断"
check_log "首次失败后携带已载入的新 context_token 重发一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
ok = (len(s) == 2 and len(u) == 1
      and s[0]["body"]["msg"]["context_token"] == "ctx-token-stale"
      and s[1]["body"]["msg"]["context_token"] == "ctx-token-5j")
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 5k. ret=-2 刷新返回 HTTP 500：采用刷新期间磁盘写入的新凭据重发 =="
SCRIPT_5K="$WORK/script_5k.json"
cat >"$SCRIPT_5K" <<'EOF'
[
  {"delay_ms": 800, "status": 500, "json": {"error": "mock refresh 500"}}
]
EOF
export WXPUSH_CONF_DIR="$WORK/c5k"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
start_mock script prepare-once confirmed "$SCRIPT_5K"
"$BIN" send "refresh 500 with disk creds" >"$WORK/out" 2>"$WORK/err" &
SEND_PID=$!
if wait_log_has "/getupdates" 100; then
    ok "刷新 getupdates 已发出"
else
    bad "等待刷新 getupdates 超时"
fi
set_conf_session "$WXPUSH_CONF_DIR/conf.ini" ctx-token-5k wxid_user_1 \
    "$(python3 -c 'import time; print(int(time.time() * 1000))')"
wait "$SEND_PID"
RC=$?
assert_rc 0 "刷新 HTTP 500 但磁盘已有新凭据时重发成功"
assert_out_has "已发送" "磁盘新凭据重发成功后输出已发送"
assert_err_not_has "刷新会话凭据失败" "不输出刷新失败诊断"
check_log "首次失败后采用磁盘新 context_token 重发一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
ok = (len(s) == 2 and len(u) == 1
      and s[0]["body"]["msg"]["context_token"] == "ctx-token-stale"
      and s[1]["body"]["msg"]["context_token"] == "ctx-token-5k")
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 5l. ret=-2 刷新返回 HTTP 500 且无新凭据：不重发并保留诊断 =="
SCRIPT_5L="$WORK/script_5l.json"
cat >"$SCRIPT_5L" <<'EOF'
[
  {"status": 500, "json": {"error": "mock refresh 500"}}
]
EOF
start_mock script prepare confirmed "$SCRIPT_5L"
export WXPUSH_CONF_DIR="$WORK/c5l"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh 500 no new creds"
assert_rc_nonzero "刷新 HTTP 500 且无新凭据时退出码非 0"
assert_err_has "prepare failed" "保留首次 ret=-2 errmsg"
assert_err_has "刷新会话凭据失败" "标明刷新阶段失败"
assert_err_has "HTTP 500" "透出刷新 HTTP 状态码"
assert_err_has "协议或服务端业务错误" "归类为协议/业务错误"
assert_err_not_has "网络错误" "HTTP 500 不归类为网络错误"
assert_err_not_has "刷新后重发失败" "没有新凭据时不重发"
check_log "HTTP 500 无新凭据：只发送一次且刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
stop_mock

echo "== 5l2. ret=-2 刷新返回 ret=-5 且无新凭据：不重发并保留诊断 =="
SCRIPT_5L2="$WORK/script_5l2.json"
cat >"$SCRIPT_5L2" <<'EOF'
[
  {"json": {"ret": -5, "errmsg": "mock refresh failure"}}
]
EOF
start_mock script prepare confirmed "$SCRIPT_5L2"
export WXPUSH_CONF_DIR="$WORK/c5l2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh ret -5 no new creds"
assert_rc_nonzero "刷新 ret=-5 且无新凭据时退出码非 0"
assert_err_has "getupdates 失败：ret=-5" "保留刷新 ret=-5 错误"
assert_err_has "协议或服务端业务错误" "归类为协议/业务错误"
assert_err_not_has "网络错误" "业务错误不归类为网络错误"
assert_err_not_has "刷新后重发失败" "没有新凭据时不重发"
check_log "ret=-5 无新凭据：只发送一次且刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
stop_mock

echo "== 5m. ret=-2 刷新返回 ret=-14：立即提示重新登录且不重发 =="
SCRIPT_5M="$WORK/script_5m.json"
cat >"$SCRIPT_5M" <<'EOF'
[
  {"json": {"ret": -14, "errmsg": "session timeout"}}
]
EOF
start_mock script prepare confirmed "$SCRIPT_5M"
export WXPUSH_CONF_DIR="$WORK/c5m"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh token expired"
assert_rc_nonzero "刷新 ret=-14 时退出码非 0"
assert_err_has "bot_token 已失效" "刷新 -14 提示 bot_token 失效"
assert_err_has "wxpush login" "刷新 -14 提示重新登录"
assert_err_not_has "刷新后重发失败" "刷新 -14 不重发"
check_log "刷新 -14：只发送一次且刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
stop_mock

echo "== 5n. ret=-2 刷新长轮询超时：按未收到新消息诊断而非网络错误 =="
SCRIPT_5N="$WORK/script_5n.json"
cat >"$SCRIPT_5N" <<'EOF'
[
  {"delay_ms": 1200, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script prepare confirmed "$SCRIPT_5N"
export WXPUSH_CONF_DIR="$WORK/c5n"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
export WXPUSH_REFRESH_TIMEOUT_MS=400
run send "refresh long poll timeout"
unset WXPUSH_REFRESH_TIMEOUT_MS
assert_rc_nonzero "刷新长轮询超时退出码非 0"
assert_err_has "prepare failed" "长轮询超时保留首次 ret=-2 errmsg"
assert_err_has "未收到新消息" "长轮询超时给出未收到新消息诊断"
assert_err_not_has "网络错误" "正常长轮询超时不归类为网络错误"
assert_err_not_has "curl code=" "长轮询超时不输出 curl 网络错误码"
assert_err_not_has "刷新后重发失败" "长轮询超时且无新凭据时不重发"
check_log "长轮询超时：只发送一次且刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
stop_mock

echo "== 5o. sendmessage 上传后超时：不自动重试以避免重复投递 =="
export MOCK_SEND_DELAY_MS=1000
start_mock empty ok confirmed
unset MOCK_SEND_DELAY_MS
export WXPUSH_CONF_DIR="$WORK/c5o"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
export WXPUSH_SEND_TIMEOUT_MS=300
T0=$(python3 -c 'import time; print(time.time())')
run send "post upload timeout"
T1=$(python3 -c 'import time; print(time.time())')
unset WXPUSH_SEND_TIMEOUT_MS
assert_rc_nonzero "上传后超时退出码非 0"
assert_err_has "请求体已上传" "说明请求体已上传"
assert_err_has "服务端可能已处理" "说明服务端可能已处理"
assert_err_has "不自动重试" "说明为防重复不再重试"
assert_err_has "curl code=28" "保留超时 curl code"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 2.0 else 1)"; then
    ok "上传后超时不等待后续重试"
else
    bad "上传后超时耗时过长"
fi
check_log "上传后超时：sendmessage 只尝试一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 0 else 1)
'
stop_mock

echo "== 5p. 刷新期间磁盘切换 bot_token：不重发原内容 =="
SCRIPT_5P="$WORK/script_5p.json"
cat >"$SCRIPT_5P" <<'EOF'
[
  {"delay_ms": 800, "status": 500, "json": {"error": "mock refresh 500"}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_5P"
export WXPUSH_CONF_DIR="$WORK/c5p"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
"$BIN" send "do not send to switched bot" >"$WORK/out" 2>"$WORK/err" &
SEND_PID=$!
if wait_log_has "/getupdates" 100; then
    ok "刷新 getupdates 已发出"
else
    bad "等待刷新 getupdates 超时"
fi
set_conf_fields "$WXPUSH_CONF_DIR/conf.ini" \
    "ilink.bot_token=other-bot" "ilink.context_token=ctx-other"
wait "$SEND_PID"
RC=$?
assert_rc_nonzero "刷新期间切换 bot_token 时退出码非 0"
assert_err_has "登录会话已切换" "明确提示登录会话已切换"
assert_err_has "原内容未重发" "说明原内容未重发"
assert_err_not_has "刷新后重发失败" "未尝试向新会话重发"
check_log "切换 bot_token 后仍只发送一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
assert_conf "ilink.bot_token=other-bot" "未用旧凭据覆盖磁盘新 bot_token"
stop_mock

echo "== 5p2. 刷新期间磁盘切换 to_user_id：不重发原内容 =="
SCRIPT_5P2="$WORK/script_5p2.json"
cat >"$SCRIPT_5P2" <<'EOF'
[
  {"delay_ms": 800, "status": 500, "json": {"error": "mock refresh 500"}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_5P2"
export WXPUSH_CONF_DIR="$WORK/c5p2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
"$BIN" send "do not send to switched user" >"$WORK/out" 2>"$WORK/err" &
SEND_PID=$!
if wait_log_has "/getupdates" 100; then
    ok "刷新 getupdates 已发出"
else
    bad "等待刷新 getupdates 超时"
fi
set_conf_fields "$WXPUSH_CONF_DIR/conf.ini" \
    "ilink.to_user_id=wxid_user_other" "ilink.context_token=ctx-other"
wait "$SEND_PID"
RC=$?
assert_rc_nonzero "刷新期间切换 to_user_id 时退出码非 0"
assert_err_has "登录会话已切换" "明确提示收件人已切换"
assert_err_has "原内容未重发" "说明原内容未重发"
check_log "切换 to_user_id 后仍只发送一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
assert_conf "ilink.to_user_id=wxid_user_other" "未用旧凭据覆盖磁盘新收件人"
stop_mock

echo "== 5q. 刷新响应返回不同 to_user_id：不重发原内容 =="
SCRIPT_5Q="$WORK/script_5q.json"
cat >"$SCRIPT_5Q" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-5q", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_other",
     "context_token": "ctx-token-other", "item_list": []}
  ]}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_5Q"
export WXPUSH_CONF_DIR="$WORK/c5q"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
run send "refresh returned another user"
assert_rc_nonzero "刷新响应返回不同收件人时退出码非 0"
assert_err_has "登录会话已切换" "明确提示收件人已变化"
assert_err_has "原内容未重发" "说明原内容未重发"
assert_err_not_has "刷新后重发失败" "未向新收件人重发"
assert_conf "ilink.to_user_id=wxid_user_other" "新消息的收件人仍正常记录"
check_log "刷新返回不同收件人后只发送一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
stop_mock

echo "== 5s. 超大刷新超时值：回退默认值，截止时间不溢出 =="
SCRIPT_5S="$WORK/script_5s.json"
cat >"$SCRIPT_5S" <<'EOF'
[
  {"status": 500, "json": {"error": "mock refresh 500"}}
]
EOF
start_mock script prepare confirmed "$SCRIPT_5S"
export WXPUSH_CONF_DIR="$WORK/c5s"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-stale wxid_user_1
export WXPUSH_REFRESH_TIMEOUT_MS=9223372036854775807
T0=$(python3 -c 'import time; print(time.time())')
run send "huge refresh timeout"
T1=$(python3 -c 'import time; print(time.time())')
unset WXPUSH_REFRESH_TIMEOUT_MS
assert_rc_nonzero "超大刷新超时回退默认值并按刷新错误失败"
assert_err_has "刷新会话凭据失败" "仍按正常刷新路径给出诊断"
assert_err_has "HTTP 500" "透出刷新 HTTP 500"
assert_err_not_has "登录会话已切换" "超时回退不误判为会话切换"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 2.0 else 1)"; then
    ok "超大超时未导致等待或截止时间溢出"
else
    bad "超大超时导致额外等待"
fi
check_log "超大刷新超时：只发送一次且刷新一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(s) == 1 and len(u) == 1 else 1)
'
stop_mock

echo "== 5s2. 超大发送超时值：回退默认值并正常发送 =="
start_mock empty ok confirmed
export WXPUSH_CONF_DIR="$WORK/c5s2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
export WXPUSH_SEND_TIMEOUT_MS=9223372036854775807
T0=$(python3 -c 'import time; print(time.time())')
run send "huge send timeout"
T1=$(python3 -c 'import time; print(time.time())')
unset WXPUSH_SEND_TIMEOUT_MS
assert_rc 0 "超大发送超时回退默认值后发送成功"
assert_out_has "已发送" "回退默认超时后输出已发送"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 2.0 else 1)"; then
    ok "超大发送超时不影响快速响应"
else
    bad "超大发送超时导致额外等待"
fi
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

echo "== 6d. send 无凭据：已收到但写回锁超时，仍用内存凭据发送 =="
SCRIPT_6D="$WORK/script_6d.json"
cat >"$SCRIPT_6D" <<'EOF'
[
  {"delay_ms": 400, "json": {"ret": 0, "get_updates_buf": "buf-6d", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-6d",
     "item_list": [{"type": 1, "text_item": {"text": "hi"}}]}
  ]}}
]
EOF
start_mock script ok confirmed "$SCRIPT_6D"
export WXPUSH_CONF_DIR="$WORK/c6d"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
python3 - "$LOG" "$WXPUSH_CONF_DIR/conf.ini.lock" >"$WORK/lock6d.ready" <<'PY' &
import fcntl, sys, time
log, path = sys.argv[1], sys.argv[2]
deadline = time.time() + 5
while time.time() < deadline:
    try:
        with open(log, encoding="utf-8") as fp:
            if "/getupdates" in fp.read():
                break
    except FileNotFoundError:
        pass
    time.sleep(0.01)
with open(path, "a") as fp:
    fcntl.lockf(fp, fcntl.LOCK_EX)
    print("locked", flush=True)
    time.sleep(3.0)
PY
LOCK6D_PID=$!
export WXPUSH_BIND_WAIT_MS=1200 WXPUSH_POLL_TIMEOUT_MS=1000
T0=$(python3 -c 'import time; print(time.time())')
run send "send with uncommitted creds"
T1=$(python3 -c 'import time; print(time.time())')
unset WXPUSH_BIND_WAIT_MS WXPUSH_POLL_TIMEOUT_MS
kill "$LOCK6D_PID" 2>/dev/null
wait "$LOCK6D_PID" 2>/dev/null
assert_rc 0 "凭据已收到但未提交时仍用内存凭据发送成功"
assert_out_has "已发送" "未提交凭据完成发送后输出已发送"
assert_err_has "已收到消息" "区分已收到消息与未收到消息"
assert_err_has "未保存到磁盘" "说明会话状态未落盘"
assert_err_has "仅使用当前" "说明仅使用当前进程内存凭据"
assert_conf "ilink.context_token=" "未提交凭据未写入磁盘"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 3.0 else 1)"; then
    ok "send 等锁受总窗口约束且未阻塞"
else
    bad "send 等锁超出总窗口"
fi
check_log "send 使用刚收到但未落盘的 context_token 发送一次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(s) == 1 and s[0]["body"]["msg"]["context_token"] == "ctx-token-6d" else 1)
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

echo "== 12a1. bind：等待配置锁的时间计入总等待窗口 =="
start_mock empty ok confirmed
export WXPUSH_CONF_DIR="$WORK/c12a1"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
python3 - "$WXPUSH_CONF_DIR/conf.ini.lock" >"$WORK/lock.ready" <<'PY' &
import fcntl, sys, time
with open(sys.argv[1], "a") as fp:
    fcntl.lockf(fp, fcntl.LOCK_EX)
    print("locked", flush=True)
    time.sleep(3.0)
PY
HOLDER_PID=$!
for ((i = 0; i < 100; i++)); do
    [ -s "$WORK/lock.ready" ] && break
    sleep 0.05
done
T0=$(python3 -c 'import time; print(time.time())')
run bind --wait 1
T1=$(python3 -c 'import time; print(time.time())')
assert_rc_nonzero "锁被占用时 bind 按窗口失败"
if python3 -c "import sys; sys.exit(0 if 0.7 <= $T1 - $T0 <= 2.0 else 1)"; then
    ok "bind 总耗时受 1 秒窗口约束"
else
    bad "bind 等待锁超过总窗口"
fi
check_log "bind 等锁期间不发起 HTTP 请求" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 0 else 1)
'
kill "$HOLDER_PID" 2>/dev/null
wait "$HOLDER_PID" 2>/dev/null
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
check_updates "daemon 等待首次空响应" 1 100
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

echo "== 12a5. 长轮询不持锁：并发进程可立即取锁，send 不被 daemon 阻塞 =="
SCRIPT_12A5="$WORK/script_12a5.json"
cat >"$SCRIPT_12A5" <<'EOF'
[
  {"delay_ms": 3000, "json": {"ret": 0,
   "get_updates_buf": "buf-daemon-stale", "msgs": []}},
  {"json": {"ret": 0, "get_updates_buf": "buf-send-12a5", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_1",
     "context_token": "ctx-token-12a5", "item_list": []}
  ]}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_12A5"
export WXPUSH_CONF_DIR="$WORK/c12a5"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-old wxid_user_1
start_daemon --poll-timeout 10
check_updates "daemon 已发出长轮询请求" 1 100
sleep 0.2
if python3 - "$WXPUSH_CONF_DIR/conf.ini.lock" <<'PY'
import fcntl, sys, time
t0 = time.time()
with open(sys.argv[1], "a") as fp:
    while True:
        try:
            fcntl.lockf(fp, fcntl.LOCK_EX | fcntl.LOCK_NB)
            break
        except BlockingIOError:
            if time.time() - t0 > 0.5:
                sys.exit(1)
            time.sleep(0.01)
sys.exit(0 if time.time() - t0 < 0.5 else 1)
PY
then
    ok "daemon 长轮询期间其它进程 <0.5s 拿到 conf.ini.lock"
else
    bad "daemon 长轮询期间 conf.ini.lock 被长期占用"
fi
T0=$(python3 -c 'import time; print(time.time())')
run send "while daemon polls"
T1=$(python3 -c 'import time; print(time.time())')
assert_rc 0 "daemon 长轮询期间 send 触发 ret=-2 刷新并重发成功"
assert_out_has "已发送" "send 输出已发送"
assert_err_not_has "等待会话锁超时" "send 未出现等锁超时"
assert_err_not_has "会话配置锁" "send 未出现配置锁错误"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 2.0 else 1)"; then
    ok "send 未等待 daemon 长轮询结束（<2s）"
else
    bad "send 被 daemon 长轮询阻塞（超过 2 秒）"
fi
assert_conf "ilink.context_token=ctx-token-12a5" "新 context_token 落盘"
assert_conf "ilink.get_updates_buf=buf-send-12a5" "游标为 send 刷新结果"
check_updates "daemon 处理旧快照响应后继续下一轮" 3 140
stop_daemon
assert_conf "ilink.get_updates_buf=buf-send-12a5" "daemon 旧响应不回退游标"
assert_conf "ilink.context_token=ctx-token-12a5" "daemon 旧响应不覆盖新凭据"
check_log "send 刷新与重发均在 daemon 长轮询未结束时完成" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
ok = (len(s) == 2 and len(u) >= 3
      and s[0]["body"]["msg"]["context_token"] == "ctx-token-old"
      and s[1]["body"]["msg"]["context_token"] == "ctx-token-12a5"
      and s[1]["ts"] < u[0]["ts"] + 2.5)
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 12a6. bind：写回锁等待收敛到总窗口并区分已收到未提交 =="
SCRIPT_12A6="$WORK/script_12a6.json"
cat >"$SCRIPT_12A6" <<'EOF'
[
  {"delay_ms": 600, "json": {"ret": 0, "get_updates_buf": "buf-lock2",
   "msgs": [
     {"message_type": 1, "from_user_id": "wxid_lock2",
      "context_token": "ctx-lock2", "item_list": []}
   ]}}
]
EOF
start_mock script ok confirmed "$SCRIPT_12A6"
export WXPUSH_CONF_DIR="$WORK/c12a6"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-lock2-old wxid_user_1
python3 - "$LOG" "$WXPUSH_CONF_DIR/conf.ini.lock" >"$WORK/lock2.ready" <<'PY' &
import fcntl, sys, time
log, path = sys.argv[1], sys.argv[2]
deadline = time.time() + 5
while time.time() < deadline:
    try:
        with open(log, encoding="utf-8") as fp:
            if "/getupdates" in fp.read():
                break
    except FileNotFoundError:
        pass
    time.sleep(0.01)
with open(path, "a") as fp:
    fcntl.lockf(fp, fcntl.LOCK_EX)
    print("locked", flush=True)
    time.sleep(4.0)
PY
LOCK2_PID=$!
T0=$(python3 -c 'import time; print(time.time())')
run bind --wait 2
T1=$(python3 -c 'import time; print(time.time())')
kill "$LOCK2_PID" 2>/dev/null
wait "$LOCK2_PID" 2>/dev/null
assert_rc_nonzero "写回锁被占用时 bind 按总窗口失败"
assert_err_has "写回会话状态时等待会话配置锁超时" "写回锁超时给出明确警告"
assert_err_has "已收到消息" "区分已收到消息与未收到消息"
assert_err_has "未保存到磁盘" "说明会话状态未落盘且仅保留在内存"
assert_err_has "未能提交到磁盘" "bind 明确报告已收到但未提交"
assert_err_has "重新运行 wxpush bind" "给出恢复责任说明"
assert_err_has "再发一条消息" "说明服务端不重放时的恢复动作"
assert_err_not_has "没有收到消息" "不再把已收到但未提交当作未收到消息"
if python3 -c "import sys; sys.exit(0 if 1.5 <= $T1 - $T0 <= 3.0 else 1)"; then
    ok "写回锁等待收敛到 2 秒总窗口"
else
    bad "写回锁等待超出总窗口"
fi
check_log "写回锁超时：只发起一次 getupdates" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
sys.exit(0 if len(u) == 1 else 1)
'
assert_conf "ilink.context_token=ctx-lock2-old" "写回锁超时未落盘新凭据"
stop_mock

echo "== 12a7. send 刷新写回锁超时：仍用内存新凭据重发 =="
SCRIPT_12A7="$WORK/script_12a7.json"
cat >"$SCRIPT_12A7" <<'EOF'
[
  {"delay_ms": 400, "json": {"ret": 0, "get_updates_buf": "buf-lock2-send",
   "msgs": [
     {"message_type": 1, "from_user_id": "wxid_user_1",
      "context_token": "ctx-lock2-send", "item_list": []}
   ]}}
]
EOF
start_mock script prepare-once confirmed "$SCRIPT_12A7"
export WXPUSH_CONF_DIR="$WORK/c12a7"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-lock2-old wxid_user_1
python3 - "$LOG" "$WXPUSH_CONF_DIR/conf.ini.lock" >"$WORK/lock2send.ready" <<'PY' &
import fcntl, sys, time
log, path = sys.argv[1], sys.argv[2]
deadline = time.time() + 5
while time.time() < deadline:
    try:
        with open(log, encoding="utf-8") as fp:
            if "/getupdates" in fp.read():
                break
    except FileNotFoundError:
        pass
    time.sleep(0.01)
with open(path, "a") as fp:
    fcntl.lockf(fp, fcntl.LOCK_EX)
    print("locked", flush=True)
    time.sleep(3.0)
PY
LOCK2_SEND_PID=$!
T0=$(python3 -c 'import time; print(time.time())')
export WXPUSH_REFRESH_TIMEOUT_MS=1200
run send "lock2 in-memory resend"
unset WXPUSH_REFRESH_TIMEOUT_MS
T1=$(python3 -c 'import time; print(time.time())')
kill "$LOCK2_SEND_PID" 2>/dev/null
wait "$LOCK2_SEND_PID" 2>/dev/null
assert_rc 0 "写回锁超时但内存有新凭据时重发成功"
assert_out_has "已发送" "内存凭据重发成功后输出已发送"
assert_err_has "写回会话状态时等待会话配置锁超时" "写回锁超时给出警告"
assert_err_has "仅保留在内存中" "说明本轮响应只保留在内存"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 3.0 else 1)"; then
    ok "刷新写回锁等待受 1.2 秒刷新窗口约束"
else
    bad "刷新写回锁等待超出刷新窗口"
fi
check_log "写回锁超时后携带内存新 context_token 重发" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
u = [e for e in es if e["path"].endswith("/getupdates")]
ok = (len(s) == 2 and len(u) == 1
      and s[0]["body"]["msg"]["context_token"] == "ctx-lock2-old"
      and s[1]["body"]["msg"]["context_token"] == "ctx-lock2-send")
sys.exit(0 if ok else 1)
'
assert_conf "ilink.context_token=ctx-lock2-old" "写回锁超时未覆盖磁盘配置"
stop_mock

echo "== 12k. 并发：旧快照晚写回不覆盖新凭据，游标不回退 =="
SCRIPT_12K1="$WORK/script_12k1.json"
cat >"$SCRIPT_12K1" <<'EOF'
[
  {"delay_ms": 1500, "json": {"ret": 0,
   "get_updates_buf": "buf-disk-stale", "msgs": []}},
  {"delay_ms": 1500, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_12K1"
export WXPUSH_CONF_DIR="$WORK/c12k1"
write_conf "$WXPUSH_CONF_DIR" token-old ctx-old wxid_user_old
FUTURE_AT=$((($(date +%s) + 600) * 1000))
start_daemon --poll-timeout 10
check_updates "daemon 已发出旧快照长轮询" 1 100
sleep 0.15
python3 - "$WXPUSH_CONF_DIR/conf.ini" "$FUTURE_AT" <<'PY'
import os, sys
path, future = sys.argv[1], sys.argv[2]
repl = {
    "ilink.bot_token": "token-new",
    "ilink.to_user_id": "wxid_user_new",
    "ilink.context_token": "ctx-token-new",
    "ilink.context_token_at": future,
    "ilink.get_updates_buf": "buf-newest",
}
lines = []
with open(path, encoding="utf-8") as fp:
    for line in fp:
        key = line.split("=", 1)[0]
        if key in repl:
            line = f"{key}={repl[key]}\n"
        lines.append(line)
tmp = path + ".new"
with open(tmp, "w", encoding="utf-8") as fp:
    fp.writelines(lines)
os.chmod(tmp, 0o600)
os.replace(tmp, path)
PY
check_updates "daemon 处理完旧快照空响应并继续" 2 140
stop_daemon
assert_conf "ilink.bot_token=token-new" "空响应旧快照不覆盖磁盘最新 bot_token"
assert_conf "ilink.to_user_id=wxid_user_new" "空响应不覆盖磁盘最新 to_user_id"
assert_conf "ilink.context_token=ctx-token-new" "空响应不覆盖磁盘最新 context_token"
assert_conf "ilink.context_token_at=$FUTURE_AT" "context_token_at 保持磁盘较新值"
assert_conf "ilink.get_updates_buf=buf-newest" "CAS：空响应游标不回退"
stop_mock

SCRIPT_12K2="$WORK/script_12k2.json"
cat >"$SCRIPT_12K2" <<'EOF'
[
  {"delay_ms": 1500, "json": {"ret": 0,
   "get_updates_buf": "buf-resp-stale", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_user_resp",
     "context_token": "ctx-token-resp", "item_list": []}
  ]}},
  {"delay_ms": 1500, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_12K2"
export WXPUSH_CONF_DIR="$WORK/c12k2"
write_conf "$WXPUSH_CONF_DIR" token-old ctx-old wxid_user_old
FUTURE_AT2=$((($(date +%s) + 600) * 1000))
start_daemon --poll-timeout 10
check_updates "daemon 已发出带消息的旧快照长轮询" 1 100
sleep 0.15
python3 - "$WXPUSH_CONF_DIR/conf.ini" "$FUTURE_AT2" <<'PY'
import os, sys
path, future = sys.argv[1], sys.argv[2]
repl = {
    "ilink.bot_token": "token-new",
    "ilink.to_user_id": "wxid_user_new",
    "ilink.context_token": "ctx-token-new",
    "ilink.context_token_at": future,
    "ilink.get_updates_buf": "buf-newest",
}
lines = []
with open(path, encoding="utf-8") as fp:
    for line in fp:
        key = line.split("=", 1)[0]
        if key in repl:
            line = f"{key}={repl[key]}\n"
        lines.append(line)
tmp = path + ".new"
with open(tmp, "w", encoding="utf-8") as fp:
    fp.writelines(lines)
os.chmod(tmp, 0o600)
os.replace(tmp, path)
PY
check_updates "daemon 处理完旧快照消息响应并继续" 2 140
stop_daemon
assert_conf "ilink.to_user_id=wxid_user_new" "较旧响应不回覆盖磁盘较新 to_user_id"
assert_conf "ilink.context_token=ctx-token-new" "较旧响应不回覆盖磁盘较新 context_token"
assert_conf "ilink.context_token_at=$FUTURE_AT2" "较旧响应时间戳不覆盖磁盘较新时间戳"
assert_conf "ilink.get_updates_buf=buf-newest" "CAS：带消息旧响应也不回退游标"
stop_mock

echo "== 12m. daemon：传输错误后按既有节流重试并恢复 =="
SCRIPT_12M="$WORK/script_12m.json"
cat >"$SCRIPT_12M" <<'EOF'
[
  {"drop": true},
  {"json": {"ret": 0, "get_updates_buf": "buf-12m", "msgs": []}},
  {"delay_ms": 2000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_12M"
export WXPUSH_CONF_DIR="$WORK/c12m"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-token-1 wxid_user_1
export WXPUSH_RETRY_MS=200
start_daemon --poll-timeout 5
unset WXPUSH_RETRY_MS
check_updates "传输错误后重试并继续轮询" 3 120
assert_daemon_alive "传输错误后 daemon 仍运行"
stop_daemon
check_gap 0 1 "传输错误后约 200ms 重试（节流不变）" 0.15 1.0
assert_derr_has "网络错误" "daemon 打印可读网络诊断"
assert_conf "ilink.get_updates_buf=buf-12m" "恢复后写入游标"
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

echo "== 13. media：加密上传与图片/音频/视频/语音发送 =="
CRYPTO="$WORK/crypto_check"
if clang -std=c99 -Wall -Wextra -O2 -I"$ROOT/src" \
    "$ROOT/tests/crypto_check.c" "$ROOT/src/crypto.c" \
    -o "$CRYPTO" >"$WORK/crypto.build" 2>&1 &&
    "$CRYPTO" >"$WORK/crypto.out" 2>&1; then
    ok "crypto_check：MD5/AES-128/PKCS#7 自检"
else
    bad "crypto_check 编译或自检失败"
fi

MEDIA_DIR="$WORK/media"
mkdir -p "$MEDIA_DIR"
python3 - "$MEDIA_DIR" <<'PY'
import pathlib
import struct
import sys

d = pathlib.Path(sys.argv[1])

image = b"\x89PNG\r\n\x1a\n" + b"wxpush-image-payload-0123456789"
(d / "pic.png").write_bytes(image)
(d / "empty.png").write_bytes(b"")
(d / "bad.png").write_bytes(b"not a png")
(d / "note.txt").write_bytes(b"not media")
(d / "large.png").write_bytes(b"\x89PNG\r\n\x1a\n" + b"x" * 200)

mp3 = b""
for idx in range(2):
    frame = b"\xff\xfb\x90\x00" + bytes([idx + 1]) * 4 + b"\x00" * 409
    mp3 += frame
(d / "sound.mp3").write_bytes(mp3)

silk = b"\x02#!SILK_V3" + (
    b"\x0a\x00" + b"\x01\x02\x03\x04\x05\x06\x07\x08"
) * 2
(d / "voice.silk").write_bytes(silk)

ftyp = struct.pack(">I4s4sI", 16, b"ftyp", b"isom", 0)
mvhd_payload = (
    b"\x00\x00\x00\x00"
    + b"\x00" * 8
    + struct.pack(">II", 1000, 5000)
    + b"\x00" * 80
)
mvhd = struct.pack(">I4s", 8 + len(mvhd_payload), b"mvhd") + mvhd_payload
moov = struct.pack(">I4s", 8 + len(mvhd), b"moov") + mvhd
(d / "clip.mp4").write_bytes(ftyp + moov)
PY
export WX_MEDIA_DIR="$MEDIA_DIR" WX_CRYPTO="$CRYPTO"

echo "== 13a. image：getuploadurl、加密上传、sendmessage =="
start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13a"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-1 wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "image 发送退出码为 0"
assert_out_has "已发送" "image 输出已发送"
assert_err_not_has "可能不显示" "image 不发语音实验性警告"
check_log "image：getuploadurl 字段、鉴权头与无 getupdates" '
import base64, hashlib, json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
u = [e for e in es if e["path"].endswith("/getupdates")]
raw = open(os.path.join(os.environ["WX_MEDIA_DIR"], "pic.png"), "rb").read()
if len(up) != 1 or u:
    sys.exit(1)
b = up[0]["body"]
h = up[0]["headers"]
padded = ((len(raw) // 16) + 1) * 16
hexkey = b["aeskey"]
ok = (
    b["media_type"] == 1
    and b["rawsize"] == len(raw)
    and b["rawfilemd5"] == hashlib.md5(raw).hexdigest()
    and b["filesize"] == padded
    and b["no_need_thumb"] is True
    and b["to_user_id"] == "wxid_media_1"
    and len(b["filekey"]) == 32
    and len(hexkey) == 32
    and all(c in "0123456789abcdef" for c in hexkey)
    and b["base_info"]["channel_version"] == "2.4.10"
    and h.get("ilink-app-id") == "bot"
    and h.get("authorization", "").startswith("Bearer ")
    and up[0]["uin_decoded"] is not None
)
sys.exit(0 if ok else 1)
'
check_log "image：CDN 收到密文、响应头和发送引用字段" '
import base64, json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")][0]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
if len(cdn) != 1 or len(snd) != 1:
    sys.exit(1)
u = up["body"]
padded = u["filesize"]
c = cdn[0]
s = snd[0]["body"]
msg = s["msg"]
items = msg["item_list"]
media = items[0]["image_item"]["media"]
want_key = base64.b64encode(u["aeskey"].encode()).decode()
ok = (
    c["headers"].get("content-type") == "application/octet-stream"
    and "authorization" not in c["headers"]
    and c["body_size"] == padded
    and c["query"].get("filekey") == [u["filekey"]]
    and c["query"].get("encrypted_query_param") == ["mock-upload-param-1"]
    and len(items) == 1
    and items[0]["type"] == 2
    and items[0]["image_item"]["mid_size"] == padded
    and media["encrypt_query_param"] == "mock-download-param-1"
    and media["aes_key"] == want_key
    and media["encrypt_type"] == 1
    and msg["context_token"] == "ctx-media-1"
    and msg["to_user_id"] == "wxid_media_1"
    and msg["message_type"] == 2
    and msg["message_state"] == 2
    and s["base_info"]["channel_version"] == "2.4.10"
)
sys.exit(0 if ok else 1)
'
if LOG="$LOG" python3 -c '
import base64, json, os, subprocess, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")][0]["body"]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")][0]
cipher = os.path.join(os.environ["WX_MEDIA_DIR"], "..", "cipher.bin")
plain = os.path.join(os.environ["WX_MEDIA_DIR"], "..", "plain.bin")
with open(cipher, "wb") as fp:
    fp.write(base64.b64decode(cdn["body_b64"]))
r = subprocess.run([os.environ["WX_CRYPTO"], "dec", up["aeskey"],
                    cipher, plain])
src = open(os.path.join(os.environ["WX_MEDIA_DIR"], "pic.png"), "rb").read()
sys.exit(0 if r.returncode == 0 and open(plain, "rb").read() == src else 1)
'; then
    ok "image：上传密文 AES 解密后与原文完全一致"
else
    bad "image：上传密文无法还原为原文"
fi
stop_mock

echo "== 13b. audio：按文件附件上传并以 file_item 发送 =="
start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13b"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-audio wxid_media_1
run send --audio "$MEDIA_DIR/sound.mp3"
assert_rc 0 "audio 发送退出码为 0"
assert_out_has "已发送" "audio 输出已发送"
assert_err_not_has "可能不显示" "audio 附件不发原生语音警告"
check_log "audio：media_type=3、file_item 长度与文件名正确" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")][0]["body"]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
raw = open(os.path.join(os.environ["WX_MEDIA_DIR"], "sound.mp3"), "rb").read()
padded = ((len(raw) // 16) + 1) * 16
if len(snd) != 1:
    sys.exit(1)
it = snd[0]["body"]["msg"]["item_list"][0]
fi = it["file_item"]
ok = (
    up["media_type"] == 3
    and up["rawsize"] == len(raw)
    and up["filesize"] == padded
    and it["type"] == 4
    and fi["file_name"] == "sound.mp3"
    and fi["len"] == str(len(raw))
    and fi["media"]["encrypt_query_param"] == "mock-download-param-1"
    and fi["media"]["encrypt_type"] == 1
    and snd[0]["body"]["msg"]["context_token"] == "ctx-media-audio"
)
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 13c. video：media_type=2、video_item 与播放时长 =="
start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13c"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-video wxid_media_1
run send --video "$MEDIA_DIR/clip.mp4"
assert_rc 0 "video 发送退出码为 0"
assert_out_has "已发送" "video 输出已发送"
check_log "video：video_size 为密文大小且 play_length=5000ms" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")][0]["body"]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
raw = open(os.path.join(os.environ["WX_MEDIA_DIR"], "clip.mp4"), "rb").read()
padded = ((len(raw) // 16) + 1) * 16
if len(snd) != 1:
    sys.exit(1)
it = snd[0]["body"]["msg"]["item_list"][0]
vi = it["video_item"]
ok = (
    up["media_type"] == 2
    and up["rawsize"] == len(raw)
    and up["filesize"] == padded
    and it["type"] == 5
    and vi["video_size"] == padded
    and vi["play_length"] == 5000
    and vi["media"]["encrypt_query_param"] == "mock-download-param-1"
    and vi["media"]["encrypt_type"] == 1
)
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 13d. voice：实验性原生 SILK 语音与格式元数据 =="
start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13d"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-voice wxid_media_1
run send --voice "$MEDIA_DIR/voice.silk"
assert_rc 0 "voice 发送退出码为 0"
assert_out_has "已发送" "voice 输出已发送"
assert_err_has "微信客户端当前可能不显示第三方语音气泡" "voice 提示实验性限制"
check_log "voice：media_type=4、SILK 编码/采样率/时长字段正确" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")][0]["body"]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
raw = open(os.path.join(os.environ["WX_MEDIA_DIR"], "voice.silk"), "rb").read()
padded = ((len(raw) // 16) + 1) * 16
if len(snd) != 1:
    sys.exit(1)
it = snd[0]["body"]["msg"]["item_list"][0]
vo = it["voice_item"]
ok = (
    up["media_type"] == 4
    and up["rawsize"] == len(raw)
    and up["filesize"] == padded
    and it["type"] == 3
    and vo["encode_type"] == 6
    and vo["sample_rate"] == 24000
    and vo["bits_per_sample"] == 16
    and vo["playtime"] == 40
    and vo["media"]["encrypt_query_param"] == "mock-download-param-1"
    and vo["media"]["encrypt_type"] == 1
)
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 13e. caption：标题/正文与 stdin 说明先发文本再发媒体 =="
start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13e"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-caption wxid_media_1
run send -t "标题" "说明" --image "$MEDIA_DIR/pic.png"
assert_rc 0 "带标题说明的 image 退出码为 0"
run_stdin $'来自管道的说明\n' send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "stdin 说明的 image 退出码为 0"
check_log "caption：两条文本分别作为独立消息置于图片之前，且无 getupdates" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
s = [e for e in es if e["path"].endswith("/sendmessage")]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
u = [e for e in es if e["path"].endswith("/getupdates")]
if len(s) != 4 or len(up) != 2 or u:
    sys.exit(1)
items = [e["body"]["msg"]["item_list"] for e in s]
ok = (
    all(len(i) == 1 for i in items)
    and items[0][0]["type"] == 1
    and items[0][0]["text_item"]["text"] == "标题\n说明"
    and items[1][0]["type"] == 2
    and items[2][0]["type"] == 1
    and items[2][0]["text_item"]["text"] == "来自管道的说明"
    and items[3][0]["type"] == 2
)
sys.exit(0 if ok else 1)
'
stop_mock

echo "== 13f. upload_param：cdn_base_url 拼接、URL 编码与 WXPUSH_CDN_BASE =="
start_mock empty ok confirmed "" upload_param ok
export WXPUSH_CONF_DIR="$WORK/c13f"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-param wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "upload_param 回退拼接发送成功"
check_log "upload_param：路径为 /c2c/upload 且 query 已 URL 编码" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")][0]["body"]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
if len(cdn) != 1:
    sys.exit(1)
c = cdn[0]
ok = (
    c["path"] == "/c2c/upload"
    and "encrypted_query_param=mock%20upload%2Fparam%2B%3D%3D" in c["raw_query"]
    and ("filekey=" + up["filekey"]) in c["raw_query"]
    and c["query"].get("encrypted_query_param") == ["mock upload/param+=="]
)
sys.exit(0 if ok else 1)
'
grep -v '^ilink.cdn_base_url=' "$WXPUSH_CONF_DIR/conf.ini" \
    >"$WXPUSH_CONF_DIR/conf.ini.new"
mv "$WXPUSH_CONF_DIR/conf.ini.new" "$WXPUSH_CONF_DIR/conf.ini"
export WXPUSH_CDN_BASE="$WXPUSH_ILINK_BASE/c2c"
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_CDN_BASE
assert_rc 0 "WXPUSH_CDN_BASE 环境变量覆盖成功"
check_log "WXPUSH_CDN_BASE 覆盖后仍上传到配置的 /c2c/upload" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
sys.exit(0 if len(cdn) == 2 and all(c["path"] == "/c2c/upload" for c in cdn) else 1)
'
stop_mock

echo "== 13g. CDN 上传：重试、4xx 立即失败、缺头、超时与 5xx =="
start_mock empty ok confirmed "" full_url fail-twice
export WXPUSH_CONF_DIR="$WORK/c13g1"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-cdn-retry wxid_media_1
export WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_UPLOAD_RETRY_MS
assert_rc 0 "CDN 前两次 500 后第三次成功"
assert_err_has "CDN 上传失败：HTTP 500：mock cdn busy（稍后重试）" "CDN 5xx 给出重试警告"
check_log "CDN 重试：1 次 getuploadurl、3 次 CDN、最终下载参数为第 3 次" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
if len(up) != 1 or len(cdn) != 3 or len(snd) != 1:
    sys.exit(1)
m = snd[0]["body"]["msg"]["item_list"][0]["image_item"]["media"]
sys.exit(0 if m["encrypt_query_param"] == "mock-download-param-3" else 1)
'
stop_mock

start_mock empty ok confirmed "" full_url client400
export WXPUSH_CONF_DIR="$WORK/c13g2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-cdn-400 wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "CDN 4xx 返回失败"
assert_err_has "CDN 上传被拒绝：HTTP 400：mock bad upload" "CDN 4xx 透出状态码与 x-error-message"
check_log "CDN 4xx：只尝试一次且不发 sendmessage" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(cdn) == 1 and not snd else 1)
'
stop_mock

start_mock empty ok confirmed "" full_url missing-header
export WXPUSH_CONF_DIR="$WORK/c13g3"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-cdn-hdr wxid_media_1
export WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_UPLOAD_RETRY_MS
assert_rc_nonzero "CDN 200 缺少 x-encrypted-param 时失败"
assert_err_has "响应缺少 x-encrypted-param 头" "缺头错误可读"
assert_err_has "已尝试 3 次" "缺头按 3 次尝试"
check_log "CDN 缺头：3 次尝试后不发 sendmessage" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(cdn) == 3 and not snd else 1)
'
stop_mock

start_mock empty ok confirmed "" full_url timeout-once
export WXPUSH_CONF_DIR="$WORK/c13g4"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-cdn-timeout wxid_media_1
export WXPUSH_UPLOAD_TIMEOUT_MS=400 WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_UPLOAD_TIMEOUT_MS WXPUSH_UPLOAD_RETRY_MS
assert_rc 0 "CDN 首次超时后重试成功"
assert_err_has "CDN 上传超时（400 毫秒）" "CDN 超时错误包含毫秒数"
check_log "CDN 超时重试：2 次 CDN、1 次发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(cdn) == 2 and len(snd) == 1 else 1)
'
stop_mock

start_mock empty ok confirmed "" full_url error500
export WXPUSH_CONF_DIR="$WORK/c13g5"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-cdn-500 wxid_media_1
export WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_UPLOAD_RETRY_MS
assert_rc_nonzero "CDN 持续 500 最终失败"
assert_err_has "CDN 上传失败：HTTP 500：mock cdn down（已尝试 3 次）" "CDN 5xx 最终错误可读"
stop_mock

echo "== 13h. getuploadurl：瞬时错误重试与可读失败 =="
start_mock empty ok confirmed "" http500-once ok
export WXPUSH_CONF_DIR="$WORK/c13h1"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-500 wxid_media_1
export WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_UPLOAD_RETRY_MS
assert_rc 0 "getuploadurl 首次 500 后重试成功"
assert_err_has "获取上传地址失败：HTTP 500：mock upload 500（重试中）" "getuploadurl 5xx 给出重试警告"
check_log "getuploadurl 5xx：2 次取址、1 次上传、1 次发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(up) == 2 and len(cdn) == 1 and len(snd) == 1 else 1)
'
stop_mock

start_mock empty ok confirmed "" timeout-once ok
export WXPUSH_CONF_DIR="$WORK/c13h2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-timeout wxid_media_1
export WXPUSH_API_TIMEOUT_MS=300 WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_API_TIMEOUT_MS WXPUSH_UPLOAD_RETRY_MS
assert_rc 0 "getuploadurl 首次超时后重试成功"
assert_err_has "获取上传地址失败：请求超时（重试中）" "getuploadurl 超时给出重试警告"
check_log "getuploadurl 超时：2 次取址、1 次上传、1 次发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(up) == 2 and len(cdn) == 1 and len(snd) == 1 else 1)
'
stop_mock

start_mock empty ok confirmed "" error ok
export WXPUSH_CONF_DIR="$WORK/c13h3"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-err wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "getuploadurl 业务失败"
assert_err_has "获取上传地址失败：ret=-1 errmsg=mock upload rejected" "getuploadurl 业务错误含 ret/errmsg"
assert_err_has "可能是媒体权限" "getuploadurl 错误给出权限/会话排查提示"
check_log "getuploadurl 业务错误：不重试、不上传、不发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(up) == 1 and not cdn and not snd else 1)
'
stop_mock

start_mock empty ok confirmed "" errcode ok
export WXPUSH_CONF_DIR="$WORK/c13h4"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-errcode wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "getuploadurl errcode 失败"
assert_err_has "errcode=-1" "getuploadurl errcode 原样透出"
stop_mock

start_mock empty ok confirmed "" expired ok
export WXPUSH_CONF_DIR="$WORK/c13h5"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-expired wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "getuploadurl ret=-14 失败"
assert_err_has "bot_token 已失效，请重新运行 wxpush login" "getuploadurl -14 提示重新登录"
check_log "getuploadurl -14：不上传、不发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if not cdn and not snd else 1)
'
stop_mock

start_mock empty ok confirmed "" no_url ok
export WXPUSH_CONF_DIR="$WORK/c13h6"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-nourl wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "getuploadurl 无 URL 失败"
assert_err_has "服务端未返回 upload_full_url 或 upload_param" "无 URL 错误列出字段名"
stop_mock

start_mock empty ok confirmed "" http500 ok
export WXPUSH_CONF_DIR="$WORK/c13h7"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-upload-500f wxid_media_1
export WXPUSH_UPLOAD_RETRY_MS=20
run send --image "$MEDIA_DIR/pic.png"
unset WXPUSH_UPLOAD_RETRY_MS
assert_rc_nonzero "getuploadurl 持续 500 最终失败"
assert_err_has "错误：HTTP 500：mock upload 500" "getuploadurl 最终 HTTP 错误可读"
check_log "getuploadurl 持续 500：共尝试 2 次、不上传、不发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(up) == 2 and not cdn and not snd else 1)
'
stop_mock

echo "== 13i. 媒体 sendmessage：刷新重发不重传、成功提示与错误诊断 =="
SCRIPT_MEDIA="$WORK/script_media.json"
cat >"$SCRIPT_MEDIA" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-media-new", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_media_1",
     "context_token": "ctx-media-new", "item_list": []}
  ]}}
]
EOF

start_mock script fail-once-media confirmed "$SCRIPT_MEDIA" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13i1"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-old wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "媒体业务失败刷新后重发成功"
assert_conf "ilink.context_token=ctx-media-new" "媒体重发保存刷新后的 context_token"
check_log "媒体重发：复用同一上传引用，第二次携带新 context_token" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
if len(up) != 1 or len(cdn) != 1 or len(snd) != 2:
    sys.exit(1)
a = snd[0]["body"]["msg"]
b = snd[1]["body"]["msg"]
ma = a["item_list"][0]["image_item"]["media"]
mb = b["item_list"][0]["image_item"]["media"]
ok = (
    a["context_token"] == "ctx-media-old"
    and b["context_token"] == "ctx-media-new"
    and ma == mb
    and mb["encrypt_query_param"] == "mock-download-param-1"
)
sys.exit(0 if ok else 1)
'
stop_mock

start_mock script prepare-once-media confirmed "$SCRIPT_MEDIA" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13i2"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-old2 wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "媒体 ret=-2 刷新后重发成功"
check_log "媒体 ret=-2：仍只上传一次，重发使用新凭据" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
if len(up) != 1 or len(cdn) != 1 or len(snd) != 2:
    sys.exit(1)
sys.exit(0 if snd[1]["body"]["msg"]["context_token"] == "ctx-media-new" else 1)
'
stop_mock

start_mock empty no-message-id
export WXPUSH_CONF_DIR="$WORK/c13i3"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-noid wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "缺 message_id 仍按成功返回"
assert_out_has "已发送" "缺 message_id 仍打印已发送"
assert_err_has "服务端未返回 message_id" "缺 message_id 给出投递不确定提示"
stop_mock

start_mock message errcode
export WXPUSH_CONF_DIR="$WORK/c13i4"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-errcode wxid_user_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "媒体 sendmessage errcode 失败"
assert_err_has "ret=0 errcode=-5 errmsg=mock errcode failure" "媒体 errcode 原样透出"
check_log "媒体 errcode：刷新重发一次但不再上传" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(up) == 1 and len(snd) == 2 else 1)
'
stop_mock

start_mock empty http500
export WXPUSH_CONF_DIR="$WORK/c13i5"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-500 wxid_media_1
run send --image "$MEDIA_DIR/pic.png"
assert_rc_nonzero "媒体 sendmessage HTTP 500 失败"
assert_err_has "HTTP 500：server down" "媒体 HTTP 错误可读"
stop_mock

echo "== 13j. 本地媒体校验：错误可读且不发 HTTP 请求 =="
start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13j"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-local wxid_media_1
run send --image "$MEDIA_DIR/missing.png"
assert_rc_nonzero "不存在文件失败"
assert_err_has "找不到文件" "不存在文件错误可读"
run send --image "$MEDIA_DIR/empty.png"
assert_rc_nonzero "空文件失败"
assert_err_has "文件为空" "空文件错误可读"
run send --image "$MEDIA_DIR/note.txt"
assert_rc_nonzero "不支持扩展名失败"
assert_err_has "不支持的图片格式" "不支持格式错误可读"
run send --image "$MEDIA_DIR/bad.png"
assert_rc_nonzero "扩展名与内容不符失败"
assert_err_has "文件内容与扩展名不符" "文件头校验错误可读"
run send --image "$MEDIA_DIR/pic.png" --audio "$MEDIA_DIR/sound.mp3"
assert_rc_nonzero "多个媒体参数失败"
assert_err_has "一次只能发送一种媒体" "多个媒体参数错误可读"
run send --image
assert_rc_nonzero "媒体参数缺少路径失败"
assert_err_has "参数 --image 缺少文件路径" "缺少媒体路径错误可读"
export WXPUSH_MEDIA_MAX_BYTES=100
run send --image "$MEDIA_DIR/large.png"
unset WXPUSH_MEDIA_MAX_BYTES
assert_rc_nonzero "超过大小上限失败"
assert_err_has "文件过大" "超过大小上限错误可读"
assert_err_has "上限 100 字节" "大小上限提示包含配置值"
check_log "本地校验：所有失败路径均未发起 HTTP 请求" '
import json, os, sys
lines = [l for l in open(os.environ["LOG"]) if l.strip()]
sys.exit(0 if not lines else 1)
'
stop_mock

start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13j2"
write_conf "$WXPUSH_CONF_DIR" seed-token "" wxid_media_1
T0=$(python3 -c 'import time; print(time.time())')
run send --image "$MEDIA_DIR/bad.png"
T1=$(python3 -c 'import time; print(time.time())')
assert_rc_nonzero "无会话时坏文件仍然失败"
assert_err_has "文件内容与扩展名不符" "无会话时先报本地文件错误"
if python3 -c "import sys; sys.exit(0 if $T1 - $T0 < 2.0 else 1)"; then
    ok "本地校验失败不等待 context_token"
else
    bad "本地校验前错误地等待了 context_token"
fi
check_log "无会话本地校验失败不发 HTTP 请求" '
import os, sys
sys.exit(0 if not [l for l in open(os.environ["LOG"]) if l.strip()] else 1)
'
stop_mock

echo "== 13k. daemon 刷新会话后 media 直接复用最新 context_token =="
SCRIPT_DAEMON_MEDIA="$WORK/script_daemon_media.json"
cat >"$SCRIPT_DAEMON_MEDIA" <<'EOF'
[
  {"json": {"ret": 0, "get_updates_buf": "buf-dm", "msgs": [
    {"message_type": 1, "from_user_id": "wxid_media_1",
     "context_token": "ctx-media-daemon", "item_list": []}
  ]}},
  {"delay_ms": 3000, "json": {"ret": 0, "msgs": []}}
]
EOF
start_mock script ok confirmed "$SCRIPT_DAEMON_MEDIA" full_url ok
export WXPUSH_CONF_DIR="$WORK/c13k"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-media-stale wxid_media_1
start_daemon --poll-timeout 5
check_updates "daemon 收到消息并继续长轮询" 2 100
assert_conf "ilink.context_token=ctx-media-daemon" "daemon 写入最新 context_token"
run send --image "$MEDIA_DIR/pic.png"
assert_rc 0 "daemon 运行期间 media 发送成功"
check_log "daemon 刷新后 media 使用最新 context_token 且不重复上传" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
up = [e for e in es if e["path"].endswith("/getuploadurl")]
cdn = [e for e in es if e["path"].endswith("/c2c/upload")]
snd = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(up) == 1 and len(cdn) == 1 and len(snd) == 1
         and snd[0]["body"]["msg"]["context_token"] == "ctx-media-daemon" else 1)
'
stop_daemon
stop_mock

echo "== 14. conf_merge_check：会话合并时间戳与游标 CAS =="
MERGE_CHECK="$WORK/conf_merge_check"
if clang -std=c99 -Wall -Wextra -O2 -I"$ROOT/src" \
    "$ROOT/tests/conf_merge_check.c" "$ROOT/src/conf.c" \
    "$ROOT/src/util.c" -o "$MERGE_CHECK" >"$WORK/merge.build" 2>&1 &&
    "$MERGE_CHECK" >"$WORK/merge.out" 2>&1; then
    ok "conf_merge_check：凭据时间戳保护与游标 CAS"
else
    bad "conf_merge_check 编译或自检失败：$(cat "$WORK/merge.build" "$WORK/merge.out" 2>/dev/null)"
fi

echo "== 15. CLI help：统一注册、子命令继承与错误提示 =="

# 递归遍历帮助输出中列出的已注册子命令，逐个验证 --help / -h
check_help_tree() {
    local args=("$@")
    local path="wxpush"
    local key="root"
    if [ "${#args[@]}" -gt 0 ]; then
        path="wxpush ${args[*]}"
        key=$(printf '%s' "${args[*]}" | tr ' ' '_')
    fi
    local out="$WORK/help.$key.out"
    local err="$WORK/help.$key.err"

    local rc
    if [ "${#args[@]}" -eq 0 ]; then
        "$BIN" --help >"$out" 2>"$err"
    else
        "$BIN" "${args[@]}" --help >"$out" 2>"$err"
    fi
    rc=$?
    if [ "$rc" -eq 0 ]; then
        ok "$path --help 退出码为 0"
    else
        bad "$path --help 退出码为 0（实际 rc=$rc）"
    fi
    if [ ! -s "$err" ]; then
        ok "$path --help 仅输出到 stdout"
    else
        bad "$path --help 不应输出到 stderr：$(tr '\n' ' ' <"$err")"
    fi
    assert_file_has "$out" "用法：" "$path --help 含用法"
    assert_file_has "$out" "$path" "$path --help 含完整命令路径"
    assert_file_has "$out" "可用子命令：" "$path --help 含可用子命令段"
    assert_file_has "$out" "选项：" "$path --help 含选项段"
    assert_file_has "$out" "-h, --help" "$path --help 列出 -h/--help"
    assert_file_has "$out" "示例：" "$path --help 含示例"

    if [ "${#args[@]}" -eq 0 ]; then
        "$BIN" -h >"$out.h" 2>"$err.h"
    else
        "$BIN" "${args[@]}" -h >"$out.h" 2>"$err.h"
    fi
    rc=$?
    if [ "$rc" -eq 0 ] && cmp -s "$out" "$out.h" && [ ! -s "$err.h" ]; then
        ok "$path -h 与 --help 一致"
    else
        bad "$path -h 与 --help 不一致"
    fi

    local subs
    subs=$(python3 - "$out" <<'PY'
import sys

lines = open(sys.argv[1], encoding="utf-8").read().splitlines()
try:
    i = lines.index("可用子命令：") + 1
except ValueError:
    sys.exit(0)
while i < len(lines):
    line = lines[i]
    i += 1
    if not line.strip():
        break
    if line.strip() == "（无）":
        continue
    print(line.strip().split()[0])
PY
)
    if [ -z "$subs" ]; then
        assert_file_has "$out" "（无）" "$path --help 标明无子命令"
        return 0
    fi
    local sub
    for sub in $subs; do
        if [ "${#args[@]}" -eq 0 ]; then
            check_help_tree "$sub"
        else
            check_help_tree "${args[@]}" "$sub"
        fi
    done
}

check_help_tree

run --help
assert_rc 0 "wxpush --help 退出码为 0"
assert_out_has "用法：" "wxpush --help 含用法"
assert_out_has "可用子命令：" "wxpush --help 含可用子命令"
assert_out_has "选项：" "wxpush --help 含 flags"
assert_out_has "示例：" "wxpush --help 含示例"

run -h
assert_rc 0 "wxpush -h 退出码为 0"
assert_out_has "可用子命令：" "wxpush -h 输出顶层帮助"

run help
assert_rc 0 "wxpush help 退出码为 0"
assert_out_has "可用子命令：" "wxpush help 输出顶层帮助"

run help send
assert_rc 0 "wxpush help send 退出码为 0"
assert_out_has "wxpush send ——" "wxpush help send 输出子命令帮助"
assert_out_has "--image <path>" "wxpush help send 含 send flags"

run help bogus
assert_rc_nonzero "wxpush help bogus 退出码非 0"
assert_err_has "未知命令：bogus" "wxpush help bogus 报未知命令"
assert_err_has "用法：wxpush" "wxpush help bogus 带 usage"

run login --help
assert_rc 0 "login --help 退出码为 0"
assert_out_has "--png <path>" "login --help 含 --png 说明"

run bind --help
assert_rc 0 "bind --help 退出码为 0"
assert_out_has "--wait <秒>" "bind --help 含 --wait 说明"

run send --help
assert_rc 0 "send --help 退出码为 0"
assert_out_has "-t, --title" "send --help 含 --title 说明"
assert_out_has "--image <path>" "send --help 含 --image 说明"

run daemon --help
assert_rc 0 "daemon --help 退出码为 0"
assert_out_has "--poll-timeout <秒>" "daemon --help 含 --poll-timeout 说明"

run qr --help
assert_rc 0 "qr --help 退出码为 0"
assert_out_has "wxpush qr <文本>" "qr --help 含用法"
if grep -qF "▀" "$WORK/out"; then
    bad "qr --help 未误渲染二维码"
else
    ok "qr --help 未误渲染二维码"
fi

run status --help
assert_rc 0 "status --help 退出码为 0"
assert_out_has "wxpush status" "status --help 含用法"
if grep -qF "配置文件：" "$WORK/out"; then
    bad "status --help 未误执行 status"
else
    ok "status --help 未误执行 status"
fi

run
assert_rc_nonzero "缺失子命令退出码非 0"
assert_err_has "缺少子命令" "缺失子命令给出明确报错"
assert_err_has "用法：wxpush" "缺失子命令带 usage"
if [ ! -s "$WORK/out" ]; then ok "缺失子命令不写 stdout"; else bad "缺失子命令不应写 stdout"; fi

run bogus
assert_rc_nonzero "未知子命令退出码非 0"
assert_err_has "未知命令：bogus" "未知子命令给出明确报错"
assert_err_has "用法：wxpush" "未知子命令带 usage"
if [ ! -s "$WORK/out" ]; then ok "未知子命令不写 stdout"; else bad "未知子命令不应写 stdout"; fi

run bogus --help
assert_rc_nonzero "未知子命令 --help 仍报错"
assert_err_has "未知命令：bogus" "未知子命令 --help 报未知命令"
assert_err_has "用法：wxpush" "未知子命令 --help 带 usage"
if [ ! -s "$WORK/out" ]; then
    ok "未知子命令 --help 不输出帮助到 stdout"
else
    bad "未知子命令 --help 不应输出帮助到 stdout"
fi

run send --bogus
assert_rc_nonzero "send 未知 flag 退出码非 0"
assert_err_has "未知参数：--bogus" "send 未知 flag 给出明确报错"
assert_err_has "用法：wxpush send" "send 未知 flag 带 usage"

run login --bogus
assert_rc_nonzero "login 未知 flag 退出码非 0"
assert_err_has "用法：wxpush login" "login 未知 flag 带 usage"

run login --png
assert_rc_nonzero "login --png 缺值退出码非 0"
assert_err_has "参数 --png 缺少文件路径" "login --png 缺值给出明确报错"
assert_err_has "用法：wxpush login" "login --png 缺值带 usage"

run bind --wait
assert_rc_nonzero "bind --wait 缺值退出码非 0"
assert_err_has "用法：wxpush bind" "bind --wait 缺值带 usage"

run daemon --poll-timeout
assert_rc_nonzero "daemon --poll-timeout 缺值退出码非 0"
assert_err_has "用法：wxpush daemon" "daemon --poll-timeout 缺值带 usage"

run status extra
assert_rc_nonzero "status 多余参数退出码非 0"
assert_err_has "用法：wxpush status" "status 多余参数带 usage"
if grep -qF "配置文件：" "$WORK/out"; then
    bad "status 多余参数未误执行"
else
    ok "status 多余参数未误执行"
fi

run qr
assert_rc_nonzero "qr 缺文本退出码非 0"
assert_err_has "用法：wxpush qr <文本>" "qr 缺文本带 usage"

run qr "https://example.com" extra
assert_rc_nonzero "qr 多余参数退出码非 0"
assert_err_has "未知参数：extra" "qr 多余参数给出明确报错"
assert_err_has "用法：wxpush qr <文本>" "qr 多余参数带 usage"

run qr --bogus
assert_rc_nonzero "qr 未知 flag 退出码非 0"
assert_err_has "未知参数：--bogus" "qr 未知 flag 给出明确报错"
assert_err_has "用法：wxpush qr <文本>" "qr 未知 flag 带 usage"

run qr -x
assert_rc_nonzero "qr 未知短选项退出码非 0"
assert_err_has "未知参数：-x" "qr 未知短选项给出明确报错"
assert_err_has "用法：wxpush qr <文本>" "qr 未知短选项带 usage"

run qr -
assert_rc 0 "qr - 退出码为 0"
if grep -qE '[▀▄█]' "$WORK/out" && ! grep -qF "wxpush qr ——" "$WORK/out"; then
    ok "qr - 将单个 - 作为文本渲染"
else
    bad "qr - 应将单个 - 作为文本渲染"
fi

run qr -- -h
assert_rc 0 "qr -- -h 退出码为 0"
if grep -qE '[▀▄█]' "$WORK/out" && ! grep -qF "wxpush qr ——" "$WORK/out"; then
    ok "qr -- -h 按字面文本渲染而非帮助"
else
    bad "qr -- -h 应按字面文本渲染"
fi

run qr -- --help
assert_rc 0 "qr -- --help 退出码为 0"
if grep -qE '[▀▄█]' "$WORK/out" && ! grep -qF "wxpush qr ——" "$WORK/out"; then
    ok "qr -- --help 按字面文本渲染而非输出帮助"
else
    bad "qr -- --help 应按字面文本渲染二维码"
fi

run send --image
assert_rc_nonzero "send --image 缺路径退出码非 0"
assert_err_has "用法：wxpush send" "send --image 缺路径带 usage"

run send -t
assert_rc_nonzero "send -t 缺值退出码非 0"
assert_err_has "参数 -t 缺少标题内容" "send -t 缺值给出明确报错"
assert_err_has "用法：wxpush send" "send -t 缺值带 usage"

start_mock empty ok confirmed "" full_url ok
export WXPUSH_CONF_DIR="$WORK/c14"
write_conf "$WXPUSH_CONF_DIR" seed-token ctx-help wxid_help
run send --help
assert_rc 0 "有登录态时 send --help 退出码为 0"
assert_out_has "wxpush send ——" "有登录态时 send --help 输出帮助"
assert_err_not_has "还没登录" "send --help 不检查登录态"
run send --image "$MEDIA_DIR/pic.png" --help
assert_rc 0 "send --image ... --help 退出码为 0"
assert_out_has "wxpush send ——" "send --image ... --help 输出帮助"
run send -t x --help
assert_rc 0 "send 选项值后的 --help 退出码为 0"
assert_out_has "wxpush send ——" "send 选项值后的 --help 输出帮助"
run send --bogus
assert_rc_nonzero "有登录态时 send --bogus 退出码非 0"
check_log "help 与未知参数不发起任何网络请求" '
import os, sys
sys.exit(0 if not [l for l in open(os.environ["LOG"]) if l.strip()] else 1)
'
run send -- --help
assert_rc 0 "send -- --help 按字面内容发送"
check_log "send -- --help 实际发送 --help 文本" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
send = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(send) == 1
         and send[0]["body"]["msg"]["item_list"][0]["text_item"]["text"]
         == "--help" else 1)
'
run send -t --help 正文
assert_rc 0 "send -t --help 正文 正常发送"
assert_out_has "已发送" "标题为 --help 时输出已发送"
run send --title -h 正文
assert_rc 0 "send --title -h 正文 正常发送"
assert_out_has "已发送" "标题为 -h 时输出已发送"
check_log "send 选项值为 -h/--help 时按标题发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
send = [e for e in es if e["path"].endswith("/sendmessage")]
texts = [e["body"]["msg"]["item_list"][0]["text_item"]["text"] for e in send]
sys.exit(0 if texts == ["--help", "--help\n正文", "-h\n正文"] else 1)
'
stop_mock

CLI_CHECK="$WORK/cli_check"
if clang -std=c99 -Wall -Wextra -O2 -I"$ROOT/src" \
    "$ROOT/tests/cli_check.c" "$ROOT/src/cli.c" \
    -o "$CLI_CHECK" >"$WORK/cli.build" 2>&1 &&
    "$CLI_CHECK" >"$WORK/cli.out" 2>&1; then
    ok "cli_check：嵌套子命令与 help/错误分发自检"
else
    bad "cli_check 失败：$(tr '\n' ' ' <"$WORK/cli.out" 2>/dev/null)"
fi

echo
echo "通过 ${PASS}，失败 ${FAIL}"
[ "$FAIL" -eq 0 ]
