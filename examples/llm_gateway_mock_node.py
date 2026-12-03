#!/usr/bin/env python3
"""模拟推理节点：无需模型，支持普通 JSON 和逐段 SSE 响应，仅用于本地联调。"""

import argparse
import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class MockInferenceHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def send_json(self, status, value):
        body = json.dumps(value, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        # 完整消费请求正文，确保同一 Keep-Alive 连接可以处理下一次请求。
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0 or length > 1024 * 1024:
                raise ValueError("invalid body size")
            request = json.loads(self.rfile.read(length))
            if not isinstance(request, dict):
                raise ValueError("expected object")
        except (ValueError, UnicodeError):
            self.close_connection = True
            self.send_json(400, {"error": "invalid JSON request"})
            return

        path = self.path.split("?", 1)[0]
        if path not in ("/v1/chat/completions", "/v1/completions"):
            self.send_json(404, {"error": "not found"})
            return
        if request.get("model") != "mock-model":
            self.send_json(404, {"error": "unknown model"})
            return

        chat = path == "/v1/chat/completions"
        parts = ["你好", "，这是", "模拟推理节点", "的流式响应。"]
        if not request.get("stream", False):
            answer = "".join(parts)
            choice = {"message": {"role": "assistant", "content": answer}} if chat else {"text": answer}
            choice.update(index=0, finish_reason="stop")
            self.send_json(200, {"model": "mock-model", "choices": [choice]})
            return

        # SSE 是正文格式，chunked 是 HTTP 分帧；每次 flush 让网关能及时读到数据。
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        try:
            for part in parts:
                choice = {"delta": {"content": part}} if chat else {"text": part}
                choice.update(index=0, finish_reason=None)
                self.send_event({"model": "mock-model", "choices": [choice]})
                time.sleep(0.3)
            choice = {"delta": {}} if chat else {"text": ""}
            choice.update(index=0, finish_reason="stop")
            self.send_event({"model": "mock-model", "choices": [choice]})
            self.send_event("[DONE]")
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            # 下游断开后停止生成，不再继续写入当前连接。
            self.close_connection = True

    def send_event(self, value):
        data = value if isinstance(value, str) else json.dumps(value, ensure_ascii=False)
        body = ("data: " + data + "\n\n").encode("utf-8")
        self.wfile.write(f"{len(body):x}\r\n".encode("ascii") + body + b"\r\n")
        self.wfile.flush()


def main():
    # Usage（在仓库根目录执行）：
    #   python3 examples/llm_gateway_mock_node.py --port 18081
    # 此节点不自动注册或发心跳；网关启动、注册、心跳和 curl 推理命令见
    # llm_gateway/src/main.cc 中 main 上方的 usage 注释。
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=18081)
    args = parser.parse_args()
    with ThreadingHTTPServer(("127.0.0.1", args.port), MockInferenceHandler) as server:
        print(f"mock node listening on http://127.0.0.1:{args.port}", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
