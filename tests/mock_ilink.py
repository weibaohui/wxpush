#!/usr/bin/env python3
"""iLink 协议 mock 服务器（仅标准库）。

按路径返回固定 JSON，并把每次请求的「方法 + 路径 + 头 + body」以 JSON Lines
追加到 MOCK_LOG，供 tests/selftest.sh 断言。

环境变量：
  MOCK_LOG      日志文件路径
  MOCK_UPDATES  getupdates 行为：message（默认）/ empty / expired / error /
                script（按 MOCK_UPDATES_SCRIPT 的顺序逐次响应，之后重复最后一步）
  MOCK_UPDATES_SCRIPT  script 模式的 JSON 文件路径或 JSON 字符串，元素为
                {"delay_ms": 可选延迟毫秒, "json": 响应对象, "status": 可选状态码}
  MOCK_SEND     sendmessage 行为：ok（默认）/ error / prepare / expired /
                http500 / fail-once（第一次返错，之后成功）
  MOCK_SEND_WAIT_UPDATES  fail-once 首次失败前等待的 getupdates 序号（可选）
  MOCK_QR       get_qrcode_status 行为：confirmed（默认）/ expired / wait
"""

import argparse
import base64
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
QR_MODE = os.environ.get("MOCK_QR", "confirmed")

LOG_LOCK = threading.Lock()
SEND_COUNT = 0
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
        except (ValueError, UnicodeDecodeError):
            body = body_bytes.decode("utf-8", "replace")
        entry = {
            "ts": time.time(),
            "method": self.command,
            "path": urlparse(self.path).path,
            "query": parse_qs(urlparse(self.path).query),
            "headers": {k.lower(): v for k, v in self.headers.items()},
            "body": body,
            "uin_decoded": self._decode_uin(),
        }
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

    def _send_json(self, payload, status=200):
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        try:
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass  # 客户端超时后已断开

    def _send_raw(self, data, status=500):
        try:
            self.send_response(status)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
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
        global SEND_COUNT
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

        if path.endswith("/sendmessage"):
            if SEND_MODE == "fail-once":
                with LOG_LOCK:
                    SEND_COUNT += 1
                    first = SEND_COUNT == 1
                if first:
                    deadline = time.time() + 10
                    while SEND_WAIT_UPDATES > 0 and time.time() < deadline:
                        with LOG_LOCK:
                            ready = UPDATES_INDEX >= SEND_WAIT_UPDATES
                        if ready:
                            break
                        time.sleep(0.01)
                    self._send_json({"ret": -3, "errmsg": "mock transient failure"})
                else:
                    self._send_json({"ret": 0})
            elif SEND_MODE == "error":
                self._send_json({"ret": -3, "errmsg": "mock send failure"})
            elif SEND_MODE == "prepare":
                self._send_json({"ret": -2, "errmsg": "prepare failed"})
            elif SEND_MODE == "expired":
                self._send_json({"ret": -14, "errmsg": "token expired"})
            elif SEND_MODE == "http500":
                self._send_raw("server down")
            else:
                self._send_json({"ret": 0})
            return

        self._send_json({"error": "unknown endpoint"}, status=404)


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
