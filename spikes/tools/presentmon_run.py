# SPDX-License-Identifier: MIT
"""Run a spike under PresentMon and summarise how its frames reached the screen.

    python spikes/tools/presentmon_run.py [--phases N] [--skip S] -- <spike.exe> [args...]

PresentMon (2.x, v1 metrics) records every process; the rows of the spike's
process id are kept. Printed: presentation mode (Hardware: Independent Flip
vs Composed), sync interval and tearing (interval 0 with tearing allowed is
G-SYNC running for a spike that presents with interval 0), present-to-screen
latency (msUntilDisplayed) and the on-screen intervals. --phases N splits
the run into N equal parts after the first present (the VSR off/on/off
phases of spike_interop). --skip drops the first S seconds (start-up).
The CSV stays in %TEMP%\\glasir_spike_pm.
"""
import argparse
import csv
import os
import statistics
import subprocess
import sys
import time
import ctypes

PRESENTMON = r"C:\Users\Abhinav\Documents\dlss5\mpv_video\MPV-SW-Capture\tools\presentmon\PresentMon-2.6.0-x64.exe"


def summarise(rows, label):
    if not rows:
        print(f"{label}: no presents recorded")
        return
    modes, sync, tear = {}, {}, {}
    for r in rows:
        modes[r["PresentMode"]] = modes.get(r["PresentMode"], 0) + 1
        sync[r["SyncInterval"]] = sync.get(r["SyncInterval"], 0) + 1
        tear[r["AllowsTearing"]] = tear.get(r["AllowsTearing"], 0) + 1
    shown = [r for r in rows if r["Dropped"] == "0"]
    until = [float(r["msUntilDisplayed"]) for r in shown if float(r["msUntilDisplayed"]) > 0]
    between = [float(r["msBetweenDisplayChange"]) for r in shown if float(r["msBetweenDisplayChange"]) > 0]

    def q(v, p):
        return sorted(v)[min(len(v) - 1, int(p * len(v)))] if v else float("nan")

    print(f"{label}: {len(rows)} presents, {len(rows) - len(shown)} dropped")
    print("  present mode:   " + ", ".join(f"{k} x{v}" for k, v in sorted(modes.items(), key=lambda kv: -kv[1])))
    print("  sync interval:  " + ", ".join(f"{k} x{v}" for k, v in sync.items())
          + ";  tearing allowed: " + ", ".join(f"{k} x{v}" for k, v in tear.items()))
    if until:
        print(f"  present -> screen (msUntilDisplayed): median {statistics.median(until):.2f} ms, "
              f"p10 {q(until, 0.1):.2f}, p90 {q(until, 0.9):.2f}")
    if between:
        print(f"  on-screen interval (msBetweenDisplayChange): median {statistics.median(between):.2f} ms, "
              f"stdev {statistics.pstdev(between):.2f}, p10 {q(between, 0.1):.2f}, p90 {q(between, 0.9):.2f}")


def idle_seconds():
    class LII(ctypes.Structure):
        _fields_ = [("cbSize", ctypes.c_uint), ("dwTime", ctypes.c_uint)]
    li = LII(ctypes.sizeof(LII), 0)
    ctypes.windll.user32.GetLastInputInfo(ctypes.byref(li))
    return (ctypes.windll.kernel32.GetTickCount() - li.dwTime) / 1000.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--phases", type=int, default=1)
    ap.add_argument("--skip", type=float, default=1.0)
    ap.add_argument("--seconds", type=float, default=40, help="longest the spike may run")
    ap.add_argument("--wait-idle", type=float, default=20,
                    help="start only after the PC's user has been idle this long (the test takes the screen)")
    ap.add_argument("--max-wait", type=float, default=600)
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd and a.cmd[0] == "--" else a.cmd
    if not cmd:
        ap.error("no spike command")
    waited = time.time()
    while idle_seconds() < a.wait_idle and time.time() - waited < a.max_wait:
        time.sleep(1)
    print(f"user idle {idle_seconds():.0f} s (waited {time.time() - waited:.0f} s)")
    out_dir = os.path.join(os.environ["TEMP"], "glasir_spike_pm")
    os.makedirs(out_dir, exist_ok=True)
    stamp = time.strftime("%H%M%S")
    out_csv = os.path.join(out_dir, f"pm_{stamp}.csv")
    pm = subprocess.Popen([PRESENTMON, "--output_file", out_csv, "--timed", str(int(a.seconds)), "--terminate_after_timed",
                           "--v1_metrics", "--no_console_stats", "--session_name", "GlasirSpike", "--stop_existing_session"],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(2.0)
    cmd[0] = os.path.abspath(cmd[0])
    spike = subprocess.Popen(cmd)
    spike.wait()
    pid = spike.pid
    print(f"spike exited with code {spike.returncode} (pid {pid}); waiting for PresentMon")
    sys.stdout.flush()
    subprocess.run([PRESENTMON, "--session_name", "GlasirSpike", "--terminate_existing_session"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        pm.wait(timeout=15)
    except subprocess.TimeoutExpired:
        pm.kill()
    if not os.path.exists(out_csv):
        print(f"no CSV at {out_csv}")
        return 1
    with open(out_csv, newline="", encoding="utf-8-sig") as f:
        rows = [r for r in csv.DictReader(f) if r.get("ProcessID") == str(pid)]
    print(f"PresentMon CSV: {out_csv}")
    if not rows:
        print("no presents from the spike's process")
        return 1
    t0 = float(rows[0]["TimeInSeconds"])
    t_end = float(rows[-1]["TimeInSeconds"])
    if a.phases <= 1:
        summarise([r for r in rows if float(r["TimeInSeconds"]) - t0 >= a.skip], "whole run")
    else:
        part = (t_end - t0) / a.phases
        for i in range(a.phases):
            lo, hi = t0 + i * part, t0 + (i + 1) * part
            sel = [r for r in rows if lo + (a.skip if i == 0 else 0.3) <= float(r["TimeInSeconds"]) < hi - 0.3]
            summarise(sel, f"phase {i + 1} ({lo - t0:.1f}-{hi - t0:.1f} s)")
    return spike.returncode


if __name__ == "__main__":
    sys.exit(main())
