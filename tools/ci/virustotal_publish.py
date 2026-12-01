#!/usr/bin/env python3
"""Puts a VirusTotal result (from virustotal_scan.py's REPORT.json) where people see it.

    virustotal_publish.py status REPORT.json SHA [LABEL]          commit status "VirusTotal" on SHA, linking the report
    virustotal_publish.py release-note TAG LABEL=REPORT.json...   a VirusTotal block on the release page of TAG,
                                                                  one line per file (a missing REPORT = no result)

Uses the gh CLI ($GH_TOKEN). The release block sits between <!-- virustotal:start/end --> markers, so a
second scan replaces it instead of adding another.
"""
import json
import os
import subprocess
import sys

START, END = "<!-- virustotal:start -->", "<!-- virustotal:end -->"


def gh(*args, stdin=None):
    return subprocess.run(["gh", *args], input=stdin, capture_output=True, text=True, check=True).stdout


def engines(report):
    return ", ".join(report["flagged"]) or "none"


def release_line(report, label):
    if report is None:
        return f"- {label}: no result (see the release workflow's VirusTotal job)"
    return (f"- {label}: {report['flagged_count']} / {report['answered']} engines flagged ({engines(report)}), "
            f"scanned {report['scan_date']} · [full report]({report['link']})")


def release_block(items):
    """items = [(label, report or None)] -> the Markdown shown on the release page."""
    return "\n".join(["**VirusTotal** (each APK of this release, uploaded after publishing):"]
                     + [release_line(r, label) for label, r in items])


def load(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def with_block(body, line):
    """body with the VirusTotal block replaced, or appended when there is none."""
    block = f"{START}\n{line}\n{END}"
    if START in body and END in body:
        head, rest = body.split(START, 1)
        return head + block + rest.split(END, 1)[1]
    return body.rstrip("\n") + "\n\n" + block + "\n"


def main():
    cmd, a, b = sys.argv[1:4]
    repo = os.environ["GITHUB_REPOSITORY"]
    if cmd == "release-note":
        tag = a
        items = []
        for arg in sys.argv[3:]:
            label, _, path = arg.partition("=")
            items.append((label, load(path)))
        body = json.loads(gh("release", "view", tag, "-R", repo, "--json", "body"))["body"]
        new = with_block(body, release_block(items))
        gh("release", "edit", tag, "-R", repo, "--notes-file", "-", stdin=new)
        print(f"release {tag}: VirusTotal block set ({sum(r is not None for _, r in items)}/{len(items)} results)")
        return
    report_path, target = a, b
    report = json.load(open(report_path))
    if cmd == "status":
        label = sys.argv[4] if len(sys.argv) > 4 else "standard APK"
        desc = f"{report['flagged_count']}/{report['answered']} engines flagged: {engines(report)}"
        gh("api", "-X", "POST", f"repos/{repo}/statuses/{target}", "-f", "state=success",
           "-f", f"context=VirusTotal ({label})", "-f", f"description={desc[:139]}", "-f", f"target_url={report['link']}")
        print(f"status on {target[:12]}: {desc}")
    else:
        sys.exit(f"unknown command {cmd}")


if __name__ == "__main__":
    main()
