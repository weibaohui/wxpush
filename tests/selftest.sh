#!/usr/bin/env bash
# wxpush 自测：用 mock iLink 服务器跑通 login / bind / send 的协议细节。
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN="$ROOT/wxpush"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/wxpush-test.XXXXXX")
LOG="$WORK/mock.log"
PORTFILE="$WORK/port"
MOCK_PID=""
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

cleanup() {
    stop_mock
    rm -rf "$WORK"
}
trap cleanup EXIT

start_mock() {
    local um="${1:-message}" sm="${2:-ok}" qm="${3:-confirmed}"
    stop_mock
    rm -f "$LOG" "$PORTFILE"
    MOCK_LOG="$LOG" MOCK_UPDATES="$um" MOCK_SEND="$sm" MOCK_QR="$qm" \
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

echo "== 6. 无 context_token 且无消息：提示去微信发消息 =="
start_mock empty ok
export WXPUSH_CONF_DIR="$WORK/c6"
write_conf "$WXPUSH_CONF_DIR" seed-token "" ""
run send "x"
assert_rc_nonzero "无会话凭据时退出码非 0"
assert_err_has "ClawBot" "提示给 ClawBot 发消息"
assert_err_has "微信" "提示在微信里操作"
check_log "只拉一次 getupdates 且不发送" '
import json, os, sys
es = [json.loads(l) for l in open(os.environ["LOG"])]
u = [e for e in es if e["path"].endswith("/getupdates")]
s = [e for e in es if e["path"].endswith("/sendmessage")]
sys.exit(0 if len(u) == 1 and len(s) == 0 else 1)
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

echo
echo "通过 ${PASS}，失败 ${FAIL}"
[ "$FAIL" -eq 0 ]
