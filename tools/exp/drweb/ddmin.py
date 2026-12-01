#!/usr/bin/env python3
"""Experiment (branch exp/vt-source-tests only): continues the Dr.Web classes5.dex search on GitHub.

    ddmin.py SMALI_DIR STATE_DIR SMALI_JAR

Dr.Web flags classes5.dex ("modification of Android.Locker.1503.origin"). The search so far (rounds 1-9,
run from the phone on 12-01) narrowed it to 219 classes in 8 groups (needed-after-r9.json): a dex of
only those classes is still flagged, and taking any one group out clears it. Each round here halves
every needed group that has more than one class, builds a control dex (all groups) plus one dex per
group left out, scans them, and keeps the groups whose removal clears Dr.Web. It stops when every
needed group is one class, when the control is no longer flagged, at $DEADLINE (epoch seconds), or
when the day's VirusTotal quota is used up (see vt_batch.py). State is saved after every round in
STATE_DIR/state.json so a later run continues from it.
"""
import json
import os
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import vt_batch  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = "DrWeb"


def assemble(smali_dir, files, out_dex, smali_jar, work):
    tree = os.path.join(work, "tree")
    shutil.rmtree(tree, ignore_errors=True)
    for rel in files:
        dst = os.path.join(tree, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(os.path.join(smali_dir, rel), dst)
    subprocess.run(["java", "-Xmx2g", "-jar", smali_jar, "a", "--api", "26", "-o", out_dex, tree],
                   check=True, stdout=subprocess.DEVNULL)


def write_summary(state, path):
    lines = ["### Dr.Web classes5.dex search", ""]
    for h in state["history"]:
        lines.append(f"- round {h['round']}: control flagged = {h['control']}; "
                     f"needed: " + ", ".join(f"{g} ({n})" for g, n in h["needed_sizes"].items()))
    lines.append("")
    lines.append(f"Status: {state['status']}")
    if state.get("needed"):
        total = sum(len(v) for v in state["needed"].values())
        lines.append(f"Needed now: {total} classes in {len(state['needed'])} groups")
        if total <= 60:
            lines.append("")
            for g, files in state["needed"].items():
                for f in files:
                    lines.append(f"- `{f[:-6].replace('/', '.')}` ({g})")
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def main():
    smali_dir, state_dir, smali_jar = sys.argv[1:4]
    deadline = float(os.environ.get("DEADLINE", time.time() + 5 * 3600))
    os.makedirs(state_dir, exist_ok=True)
    sp = os.path.join(state_dir, "state.json")
    if os.path.exists(sp):
        state = json.load(open(sp))
        print(f"continuing at round {state['round']}", flush=True)
    else:
        needed = json.load(open(os.path.join(HERE, "needed-after-r9.json")))
        missing = [f for v in needed.values() for f in v if not os.path.exists(os.path.join(smali_dir, f))]
        if missing:
            print(f"{len(missing)} classes from round 9 are not in this dex: {missing[:10]}", flush=True)
        needed = {g: [f for f in v if f not in missing] for g, v in needed.items()}
        state = {"round": 10, "needed": needed, "history": [], "status": "running", "missing": missing}
    work = os.path.join(state_dir, "work")
    os.makedirs(work, exist_ok=True)

    while True:
        needed = state["needed"]
        if all(len(f) == 1 for f in needed.values()):
            state["status"] = "done: every needed group is one class"
            break
        groups = {}
        for g, files in needed.items():
            if len(files) == 1:
                groups[g] = files
            else:
                m = len(files) // 2
                groups[g + "a"], groups[g + "b"] = files[:m], files[m:]
        n = state["round"]
        variants = {"control": list(groups)}
        for g in groups:
            variants["no-" + g] = [k for k in groups if k != g]
        # one upload + about two polls per variant; stop cleanly when the time or the quota is not there
        if time.time() + 25 * 60 > deadline:
            state["status"] = f"paused before round {n}: out of time"
            break
        os.environ["VT_QUOTA_WAIT_MIN"] = str(max(0, (deadline - time.time()) / 60 - 25))
        try:
            vt_batch.wait_for_quota(3 * len(variants) + 6)
        except SystemExit:
            state["status"] = f"paused before round {n}: VirusTotal quota"
            break
        dex_dir = os.path.join(work, f"r{n}")
        shutil.rmtree(dex_dir, ignore_errors=True)
        os.makedirs(dex_dir)
        paths = []
        for v, keep in variants.items():
            out = os.path.join(dex_dir, f"r{n}-{v}.dex")
            assemble(smali_dir, [f for g in keep for f in groups[g]], out, smali_jar, work)
            paths.append(out)
        print(f"round {n}: {len(variants)} variants, groups " +
              ", ".join(f"{g}({len(f)})" for g, f in groups.items()), flush=True)
        os.environ["VT_LOOKUP"] = "0"
        results = dict(zip(variants, vt_batch.scan(paths)))
        flagged = {v: ENGINE in r["flagged"] for v, r in results.items()}
        answered = {v: r["status"] for v, r in results.items()}
        print(f"round {n}: " + ", ".join(f"{v}={flagged[v]}" for v in variants), flush=True)
        others = sorted({e for r in results.values() for e in r["flagged"] if e != ENGINE})
        h = {"round": n, "control": flagged["control"], "flagged": flagged, "status": answered,
             "other_engines": others, "groups": {g: len(f) for g, f in groups.items()}}
        if not flagged["control"]:
            h["needed_sizes"] = {}
            state["history"].append(h)
            state["status"] = f"stopped at round {n}: the control dex is no longer flagged"
            break
        if any(s not in ("completed", "reused") for s in answered.values()):
            h["needed_sizes"] = {}
            state["history"].append(h)
            state["status"] = f"paused at round {n}: some scans did not finish; rerun"
            break
        new = {g: groups[g] for g in groups if not flagged["no-" + g]}
        if not new:
            h["needed_sizes"] = {}
            state["history"].append(h)
            state["status"] = (f"stopped at round {n}: taking out any one half still leaves it flagged "
                               "(the match is spread out; 'needed' is the last set that narrowed)")
            break
        state["needed"] = new
        h["needed_sizes"] = {g: len(f) for g, f in state["needed"].items()}
        state["history"].append(h)
        state["round"] = n + 1
        json.dump(state, open(sp, "w"), indent=1)
        write_summary(state, os.path.join(state_dir, "summary.md"))
    json.dump(state, open(sp, "w"), indent=1)
    write_summary(state, os.path.join(state_dir, "summary.md"))
    print(state["status"], flush=True)


if __name__ == "__main__":
    main()
