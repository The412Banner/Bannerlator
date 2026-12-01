#!/usr/bin/env python3
"""Drives winhandler.exe under Wine the way the app does (WinHandler.java) and checks its answers.

    winhandler_ab.py <wine> <winhandler.exe> <report.json>

Plays the app's side of the UDP protocol on 127.0.0.1:7947 (winhandler listens on 7946): waits for
INIT, lists processes, sets an affinity by name, moves the mouse with cursor feedback, runs and kills
programs, sends a key, brings a window to the front, and checks that winhandler exits by itself about
2 s after the programs it started are gone. The started program writes its arguments to a file, so the
argument joining is checked too. The report (JSON) holds what was seen, so two builds can be compared
(.github/workflows/winhandler.yml runs it for the old prebuilt binary and the source build).
"""
import json
import os
import socket
import struct
import subprocess
import sys
import time

WINE, EXE, REPORT = sys.argv[1], sys.argv[2], sys.argv[3]
CLIENT = ("127.0.0.1", 7947)
SERVER = ("127.0.0.1", 7946)
RC_EXIT, RC_INIT, RC_EXEC, RC_KILL, RC_LIST, RC_GET_PROCESS, RC_AFFINITY = 0, 1, 2, 3, 4, 5, 6
RC_MOUSE, RC_KEY, RC_FRONT, RC_CURSOR = 7, 11, 12, 13

report = {"exe": os.path.basename(EXE), "checks": {}, "failed": []}


def check(name, ok, detail=None):
    report["checks"][name] = {"ok": bool(ok), "detail": detail}
    print(("PASS " if ok else "FAIL ") + name + ("" if detail is None else f"  {detail}"), flush=True)
    if not ok:
        report["failed"].append(name)


def packet(*parts):
    data = b"".join(parts)
    assert len(data) <= 64, len(data)
    return data.ljust(64, b"\0")


sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
sock.bind(CLIENT)


def recv(timeout):
    sock.settimeout(timeout)
    try:
        data, addr = sock.recvfrom(4096)
        return data, addr
    except socket.timeout:
        return None, None


def send(data):
    sock.sendto(data, SERVER)


def drain():
    while recv(0.2)[0] is not None:
        pass


def list_processes():
    drain()
    send(packet(bytes([RC_LIST])))
    procs, count, sizes, headers = {}, None, set(), set()
    deadline = time.time() + 10
    while time.time() < deadline:
        data, _ = recv(2)
        if data is None:
            break
        if data[0] != RC_GET_PROCESS:
            continue
        sizes.add(len(data))
        headers.add(struct.unpack_from("<i", data, 1)[0])
        n, idx, pid = struct.unpack_from("<hhi", data, 5)
        mem, aff, wow = struct.unpack_from("<qiB", data, 13)
        name = data[26:58].split(b"\0", 1)[0].decode("latin-1")
        procs[idx] = {"pid": pid, "name": name, "memory": mem, "affinity": aff, "wow64": wow}
        count = n
        if len(procs) == n:
            break
    return count, [procs[i] for i in sorted(procs)], sizes, headers


def names(procs):
    return sorted(p["name"].lower() for p in procs)


env = dict(os.environ, WINEDEBUG="-all")
prefix_c = os.path.join(env.get("WINEPREFIX", os.path.expanduser("~/.wine")), "drive_c")
args_file = os.path.join(prefix_c, "wh-args.txt")
if os.path.exists(args_file):
    os.remove(args_file)

# The game stand-in: cmd writes its arguments (joined by winhandler) to a file, then notepad keeps
# the session busy. Quotes are not passed on by winhandler, so the redirection lands in cmd.
start = time.time()
proc = subprocess.Popen([WINE, EXE, "/affinity", "3", "/dir", "C:\\", "cmd.exe", "/c",
                         "echo", "one", "two", ">C:\\wh-args.txt", "&&", "notepad.exe"], env=env)

data, addr = recv(60)
check("init", data is not None and data[0] == RC_INIT and len(data) == 64,
      {"seconds": round(time.time() - start, 1), "from": addr and addr[1], "size": data and len(data)})

for _ in range(30):
    count, procs, sizes, headers = list_processes()
    if "notepad.exe" in names(procs):
        break
    time.sleep(1)
report["processes_first"] = names(procs)
check("list", count is not None and count == len(procs) and sizes == {64} and headers == {64}
      and "winhandler.exe" in names(procs), {"count": count, "sizes": sorted(sizes), "header": sorted(headers)})
check("child started", "notepad.exe" in names(procs), names(procs))
note = [p for p in procs if p["name"].lower() == "notepad.exe"]
check("child affinity from /affinity 3", bool(note) and all(p["affinity"] == 3 for p in note),
      [p["affinity"] for p in note])

try:
    with open(args_file, "rb") as f:
        args_seen = f.read().decode("latin-1").strip()
except OSError:
    args_seen = None
report["args_file"] = args_seen
check("arguments joined by spaces", args_seen == "one two", args_seen)

# Affinity by name (pid 0): notepad.exe -> mask 1.
name = b"notepad.exe"
send(packet(bytes([RC_AFFINITY]), struct.pack("<iii", 9 + len(name), 0, 1), bytes([len(name)]), name))
time.sleep(1)
count, procs, _, _ = list_processes()
note = [p for p in procs if p["name"].lower() == "notepad.exe"]
check("affinity by name", bool(note) and note[0]["affinity"] == 1, [p["affinity"] for p in note])

# Affinity by pid (the Task Manager's way): notepad -> mask 2.
if note:
    send(packet(bytes([RC_AFFINITY]), struct.pack("<iii", 9, note[0]["pid"], 2), b"\0"))
    time.sleep(1)
    count, procs, _, _ = list_processes()
    note = [p for p in procs if p["name"].lower() == "notepad.exe"]
check("affinity by pid", bool(note) and note[0]["affinity"] == 2, [p["affinity"] for p in note])

# Mouse move with cursor feedback.
drain()
send(packet(bytes([RC_MOUSE]), struct.pack("<ii", 10, 0x0001), struct.pack("<hhh", 7, 5, 0), b"\x01"))
data, _ = recv(5)
cursor = struct.unpack_from("<hh", data, 1) if data and data[0] == RC_CURSOR else None
report["cursor"] = cursor
check("mouse event + cursor feedback", cursor is not None and data is not None and len(data) == 64, cursor)

# Key down/up (shift): must not upset anything.
send(packet(bytes([RC_KEY, 0x10]), struct.pack("<i", 0)))
send(packet(bytes([RC_KEY, 0x10]), struct.pack("<i", 2)))

# Bring to front by name (handle 0) and by a bogus handle: no reply, must keep running.
send(packet(bytes([RC_FRONT]), struct.pack("<i", len(name)), name, struct.pack("<q", 0)))
send(packet(bytes([RC_FRONT]), struct.pack("<i", len(name)), name, struct.pack("<q", 0x123456)))
time.sleep(1)
count, procs, _, _ = list_processes()
check("alive after bring-to-front + keys", count is not None and "winhandler.exe" in names(procs), count)

# Exec a second notepad, then kill one by name, then the other.
file_ = b"notepad.exe"
send(packet(bytes([RC_EXEC]), struct.pack("<iii", len(file_) + 8, len(file_), 0), file_))
n_before = names(procs).count("notepad.exe")
for _ in range(15):
    time.sleep(1)
    count, procs, _, _ = list_processes()
    if names(procs).count("notepad.exe") > n_before:
        break
check("exec", names(procs).count("notepad.exe") == n_before + 1, names(procs).count("notepad.exe"))

send(packet(bytes([RC_KILL]), struct.pack("<i", len(name)), name))
time.sleep(2)
count, procs, _, _ = list_processes()
check("kill one by name", names(procs).count("notepad.exe") == n_before, names(procs).count("notepad.exe"))
report["processes_after_kill"] = names(procs)

for _ in range(names(procs).count("notepad.exe")):
    send(packet(bytes([RC_KILL]), struct.pack("<i", len(name)), name))
    time.sleep(1)

# Lifetime: winhandler leaves by itself once nothing newer than it runs (wine's own services may
# keep it; both builds are compared on this).
t0 = time.time()
try:
    proc.wait(timeout=20)
    report["self_exit_seconds"] = round(time.time() - t0, 1)
except subprocess.TimeoutExpired:
    report["self_exit_seconds"] = None
    send(packet(bytes([RC_EXIT])))
    try:
        proc.wait(timeout=10)
        check("exit request", True)
    except subprocess.TimeoutExpired:
        proc.kill()
        check("exit request", False)
print("self exit after", report["self_exit_seconds"], "s", flush=True)

with open(REPORT, "w") as f:
    json.dump(report, f, indent=1)
sys.exit(1 if report["failed"] else 0)
