#!/usr/bin/env python3
"""probe.py — authenticated HEXUDON API probe. Usage: python3 probe.py <endpoint>"""
import sys, json, urllib.request

def load_env():
    env = {}
    for line in open("/Users/minh/Code/Project/PROCON26/.env"):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            env[k.strip()] = v.strip()
    return env

env = load_env()
base = env.get("HEXUDON_API_BASE", "https://hexudon.hairbui76.id.vn").rstrip("/")
token = env["HEXUDON_TOKEN"]
gid = env.get("HEXUDON_GAME_ID") or "c57bfe4b-55ef-416f-893f-1ccaf86a8b87"

def call(ep, body=None):
    url = f"{base}/api/game/{ep}"
    data = None
    req = urllib.request.Request(url + "?game_id=" + gid)
    if body is not None:
        req = urllib.request.Request(url, data=json.dumps(body).encode(), method="POST",
                                     headers={"Content-Type": "application/json"})
    req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=20) as r:
            return r.status, json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read().decode())
        except Exception: return e.code, {}

if __name__ == "__main__":
    ep = sys.argv[1] if len(sys.argv) > 1 else "state"
    st, body = call(ep)
    print(f"HTTP {st}")
    print(json.dumps(body, indent=2)[:4000])
