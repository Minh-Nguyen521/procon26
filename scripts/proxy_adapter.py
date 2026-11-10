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
    if not _state["n_agents"]:
        # /api/game/config's "agents" field carries the real fleet size
        # (same endpoint our own solver uses for agentStartCells).
        try:
            st2, s2 = up(
                "GET", f"/api/game/config?game_id={urllib.parse.quote(GAME_ID)}"
            )
            if st2 == 200 and isinstance(s2.get("agents"), list):
                _state["n_agents"] = len(s2["agents"])
        except Exception:
            pass
    if not _state["n_agents"]:
        # /state teams.<tid>.agents[] (populated once kinds are submitted)
        try:
            st2, s2 = up(
                "GET", f"/api/game/state?game_id={urllib.parse.quote(GAME_ID)}"
            )
            if st2 == 200:
                for t, tm in (s2.get("teams") or {}).items():
                    ags = tm.get("agents")
                    if isinstance(ags, list) and ags:
                        _state["n_agents"] = len(ags)
                        break
        except Exception:
            pass
    if not _state["n_agents"]:
        # last resort: probe with a 1-element junk POST — the server's
        # validation error leaks "expected N agent types, got 1". Harmless
        # (rejected) during the kind-selection window only; guarded below.
        try:
            st2, s2 = up(
                "POST",
                "/api/game/agent-types",
                json.dumps({"game_id": GAME_ID, "types": [0]}),
            )
            if st2 == 400 and "expected" in str(s2.get("detail", "")):
                _state["n_agents"] = int(
                    str(s2["detail"]).split("expected")[1].split()[0]
                )
        except Exception:
            pass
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
    _state["is_practice"] = bool(b.get("is_practice", False))
    import time as _t

    return {
        # startsAt 60s in the future: official clients compute the kind
        # deadline as min(recv+sizeLimit, startsAt) — startsAt=now made
        # remaining NEGATIVE for them (o-udon logged remainingMs=-756 and
        # skipped selection). +60s gives a usable window without eating
        # the self-paced practice day clock.
        "startsAt": int(_t.time()) + int(os.environ.get("PROXY_START_IN_S", "60")),
        "daySeconds": [_int(x) for x in b.get("daySeconds", [])],
        "daySteps": [_int(x) for x in b.get("daySteps", [])],
        # ^ AS-IS: official clients translate day 0-based -> internal 1-based
        # themselves (official_state_to_internal), then index daySteps[d-1].
        # A dummy row here DOUBLE-shifted: day-1 planned with day-0 steps
        # (228 vs 123 -> 409). Server practice days are SELF-PACED (advance
        # right after a day's submit), which keeps clients in lockstep.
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
            # OFFICIAL protocol numbers days 1-based; hexudon is 0-based.
            # The asahikawa client derives steps via daySteps[day-1] with day
            # taken VERBATIM from this payload, so shifting `day` here worked
            # — but racing (client saw next day before server advanced) mixed
            # views. Instead we keep `day` as-is and prepend a dummy step
            # count to daySteps in /setting, making 1-based indexing land on
            # the right row. (day 0 stays 0-based; daySteps[0] is a dummy.)
            if d.get("day") is not None:
                _state["srv_day"] = d["day"]
            # INJECT the authoritative per-day step count: /api/game/day does
            # not carry one (only a countdown endsAt), and official-protocol
            # clients (asahikawa) plan off the `steps` field — without it they
            # index daySteps[] by their own day counter and end up ONE DAY OFF
            # (409: "plan uses 228 steps, must use exactly 123").
            sts, sd = up(
                "GET", f"/api/game/state?game_id={urllib.parse.quote(GAME_ID)}"
            )
            if sts == 200 and sd.get("steps_today") is not None:
                d["steps"] = sd["steps_today"]
            # upstream /day carries a COUNTDOWN ("endsAt": 60.0 = seconds left
            # in this day window) — but official clients interpret endsAt as
            # an EPOCH INSTANT and refuse to plan when it's in the past.
            # Translate: now + countdown. Derived from the server's real
            # clock, so clients neither drift into the next day nor stall
            # (old synthetic fixed +30s desynced when the flip ran late).
            ds_cd = d.get("endsAt")
            if isinstance(ds_cd, (int, float)) and 0 < ds_cd < 1e6:
                import time as _t

                d["endsAt"] = int(_t.time()) + int(ds_cd)
            else:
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
            # AUTO-LEARN agent count from the server's own validation error:
            # "expected N agent types, got M" — the board API never discloses
            # N, and map-size heuristics lie (32x32 games run 4 or 7 agents).
            msg = str(r.get("detail", ""))
            if st == 400 and "selection is closed" in msg:
                # kinds already locked (usually OUR earlier truncated POST, or
                # the window elapsed) — not an error for the guest client: it
                # proceeds with whatever kinds it chose (server-side ours stand).
                self._reply(200, {"ok": True, "note": "selection already closed"})
                return
            if st == 400 and "expected" in msg and "got" in msg:
                try:
                    _state["n_agents"] = int(msg.split("expected")[1].split()[0])
                except Exception:
                    pass
                # RETRY with the correct length: pad with patrols / truncate.
                # Map-size heuristics guess 7 on 32x32 games that run 4 —
                # guests otherwise fall back to all-patrol and wreck the game.
                try:
                    N = _state["n_agents"]
                    if len(inner) != N:
                        fixed = (inner + [0] * N)[:N]
                        payload = json.dumps({"game_id": GAME_ID, "types": fixed})
                        st, r = up("POST", "/api/game/agent-types", payload)
                except Exception:
                    pass
            self._reply(200 if st == 200 else map_code(st), r)
        elif path == "/":
            # body: [[actions]] -> need day: read current day first
            st, d = fetch_day()
            if st != 200:
                self._reply(map_code(st), d)
                return
            # opponent sent 1-based day; translate back to server 0-based
            day = _state.get("srv_day")
            if day is None:
                day = d.get("day")
            # LIVE games submit via /api/game/actions; only practice ones use
            # the self-paced /api/game/practice/actions (hardcoding practice
            # 409'd every submit on live games: "not a practice game").
            ep = "practice/actions" if _state.get("is_practice") else "actions"
            inner = json.loads(body)
            payload = json.dumps({"game_id": GAME_ID, "day": day, "actions": inner})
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
