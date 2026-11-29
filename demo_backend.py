import argparse
import io
import json
import time
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs


class Handler(SimpleHTTPRequestHandler):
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