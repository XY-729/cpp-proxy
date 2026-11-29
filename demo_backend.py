import argparse
import io
import json
import time
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs


class Handler(SimpleHTTPRequestHandler):
    def do_POST(self):
        if self.path != "/chat/completions":
            self.reply_json(404, {"error": {"message": "Route not found"}})
            return

        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 64 * 1024:
                raise ValueError
            request = json.loads(self.rfile.read(length))
            if not isinstance(request, dict):
                raise ValueError
            model = request.get("model")
            messages = request.get("messages")
            if not isinstance(model, str) or not model or not isinstance(messages, list) or not messages:
                raise ValueError
            if request.get("stream", False) is not False:
                self.reply_json(400, {"error": {"message": "The local mock supports stream=false"}})
                return
            message = messages[-1]
            if not isinstance(message, dict) or not isinstance(message.get("content"), str):
                raise ValueError
        except (ValueError, UnicodeError):
            self.reply_json(400, {"error": {"message": "Expected model and messages with text content"}})
            return

        self.reply_json(200, {
            "id": "chatcmpl-local-mock",
            "object": "chat.completion",
            "created": int(time.time()),
            "model": model,
            "choices": [{
                "index": 0,
                "message": {"role": "assistant", "content": "Mock: " + message["content"]},
                "finish_reason": "stop",
            }],
        })

    def reply_json(self, status, result):
        body = json.dumps(result).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def send_head(self):
        path, _, query = self.path.partition("?")
        if path != "/api/add":
            return super().send_head()

        time.sleep(self.server.api_delay)

        try:
            params = parse_qs(query, keep_blank_values=True, max_num_fields=16)
            raw_a, = params["a"]
            raw_b, = params["b"]
            result = {"sum": int(raw_a) + int(raw_b)}
            status = 200
        except (KeyError, ValueError):
            result = {"error": "a and b must each be one integer"}
            status = 400

        result["backend"] = self.server.server_port
        body = json.dumps(result).encode("utf-8")

        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        return io.BytesIO(body)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("port", type=int)
    parser.add_argument("directory")
    parser.add_argument("--delay", type=float, default=0)
    args = parser.parse_args()

    handler = partial(Handler, directory=args.directory)
    with ThreadingHTTPServer(("127.0.0.1", args.port), handler) as server:
        server.api_delay = args.delay
        print(f"Backend on 127.0.0.1:{server.server_port}", flush=True)
        server.serve_forever()