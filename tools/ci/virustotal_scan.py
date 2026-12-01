#!/usr/bin/env python3
"""Uploads a file to VirusTotal (API v3), waits for the scan, and writes the result.

    virustotal_scan.py FILE REPORT.json SUMMARY.md

The key comes from $VT_API_KEY (the repo secret). Times are shown in $VT_TZ (default America/New_York)
with UTC beside them. A file VirusTotal already scanned in the last
$VT_REUSE_HOURS hours (default 24) is not uploaded again. Files over 32 MB go through an upload URL
(up to 650 MB). The public API allows 4 requests a minute; requests here are at least 15.5 s apart
and a 429 answer is retried. SUMMARY.md is a Markdown block for $GITHUB_STEP_SUMMARY: score, the
engines that flagged the file, and the link. Exit code 0 even when engines flag the file (the
summary says so); non-zero only when no result could be had.

Adapted from the vtscan tool (The412Banner); no key is stored in this file.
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
POLL = 30
MAX_WAIT = 45 * 60
_last = [0.0]


def key():
    k = os.environ.get("VT_API_KEY", "").strip()
    if not k:
        sys.exit("VT_API_KEY is not set")
    return k


def call(method, url, form_file=None, timeout=1800):
    """curl with the key passed on stdin (never on the command line); returns parsed JSON."""
    for attempt in range(8):
        wait = _last[0] + MIN_GAP - time.time()
        if wait > 0:
            time.sleep(wait)
        _last[0] = time.time()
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


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    path, report_path, summary_path = sys.argv[1:4]
    size = os.path.getsize(path)
    sha = sha256(path)
    name = os.path.basename(path)
    print(f"{name}: {size / 1e6:.0f} MB, sha256 {sha}", flush=True)
    reuse = float(os.environ.get("VT_REUSE_HOURS", "24")) * 3600

    info = call("GET", f"{API}/files/{sha}")
    last = (info or {}).get("data", {}).get("attributes", {}).get("last_analysis_date", 0)
    if info and time.time() - last < reuse:
        print("VirusTotal scanned this exact file recently; using that result", flush=True)
    else:
        if size > 650 * 1024 * 1024:
            sys.exit("file is over VirusTotal's 650 MB limit")
        if info:
            print("known file, scan is old: asking for a rescan", flush=True)
            aid = call("POST", f"{API}/files/{sha}/analyse")["data"]["id"]
        else:
            url = f"{API}/files"
            if size > 32 * 1024 * 1024:
                url = call("GET", f"{API}/files/upload_url")["data"]
            t0 = time.time()
            aid = call("POST", url, form_file=path)["data"]["id"]
            print(f"uploaded in {time.time() - t0:.0f} s", flush=True)
        started = time.time()
        while True:
            a = call("GET", f"{API}/analyses/{aid}")
            status = a["data"]["attributes"]["status"]
            print(f"  {time.time() - started:4.0f} s  {status}", flush=True)
            if status == "completed":
                break
            if time.time() - started > MAX_WAIT:
                sys.exit("scan did not finish in time")
            time.sleep(POLL)
        info = call("GET", f"{API}/files/{sha}")

    attr = info["data"]["attributes"]
    stats = attr.get("last_analysis_stats", {})
    results = attr.get("last_analysis_results", {})
    flagged = {e: r.get("result") for e, r in sorted(results.items()) if r.get("category") in ("malicious", "suspicious")}
    answered = stats.get("malicious", 0) + stats.get("suspicious", 0) + stats.get("undetected", 0) + stats.get("harmless", 0)
    not_counted = {k: v for k, v in stats.items() if k not in ("malicious", "suspicious", "undetected", "harmless") and v}
    link = f"https://www.virustotal.com/gui/file/{sha}"
    ts = attr.get("last_analysis_date", 0)
    tz = ZoneInfo(os.environ.get("VT_TZ", "America/New_York"))  # the maintainer's time zone
    when = datetime.fromtimestamp(ts, tz).strftime("%Y-%m-%d %H:%M %Z") + time.strftime(" (%H:%M UTC)", time.gmtime(ts))
    label = attr.get("popular_threat_classification", {}).get("suggested_threat_label")

    report = {"file": name, "sha256": sha, "size": size, "scan_date": when, "flagged_count": len(flagged),
              "answered": answered, "flagged": flagged, "not_counted": not_counted, "threat_label": label,
              "link": link}
    with open(report_path, "w") as f:
        json.dump(report, f, indent=1)

    lines = [f"### VirusTotal: {len(flagged)} / {answered} engines flagged `{name}`", "",
             f"Scanned {when} · sha256 `{sha}` · [open on VirusTotal]({link})", ""]
    if flagged:
        lines += ["| Engine | Result |", "|---|---|"] + [f"| {e} | {r} |" for e, r in flagged.items()] + [""]
    if not_counted:
        lines.append("Not counted (no answer): " + ", ".join(f"{k} {v}" for k, v in not_counted.items()))
    if label:
        lines.append(f"Label: `{label}`")
    with open(summary_path, "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines), flush=True)


if __name__ == "__main__":
    main()
