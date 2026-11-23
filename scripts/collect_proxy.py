#!/usr/bin/env python3
"""collect_proxy.py — logging pass-through proxy for the official local
procon-server. Records every POST / (actions) and POST /agent (kinds) body
per token, forwards everything verbatim. After the match, the driver
replays all recorded plans through OUR CoreSimulator to score all teams.

Usage: collect_proxy.py <listen_port> <upstream_port> <record_file.json>
"""

import json, sys, threading, time, urllib.request, urllib.error
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LISTEN = int(sys.argv[1])
UPSTREAM_PORT = int(sys.argv[2])
REC = sys.argv[3]
UP = f"http://127.0.0.1:{UPSTREAM_PORT}"

rec_lock = threading.Lock()
records = {"posts": []}


def persist():
    with rec_lock:
        with open(REC, "w") as f:
            json.dump(records, f)


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def _forward(self, method):
        ln = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(ln) if ln else None
        url = UP + self.path
        # forward ALL client headers (Procon-Token auth!) minus hop-by-hop
        fwd = {"User-Agent": "curl/8.4.0"}
        for k, v in self.headers.items():
            if k.lower() in (
                "host",
                "content-length",
                "connection",
                "accept-encoding",
                "transfer-encoding",
            ):
                continue
            fwd[k] = v
        req = urllib.request.Request(
            url,
            data=body,
            method=method,
            headers=fwd,
        )
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                data, code, hdrs = r.read(), r.status, r.headers
        except urllib.error.HTTPError as e:
            data, code, hdrs = e.read(), e.code, e.headers
        except Exception as e:
            data = json.dumps({"code": "ProxyError", "message": str(e)}).encode()
            code = 502
            hdrs = {}
        if method == "POST" and body is not None:
            try:
                rec = {
                    "t": time.time(),
                    "path": self.path,
                    "token": self.headers.get("Procon-Token"),
                    "body": json.loads(body.decode()),
                }
                with rec_lock:
                    records["posts"].append(rec)
                persist()
            except Exception:
                pass
        elif method == "GET" and self.path.split("?")[0] == "/" and code == 200:
            # snapshot GET / per (day, token): FIRST view of each day wins —
            # it's the traffic state the engines actually planned against.
            try:
                d = json.loads(data.decode())
                if isinstance(d, dict) and d.get("day") is not None:
                    tok = (
                        self.headers.get("Procon-Token")
                        or self.path.split("token=")[-1]
                    )
                    with rec_lock:
                        gets = records.setdefault("gets", {})
                        day_key = str(int(d["day"]))
                        day_map = gets.setdefault(day_key, {})
                        if tok not in day_map:
                            day_map[tok] = d
                    persist()
            except Exception:
                pass
        self.send_response(code)
        for k in ("Content-Type",):
            if k in hdrs:
                self.send_header(k, hdrs[k])
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self._forward("GET")

    def do_POST(self):
        self._forward("POST")

    def log_message(self, *a):
        pass


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", LISTEN), H).serve_forever()
