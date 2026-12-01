#!/usr/bin/env python3
"""Puts a VirusTotal result (from virustotal_scan.py's REPORT.json) where people see it.

    virustotal_publish.py status REPORT.json SHA [LABEL]   commit status "VirusTotal" on SHA, linking the report
    virustotal_publish.py release-note REPORT.json TAG     a VirusTotal line on the release page of TAG

Uses the gh CLI ($GH_TOKEN). The release line sits between <!-- virustotal:start/end --> markers, so a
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
    return (f"**VirusTotal** ({label}, scanned {report['scan_date']}): {report['flagged_count']} / "
            f"{report['answered']} engines flagged ({engines(report)}) · [full report]({report['link']})")


def with_block(body, line):
    """body with the VirusTotal block replaced, or appended when there is none."""
    block = f"{START}\n{line}\n{END}"
    if START in body and END in body:
        head, rest = body.split(START, 1)
        return head + block + rest.split(END, 1)[1]
    return body.rstrip("\n") + "\n\n" + block + "\n"


def main():
    cmd, report_path, target = sys.argv[1:4]
    report = json.load(open(report_path))
    repo = os.environ["GITHUB_REPOSITORY"]
    if cmd == "status":
        label = sys.argv[4] if len(sys.argv) > 4 else "standard APK"
        desc = f"{report['flagged_count']}/{report['answered']} engines flagged: {engines(report)}"
        gh("api", "-X", "POST", f"repos/{repo}/statuses/{target}", "-f", "state=success",
           "-f", f"context=VirusTotal ({label})", "-f", f"description={desc[:139]}", "-f", f"target_url={report['link']}")
        print(f"status on {target[:12]}: {desc}")
    elif cmd == "release-note":
        body = json.loads(gh("release", "view", target, "-R", repo, "--json", "body"))["body"]
        new = with_block(body, release_line(report, "standard APK"))
        gh("release", "edit", target, "-R", repo, "--notes-file", "-", stdin=new)
        print(f"release {target}: VirusTotal line set")
    else:
        sys.exit(f"unknown command {cmd}")


if __name__ == "__main__":
    main()
