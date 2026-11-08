#!/usr/bin/env python3
"""Thin adapter proxy: exposes the OFFICIAL PROCON26 protocol (GET /setting,
GET /, POST /agent, POST /, auth via ?token=) backed by our practice server
(API /api/game/*, Bearer auth). Lets opponent bots (30013-o-udon, etc.) run
matches against the same game instances we benchmark on.

Usage: python3 proxy_adapter.py GAME_ID   (token read from ../.env)"""

import json, os, sys, time, urllib.request, urllib.parse, threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

UP = "https://hexudon.hairbui76.id.vn"
GAME_ID = sys.argv[1] if len(sys.argv) > 1 else ""
TOKEN = ""
for line in open(os.path.join(os.path.dirname(__file__), "..", ".env")):
    if line.startswith("HEXUDON_TOKEN="):
        TOKEN = line.strip().split("=", 1)[1]

_state = {"n_agents": 0, "last_day": None}


def up(method, path, body=None):
    req = urllib.request.Request(
        UP + path,
        data=body.encode() if body is not None else None,
        method=method,
        headers={
            "Authorization": "Bearer " + TOKEN,
            "Content-Type": "application/json",
            "User-Agent": "curl/8.4.0",  # upstream blocks python's default UA
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=15) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"{}")
        except Exception:
            return e.code, {}
    except Exception as e:
        return 0, {"detail": str(e)}


def fetch_day():
    st, d = up("GET", f"/api/game/day?game_id={urllib.parse.quote(GAME_ID)}")
    return st, d


def build_setting():
    st, b = up("GET", f"/api/game/board?game_id={urllib.parse.quote(GAME_ID)}")
    if st != 200:
        return None
    # agent count: practice-server reality is queried from state teams first,
    # else N_AGENTS hint env, else map-size heuristic
    n = _state["n_agents"]
    if not n:
        hint = os.environ.get("N_AGENTS")
        if hint:
            n = int(hint)
        else:
            h = (b.get("map", {}) or {}).get("height")
            w = (b.get("map", {}) or {}).get("width")
            size = h or w or 16
            n = {8: 3, 16: 4, 24: 5, 32: 7}.get(size, 4)

    def _int(x):
        return int(x) if x is not None else 0

    _state["daySeconds"] = (b.get("daySeconds") or [30])[0]
    import time as _t

    return {
        # near-future startsAt: clients wait for this to open the kind window,
        # but a big offset eats into the (30s) daily window of the real match
        "startsAt": int(_t.time()),
        "daySeconds": [_int(x) for x in b.get("daySeconds", [])],
        "daySteps": [_int(x) for x in b.get("daySteps", [])],
        "map": b["map"],
        "spots": b["spots"],
        "fuelLimits": b["fuelLimits"],
        "players": b.get("players"),
        "busyThreshold": b.get("busyThreshold"),
        "jammedThreshold": b.get("jammedThreshold"),
        # placeholder starts: real day-0 positions come from GET /
        "agents": [0] * n,
    }


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def authed(self):
        # official-style bots send ?token=; asahikawa sends Procon-Token header
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        if q.get("token"):
            return True
        if self.headers.get("Procon-Token"):
            return True
        return True  # local-only proxy: accept and use the configured upstream token

    def _reply(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        path = u.path.rstrip("/") or "/"
        if path == "/setting":
            # learn agent count opportunistically from the day endpoint
            st, d = fetch_day()
            if st == 200 and isinstance(d.get("agents"), list) and d["agents"]:
                _state["n_agents"] = len(d["agents"])
            s = build_setting()
            if s is None:
                self._reply(503, {"detail": "game not ready"})
            else:
                self._reply(200, s)
        elif path == "/":
            st, d = fetch_day()
            if st != 200:
                self._reply(map_code(st), d)
                return
            if isinstance(d.get("agents"), list) and d["agents"]:
                _state["n_agents"] = len(d["agents"])
            # upstream practice server reports a stale/fixed endsAt (epoch
            # from game creation, months in the past) — strict clients treat
            # that as "day already over" and refuse to plan. Synthesize a
            # per-day FIXED deadline (clients budget off endsAt; a rolling
            # value lets them drift and submit into the next day).
            import time as _t

            ds = _state.get("daySeconds") or 30
            key = ("ends", d.get("day"))
            if _state.get(key) is None:
                _state[key] = int(_t.time()) + int(ds)
            d["endsAt"] = _state[key]
            self._reply(200, d)
        else:
            self._reply(404, {"detail": "no such path"})

    def do_POST(self):
        ln = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(ln).decode() if ln else ""
        u = urllib.parse.urlparse(self.path)
        path = u.path.rstrip("/") or "/"
        if path == "/agent":
            # body: [kinds] -> forward as-is inside the agent-types wrapper
            inner = json.loads(body)
            payload = json.dumps({"game_id": GAME_ID, "types": inner})
            st, r = up("POST", "/api/game/agent-types", payload)
            self._reply(200 if st == 200 else map_code(st), r)
        elif path == "/":
            # body: [[actions]] -> need day: read current day first
            st, d = fetch_day()
            if st != 200:
                self._reply(map_code(st), d)
                return
            day = d.get("day")
            inner = json.loads(body)
            payload = json.dumps({"game_id": GAME_ID, "day": day, "actions": inner})
            ep = "practice/actions" if ":82" in GAME_ID or True else "actions"
            st, r = up("POST", f"/api/game/{ep}", payload)
            if st != 200:
                print(
                    f"[proxy] POST day={day} ep={ep} -> {st} {str(r)[:200]}", flush=True
                )
            if st == 200:
                self._reply(200, {"revision": r.get("revision", 1)})
            else:
                self._reply(map_code(st), r)
        else:
            self._reply(404, {"detail": "no such path"})


def map_code(st):
    return st if st else 502


if __name__ == "__main__":
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8099
    print(f"proxy for {GAME_ID} on :{port}", flush=True)
    ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
