#!/usr/bin/env python3
"""Experiment scanner (branch exp/vt-source-tests only): scans several files on VirusTotal with as few
API requests as possible, for the false-positive source tests.

    vt_batch.py OUT.json SUMMARY.md FILE...

All files are uploaded first, then the analyses are polled together (one request per pending file per
poll round), and the per-engine results are taken from the analysis itself (no extra file report).
Key from $VT_API_KEY. $VT_LOOKUP=1 (default) first asks whether VirusTotal already scanned the exact
file in the last $VT_REUSE_HOURS (24) hours and then reuses that result. $VT_RESERVE (default 60): daily
requests left untouched for the main build's automatic scan; when the day's quota would go below it the
script waits ($VT_QUOTA_WAIT_MIN minutes at most, default 0 = stop with exit 3).
Requests are at least 15.5 s apart (public key: 4 a minute); a 429 answer is retried.
"""
import hashlib
import json
import os
import subprocess
import sys
import time
from datetime import datetime
from zoneinfo import ZoneInfo

API = "https://www.virustotal.com/api/v3"
MIN_GAP = 15.5
POLL = 60
MAX_WAIT = 60 * 60
_last = [0.0]
_count = [0]


def key():
    k = os.environ.get("VT_API_KEY", "").strip()
    if not k:
        sys.exit("VT_API_KEY is not set")
    return k


def call(method, url, form_file=None, timeout=1800):
    """curl with the key passed on stdin (never on the command line); returns parsed JSON, None on 404."""
    for _ in range(8):
        wait = _last[0] + MIN_GAP - time.time()
        if wait > 0:
            time.sleep(wait)
        _last[0] = time.time()
        _count[0] += 1
        cmd = ["curl", "-sS", "--retry", "3", "-X", method, "-H", "@-", "-H", "accept: application/json",
               "-w", "\n%{http_code}", "--max-time", str(timeout)]
        if form_file:
            cmd += ["-F", "file=@" + form_file]
        cmd.append(url)
        p = subprocess.run(cmd, input="x-apikey: " + key() + "\n", capture_output=True, text=True)
        body, _, code = p.stdout.rpartition("\n")
        if p.returncode != 0:
            print(f"curl failed ({p.returncode}): {p.stderr.strip()[:200]}; retry", flush=True)
            time.sleep(30)
            continue
        if code == "429":
            print("rate limited (429); waiting 60 s", flush=True)
            time.sleep(60)
            continue
        if code == "404":
            return None
        if not code.startswith("2"):
            print(f"HTTP {code}: {body[:300]}", flush=True)
            time.sleep(30)
            continue
        return json.loads(body) if body.strip() else {}
    sys.exit(f"giving up on {method} {url}")


def quota_left():
    """Daily requests left on this key (the quota endpoint takes the key as the user id)."""
    d = call("GET", f"{API}/users/{key()}/overall_quotas")
    u = d["data"]["api_requests_daily"]["user"]
    return u["allowed"] - u["used"]


def wait_for_quota(need):
    reserve = int(os.environ.get("VT_RESERVE", "60"))
    limit = time.time() + 60 * float(os.environ.get("VT_QUOTA_WAIT_MIN", "0"))
    while True:
        left = quota_left()
        print(f"VirusTotal daily requests left: {left} (need about {need}, keep {reserve})", flush=True)
        if left - need >= reserve:
            return left
        if time.time() > limit:
            print("not enough quota today; stopping", flush=True)
            sys.exit(3)
        time.sleep(600)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def summarize(name, sha, size, stats, results, ts, status):
    flagged = {e: r.get("result") for e, r in sorted(results.items())
               if r.get("category") in ("malicious", "suspicious")}
    answered = sum(stats.get(k, 0) for k in ("malicious", "suspicious", "undetected", "harmless"))
    not_counted = {k: v for k, v in stats.items()
                   if k not in ("malicious", "suspicious", "undetected", "harmless") and v}
    tz = ZoneInfo(os.environ.get("VT_TZ", "America/New_York"))
    when = (datetime.fromtimestamp(ts, tz).strftime("%Y-%m-%d %H:%M %Z") +
            time.strftime(" (%H:%M UTC)", time.gmtime(ts))) if ts else ""
    return {"file": name, "sha256": sha, "size": size, "status": status, "scan_date": when,
            "flagged_count": len(flagged), "answered": answered, "flagged": flagged,
            "not_counted": not_counted, "link": f"https://www.virustotal.com/gui/file/{sha}"}


def scan(paths):
    """Returns one result dict per path (same order)."""
    lookup = os.environ.get("VT_LOOKUP", "1") == "1"
    reuse = float(os.environ.get("VT_REUSE_HOURS", "24")) * 3600
    out, pending = {}, {}
    for path in paths:
        name, size, sha = os.path.basename(path), os.path.getsize(path), sha256(path)
        print(f"{name}: {size / 1e6:.1f} MB, sha256 {sha}", flush=True)
        info = call("GET", f"{API}/files/{sha}") if lookup else None
        attr = (info or {}).get("data", {}).get("attributes", {})
        if info and time.time() - attr.get("last_analysis_date", 0) < reuse:
            print("  scanned recently; reusing that result", flush=True)
            out[path] = summarize(name, sha, size, attr.get("last_analysis_stats", {}),
                                  attr.get("last_analysis_results", {}), attr.get("last_analysis_date", 0),
                                  "reused")
            continue
        if size > 650 * 1024 * 1024:
            out[path] = summarize(name, sha, size, {}, {}, 0, "too big")
            continue
        if info:
            aid = call("POST", f"{API}/files/{sha}/analyse")["data"]["id"]
        else:
            url = f"{API}/files"
            if size > 32 * 1024 * 1024:
                url = call("GET", f"{API}/files/upload_url")["data"]
            t0 = time.time()
            aid = call("POST", url, form_file=path)["data"]["id"]
            print(f"  uploaded in {time.time() - t0:.0f} s", flush=True)
        pending[path] = (aid, name, size, sha)
    started = time.time()
    while pending:
        round_start = time.time()
        for path, (aid, name, size, sha) in list(pending.items()):
            a = call("GET", f"{API}/analyses/{aid}")["data"]["attributes"]
            if a.get("status") == "completed":
                out[path] = summarize(name, sha, size, a.get("stats", {}), a.get("results", {}),
                                      a.get("date", 0), "completed")
                print(f"  {name}: done, {out[path]['flagged_count']} flagged", flush=True)
                del pending[path]
        if not pending:
            break
        if time.time() - started > MAX_WAIT:
            for path, (aid, name, size, sha) in pending.items():
                out[path] = summarize(name, sha, size, {}, {}, 0, "not finished")
            break
        time.sleep(max(0, POLL - (time.time() - round_start)))
    print(f"VirusTotal requests used by this scan: {_count[0]}", flush=True)
    return [out[p] for p in paths]


def markdown(results, title):
    lines = [f"### {title}", "", "| File | Flagged | Engines that flagged it |", "|---|---|---|"]
    for r in results:
        eng = "; ".join(f"{e}: {v}" for e, v in r["flagged"].items()) or "none"
        score = f"{r['flagged_count']} / {r['answered']}" if r["status"] in ("completed", "reused") else r["status"]
        lines.append(f"| [`{r['file']}`]({r['link']}) | {score} | {eng} |")
    return "\n".join(lines) + "\n"


def main():
    out_json, out_md, files = sys.argv[1], sys.argv[2], sys.argv[3:]
    wait_for_quota(4 * len(files) + 6)
    results = scan(files)
    with open(out_json, "w") as f:
        json.dump(results, f, indent=1)
    md = markdown(results, os.environ.get("VT_TITLE", "VirusTotal"))
    with open(out_md, "w") as f:
        f.write(md)
    print(md, flush=True)


if __name__ == "__main__":
    main()
