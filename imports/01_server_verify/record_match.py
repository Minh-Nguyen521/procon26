#!/usr/bin/env python3
"""Record raw match data from the answer server for later verification.

Stores per-day JSON (problem snapshot, our submitted answer, server response
with positions/fuel/road states) under records/<match>/<day>.json.
Then imports/01_server_verify/verify_day.cpp replays each record through
our C++ simulator and diffs against server truth.

Usage:
    python3 record_match.py --url http://SERVER --token TOKEN --match NAME

TODO: adapt endpoints to match the official API (mirror src/solver/hex_rest_client.hpp).
"""

import argparse, json, os, sys, time, urllib.request


def get(url, token):
    req = urllib.request.Request(url, headers={"Authorization": f"Bearer {token}"})
    with urllib.request.urlopen(req) as r:
        return json.loads(r.read())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--match", default="match")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "records"))
    args = ap.parse_args()

    outdir = os.path.join(args.out, args.match)
    os.makedirs(outdir, exist_ok=True)
    day = 1
    while True:
        rec_path = os.path.join(outdir, f"{day:02d}.json")
        if os.path.exists(rec_path):
            day += 1
            continue
        # TODO: poll GET / until day data available (mirror hex_rest_client.hpp logic)
        # data = get(args.url, args.token)
        # ... build answer with our solver, POST it, capture response ...
        # json.dump({"problem": ..., "submitted": ..., "server_response": ...},
        #           open(rec_path, "w"))
        print("NOT IMPLEMENTED — wire to official endpoints", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
