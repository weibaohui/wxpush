#!/usr/bin/env python3
"""iLink 协议 mock 服务器（仅标准库）。

按路径返回固定 JSON，并把每次请求的「方法 + 路径 + 头 + body」以 JSON Lines
追加到 MOCK_LOG，供 tests/selftest.sh 断言。

环境变量：
  MOCK_LOG      日志文件路径
  MOCK_UPDATES  getupdates 行为：message（默认）/ empty / expired / error /
                script（按 MOCK_UPDATES_SCRIPT 的顺序逐次响应，之后重复最后一步）
  MOCK_UPDATES_SCRIPT  script 模式的 JSON 文件路径或 JSON 字符串，元素为
                {"delay_ms": 可选延迟毫秒, "json": 响应对象,
                 "status": 可选状态码, "drop": 可选 true（直接断开连接）}
  MOCK_SEND     sendmessage 行为：ok（默认）/ error / prepare / expired /
                http500 / fail-once（第一次返错，之后成功）/
                fail-once-media / prepare-once / prepare-once-media /
                no-message-id / empty / errcode / drop（始终断开）/
                drop-once（首次断开，之后成功）/ drop-twice（前两次断开）
  MOCK_SEND_WAIT_UPDATES  fail-once 首次失败前等待的 getupdates 序号（可选）
  MOCK_SEND_DELAY_MS  sendmessage 响应前的延迟毫秒数（可选，用于模拟并发与超时）
  MOCK_QR       get_qrcode_status 行为：confirmed（默认）/ expired / wait
  MOCK_UPLOAD   getuploadurl 行为：full_url（默认）/ upload_param / no_url /
                error / errcode / expired / http500 / http500-once /
                timeout-once
  MOCK_CDN      CDN /c2c/upload 行为：ok（默认）/ fail-once / fail-twice /
                error500 / client400 / missing-header / timeout-once / slow
"""

import argparse
import base64
import hashlib
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

LOG_PATH = os.environ.get("MOCK_LOG", "/tmp/wxpush_mock.log")
UPDATES_MODE = os.environ.get("MOCK_UPDATES", "message")
SEND_MODE = os.environ.get("MOCK_SEND", "ok")
SEND_WAIT_UPDATES = int(os.environ.get("MOCK_SEND_WAIT_UPDATES", "0"))
SEND_DELAY_MS = int(os.environ.get("MOCK_SEND_DELAY_MS", "0"))
QR_MODE = os.environ.get("MOCK_QR", "confirmed")
UPLOAD_MODE = os.environ.get("MOCK_UPLOAD", "full_url")
CDN_MODE = os.environ.get("MOCK_CDN", "ok")

LOG_LOCK = threading.Lock()
SEND_COUNT = 0
MEDIA_SEND_COUNT = 0
UPLOAD_COUNT = 0
CDN_COUNT = 0
UPDATES_INDEX = 0


def load_updates_script():
    raw = os.environ.get("MOCK_UPDATES_SCRIPT", "")
    if not raw:
        return []
    if os.path.isfile(raw):
        with open(raw, encoding="utf-8") as fp:
            return json.load(fp)
    return json.loads(raw)


UPDATES_SCRIPT = load_updates_script() if UPDATES_MODE == "script" else []


class Handler(BaseHTTPRequestHandler):
    server_version = "MockILink/1.0"

    def log_message(self, fmt, *args):  # 静默默认访问日志
        pass

    def _record(self, body_bytes):
        try:
            body = json.loads(body_bytes.decode("utf-8")) if body_bytes else None
            is_json = True
        except (ValueError, UnicodeDecodeError):
            body = body_bytes.decode("utf-8", "replace")
            is_json = False
        entry = {
            "ts": time.time(),
            "method": self.command,
            "path": urlparse(self.path).path,
            "raw_query": urlparse(self.path).query,
            "query": parse_qs(urlparse(self.path).query),
            "headers": {k.lower(): v for k, v in self.headers.items()},
            "uin_decoded": self._decode_uin(),
        }
        if is_json:
            entry["body"] = body
        elif body_bytes:
            entry["body_size"] = len(body_bytes)
            entry["body_sha256"] = hashlib.sha256(body_bytes).hexdigest()
            if len(body_bytes) <= 4 * 1024 * 1024:
                entry["body_b64"] = base64.b64encode(body_bytes).decode("ascii")
        with LOG_LOCK:
            with open(LOG_PATH, "a", encoding="utf-8") as fp:
                fp.write(json.dumps(entry, ensure_ascii=False) + "\n")

    def _decode_uin(self):
        raw = self.headers.get("X-WECHAT-UIN")
        if not raw:
            return None
        try:
            return base64.b64decode(raw).decode("utf-8")
        except (ValueError, UnicodeDecodeError):
            return None

    def _send_json(self, payload, status=200, extra_headers=None):
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        try:
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            for key, value in (extra_headers or {}).items():
                self.send_header(key, value)
            self.end_headers()
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass  # 客户端超时后已断开

    def _send_raw(self, data, status=500, extra_headers=None):
        if isinstance(data, str):
            data = data.encode("utf-8")
        try:
            self.send_response(status)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(data)))
            for key, value in (extra_headers or {}).items():
                self.send_header(key, value)
            self.end_headers()
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _send_empty(self, status=200, extra_headers=None):
        try:
            self.send_response(status)
            self.send_header("Content-Length", "0")
            for key, value in (extra_headers or {}).items():
                self.send_header(key, value)
            self.end_headers()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _next_script_step(self):
        global UPDATES_INDEX
        with LOG_LOCK:
            idx = UPDATES_INDEX
            UPDATES_INDEX += 1
        if not UPDATES_SCRIPT:
            return {}
        if idx >= len(UPDATES_SCRIPT):
            return UPDATES_SCRIPT[-1]
        return UPDATES_SCRIPT[idx]

    def _handle_script_updates(self):
        step = self._next_script_step()
        delay_ms = step.get("delay_ms", 0)
        if delay_ms:
            time.sleep(delay_ms / 1000.0)
        if step.get("drop"):
            self.close_connection = True
            return
        payload = step.get("json", {"ret": 0, "msgs": []})
        self._send_json(payload, status=step.get("status", 200))

    def do_GET(self):
        self._record(b"")
        path = urlparse(self.path).path
        if path.endswith("/get_bot_qrcode"):
            self._send_json(
                {
                    "qrcode": "mock-qrcode-key",
                    "qrcode_img_content": "https://ilinkai.weixin.qq.com/qr/mock-fixed",
                }
            )
            return
        if path.endswith("/get_qrcode_status"):
            if QR_MODE == "expired":
                self._send_json({"status": "expired"})
            elif QR_MODE == "wait":
                self._send_json({"status": "wait"})
            else:
                port = self.server.server_address[1]
                self._send_json(
                    {
                        "status": "confirmed",
                        "bot_token": "mock-token-abc123",
                        "baseurl": f"http://127.0.0.1:{port}/",
                    }
                )
            return
        self._send_json({"error": "unknown endpoint"}, status=404)

    def do_POST(self):
        global SEND_COUNT, MEDIA_SEND_COUNT, UPLOAD_COUNT, CDN_COUNT
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        self._record(body)
        path = urlparse(self.path).path

        if path.endswith("/getupdates"):
            if UPDATES_MODE == "script":
                self._handle_script_updates()
            elif UPDATES_MODE == "empty":
                self._send_json(
                    {"ret": 0, "get_updates_buf": "buf-1", "msgs": []}
                )
            elif UPDATES_MODE == "expired":
                self._send_json({"ret": -14, "errmsg": "session timeout"})
            elif UPDATES_MODE == "error":
                self._send_json({"ret": -5, "errmsg": "mock updates failure"})
            else:
                self._send_json(
                    {
                        "ret": 0,
                        "get_updates_buf": "buf-2",
                        "msgs": [
                            {
                                "message_type": 2,
                                "from_user_id": "wxid_bot_self",
                                "context_token": "ctx-echo",
                                "item_list": [
                                    {"type": 1, "text_item": {"text": "bot echo"}}
                                ],
                            },
                            {
                                "message_type": 1,
                                "from_user_id": "wxid_user_1",
                                "context_token": "ctx-token-1",
                                "item_list": [
                                    {"type": 1, "text_item": {"text": "你好"}}
                                ],
                            },
                        ],
                    }
                )
            return

        if path.endswith("/getuploadurl"):
            try:
                payload = json.loads(body.decode("utf-8")) if body else {}
            except (ValueError, UnicodeDecodeError):
                payload = {}
            with LOG_LOCK:
                UPLOAD_COUNT += 1
                n = UPLOAD_COUNT
            filekey = payload.get("filekey", "")
            if UPLOAD_MODE == "http500":
                self._send_raw(b"mock upload 500", status=500)
            elif UPLOAD_MODE == "http500-once" and n == 1:
                self._send_raw(b"mock upload 500", status=500)
            elif UPLOAD_MODE == "timeout-once" and n == 1:
                time.sleep(1.0)
                port = self.server.server_address[1]
                self._send_json(
                    {
                        "ret": 0,
                        "upload_full_url": (
                            f"http://127.0.0.1:{port}/c2c/upload"
                            f"?encrypted_query_param=mock-upload-param-{n}"
                            f"&filekey={filekey}"
                        ),
                    }
                )
            elif UPLOAD_MODE == "error":
                self._send_json({"ret": -1, "errmsg": "mock upload rejected"})
            elif UPLOAD_MODE == "errcode":
                self._send_json(
                    {"ret": 0, "errcode": -1, "errmsg": "mock errcode rejected"}
                )
            elif UPLOAD_MODE == "expired":
                self._send_json({"ret": -14, "errmsg": "token expired"})
            elif UPLOAD_MODE == "no_url":
                self._send_json({"ret": 0})
            elif UPLOAD_MODE == "upload_param":
                self._send_json(
                    {"ret": 0, "upload_param": "mock upload/param+=="}
                )
            else:
                port = self.server.server_address[1]
                self._send_json(
                    {
                        "ret": 0,
                        "upload_full_url": (
                            f"http://127.0.0.1:{port}/c2c/upload"
                            f"?encrypted_query_param=mock-upload-param-{n}"
                            f"&filekey={filekey}&taskid=mock-task"
                        ),
                    }
                )
            return

        if path.endswith("/c2c/upload"):
            with LOG_LOCK:
                CDN_COUNT += 1
                n = CDN_COUNT
            if CDN_MODE == "client400":
                self._send_raw(
                    b"bad upload",
                    status=400,
                    extra_headers={"x-error-message": "mock bad upload"},
                )
            elif CDN_MODE == "error500":
                self._send_raw(
                    b"server down",
                    status=500,
                    extra_headers={"x-error-message": "mock cdn down"},
                )
            elif CDN_MODE in ("fail-once", "fail-twice") and (
                n == 1 or (CDN_MODE == "fail-twice" and n == 2)
            ):
                self._send_raw(
                    b"busy",
                    status=500,
                    extra_headers={"x-error-message": "mock cdn busy"},
                )
            elif CDN_MODE == "missing-header":
                self._send_empty(status=200)
            elif CDN_MODE == "timeout-once" and n == 1:
                time.sleep(1.0)
                self._send_empty(
                    status=200,
                    extra_headers={"x-encrypted-param": f"mock-download-param-{n}"},
                )
            elif CDN_MODE == "slow":
                time.sleep(2.0)
                self._send_empty(
                    status=200,
                    extra_headers={"x-encrypted-param": f"mock-download-param-{n}"},
                )
            else:
                self._send_empty(
                    status=200,
                    extra_headers={"x-encrypted-param": f"mock-download-param-{n}"},
                )
            return

        if path.endswith("/sendmessage"):
            try:
                payload = json.loads(body.decode("utf-8")) if body else {}
            except (ValueError, UnicodeDecodeError):
                payload = {}
            if SEND_DELAY_MS > 0:
                time.sleep(SEND_DELAY_MS / 1000.0)
            items = (payload.get("msg") or {}).get("item_list") or []
            is_media = any(
                isinstance(item, dict) and item.get("type") != 1
                for item in items
            )
            first_fail = False
            if SEND_MODE in ("fail-once", "fail-once-media"):
                with LOG_LOCK:
                    if SEND_MODE == "fail-once":
                        SEND_COUNT += 1
                        first_fail = SEND_COUNT == 1
                    else:
                        MEDIA_SEND_COUNT += 1
                        first_fail = is_media and MEDIA_SEND_COUNT == 1
                if first_fail:
                    self._wait_updates()
                    self._send_json(
                        {"ret": -3, "errmsg": "mock transient failure"}
                    )
                else:
                    self._send_success()
            elif SEND_MODE in ("prepare-once", "prepare-once-media"):
                with LOG_LOCK:
                    if SEND_MODE == "prepare-once":
                        SEND_COUNT += 1
                        first_fail = SEND_COUNT == 1
                    else:
                        MEDIA_SEND_COUNT += 1
                        first_fail = is_media and MEDIA_SEND_COUNT == 1
                if first_fail:
                    self._wait_updates()
                    self._send_json({"ret": -2, "errmsg": "prepare failed"})
                else:
                    self._send_success()
            elif SEND_MODE == "no-message-id":
                self._send_json({"ret": 0})
            elif SEND_MODE == "empty":
                self._send_empty(status=200)
            elif SEND_MODE == "errcode":
                self._send_json(
                    {"ret": 0, "errcode": -5, "errmsg": "mock errcode failure"}
                )
            elif SEND_MODE == "error":
                self._send_json({"ret": -3, "errmsg": "mock send failure"})
            elif SEND_MODE == "prepare":
                self._send_json({"ret": -2, "errmsg": "prepare failed"})
            elif SEND_MODE == "expired":
                self._send_json({"ret": -14, "errmsg": "token expired"})
            elif SEND_MODE == "http500":
                self._send_raw("server down")
            elif SEND_MODE in ("drop", "drop-once", "drop-twice"):
                with LOG_LOCK:
                    SEND_COUNT += 1
                    n = SEND_COUNT
                if (
                    SEND_MODE == "drop"
                    or (SEND_MODE == "drop-once" and n == 1)
                    or (SEND_MODE == "drop-twice" and n <= 2)
                ):
                    self.close_connection = True
                    return
                self._send_success()
            else:
                self._send_success()
            return

        self._send_json({"error": "unknown endpoint"}, status=404)

    def _send_success(self):
        self._send_json({"ret": 0, "message_id": 123456789})

    def _wait_updates(self):
        deadline = time.time() + 10
        while SEND_WAIT_UPDATES > 0 and time.time() < deadline:
            with LOG_LOCK:
                ready = UPDATES_INDEX >= SEND_WAIT_UPDATES
            if ready:
                break
            time.sleep(0.01)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--port-file", required=True)
    args = parser.parse_args()

    open(LOG_PATH, "w", encoding="utf-8").close()
    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    port = server.server_address[1]
    with open(args.port_file, "w", encoding="utf-8") as fp:
        fp.write(str(port))
    print(f"mock ilink listening on 127.0.0.1:{port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    sys.exit(main())
