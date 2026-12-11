#!/usr/bin/env python3
"""Verdict on one test.sh scenario, or on a pair of them. Prints one line and exits 1 on
any failed assertion.

usage: check.py <dir> <name> <checks> [maxlate_ms]
  <dir> holds ref.txt (reference MD5 per frame), out.md5 ("pts md5 time" per shown frame),
  out.log (receiver stderr), rc (receiver exit status, or "timeout"), and optionally
  send.log ("pts send_time" per sent frame), tail (frames allowed missing at the end) and
  marked.pts (frames the turncoat stream booby-trapped). Writes summary.json there.
  <checks>: comma list of
    clean        every frame shown bar the tail, nothing withheld without a reported loss
    loss         the gate reopens: more than half the frames shown
    outage       at least a third shown, and more than 10 missing (else nothing was tested)
    med<N        median sender-to-shown delay under N ms
    med=A..B     median delay between A and B ms
    maxlate      no shown frame more than maxlate + 100 ms behind live
    turncoat     at least half the frames after the first booby-trapped one are shown
usage: check.py --pair <dirA> <dirB> <min_ms>
  median delay of A minus median delay of B must be at least min_ms.
"""
import json
import os
import sys

# Slack on top of -maxlate: the receiver can only estimate "live" from what it receives,
# and one decode plus a busy CI machine sit on top. Judgment call.
MAXLATE_SLACK_MS = 100


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p * len(v)))] if v else None


def pair(a, b, min_ms):
    sa, sb = (json.load(open(os.path.join(d, "summary.json"))) for d in (a, b))
    if sa["median"] is None or sb["median"] is None:
        print(f"FAIL pair: missing delay data")
        return 1
    diff = sa["median"] - sb["median"]
    ok = diff >= min_ms
    print(f"{'pass' if ok else 'FAIL'} {sa['name']} minus {sb['name']}: median delay "
          f"{sa['median']:.1f} - {sb['median']:.1f} = {diff:.1f} ms (need >= {min_ms:.1f})")
    return 0 if ok else 1


def main():
    if sys.argv[1] == "--pair":
        return pair(sys.argv[2], sys.argv[3], float(sys.argv[4]))
    d, name, checks = sys.argv[1], sys.argv[2], [c for c in sys.argv[3].split(",") if c]
    maxlate = float(sys.argv[4]) if len(sys.argv) > 4 else 150
    path = lambda f: os.path.join(d, f)
    read = lambda f: open(path(f)).read() if os.path.exists(path(f)) else ""
    fails, warns = [], []

    ref = read("ref.txt").split()
    good = set(ref)
    if len(good) != len(ref):
        fails.append("reference frames are not unique")
    out = [l.split() for l in read("out.md5").splitlines() if l.strip()]
    out = [l for l in out if len(l) >= 2]
    bad = sum(l[1] not in good for l in out)
    shown = len({l[1] for l in out if l[1] in good})
    dup = len(out) - bad - shown
    pts = [int(l[0]) for l in out]
    send = {}
    for l in read("send.log").splitlines():
        p, t = l.split()
        send[int(p)] = int(t)
    spts = sorted(send)
    interval = pct([b - a for a, b in zip(spts, spts[1:])], 0.5) or pct([b - a for a, b in zip(pts, pts[1:])], 0.5) or 1800
    interval /= 90
    gap = max((b - a for a, b in zip(pts, pts[1:])), default=0) / 90
    delays = [(int(l[2]) - send[int(l[0])]) / 1000 for l in out if len(l) >= 3 and int(l[0]) in send]
    med, p95, mx = pct(delays, 0.5), pct(delays, 0.95), max(delays, default=None)

    log = read("out.log")
    final = [l for l in log.splitlines() if "camera disconnected:" in l]
    counters = {}
    if final:
        for part in final[-1].split(":", 1)[1].split(","):
            w = part.split()
            if len(w) >= 2 and w[0].isdigit():
                counters[w[-1]] = int(w[0])
    losses, withheld = counters.get("losses", 0), counters.get("withheld", 0)
    rc = read("rc").strip()
    tail = int(read("tail") or 3)
    total = len(ref)

    if rc == "timeout":
        fails.append("RECEIVER HUNG: killed by the watchdog")
    elif rc != "0":
        fails.append(f"receiver exit status {rc}")
    if not final:
        fails.append("no final 'camera disconnected' line")
    if bad:
        fails.append("DAMAGED FRAMES WERE SHOWN")
    if dup:
        warns.append(f"{dup} frames shown twice")
    for c in checks:
        if c == "clean":
            if losses:
                # A busy machine can make SRT itself lose a packet on a clean link.
                # Withholding is then correct; only demand that the gate reopened.
                warns.append(f"{losses} losses on a clean link")
                if shown <= total // 2:
                    fails.append("the gate stayed shut")
            else:
                if shown < total - tail:
                    fails.append(f"frames went missing with no loss reported ({total - shown} missing, {tail} allowed)")
                if withheld:
                    fails.append(f"{withheld} frames withheld with no loss reported")
                if gap > 1.6 * interval:
                    fails.append(f"gap of {gap:.0f} ms on a clean link")
        elif c == "loss":
            if shown <= total // 2:
                fails.append("the gate stayed shut (half or fewer frames shown)")
        elif c == "outage":
            if shown < total // 3:
                fails.append("the gate stayed shut (under a third of frames shown)")
            if shown > total - 10:
                fails.append("no loss was simulated, so this run proves nothing")
        elif c.startswith("med<"):
            if med is None or med >= float(c[4:]):
                fails.append(f"median delay {med} ms, must be under {c[4:]}")
        elif c.startswith("med="):
            lo, hi = map(float, c[4:].split(".."))
            if med is None or not lo <= med <= hi:
                fails.append(f"median delay {med} ms, must be {lo:.0f} to {hi:.0f}")
        elif c == "maxlate":
            if mx is None or mx > maxlate + MAXLATE_SLACK_MS:
                fails.append(f"a frame was shown {mx} ms behind live (limit {maxlate:.0f} + {MAXLATE_SLACK_MS})")
        elif c == "turncoat":
            marked = [int(x) for x in read("marked.pts").split()]
            if not marked or not spts:
                fails.append("turncoat check needs marked.pts and send.log")
            else:
                after = sum(p > marked[0] for p in spts)
                shown_after = len({l[1] for l in out if int(l[0]) > marked[0] and l[1] in good})
                if shown_after < after // 2:
                    fails.append(f"only {shown_after} of {after} frames shown after the first booby trap")
        else:
            fails.append(f"unknown check {c}")

    fmt = lambda v: "-" if v is None else f"{v:.0f}"
    cnt = " ".join(f"{k} {v}" for k, v in counters.items())
    verdict = "FAIL" if fails else "pass"
    print(f"{verdict} {name:22} {shown:4}/{total} shown, {bad} damaged, gap {gap:5.0f} ms, "
          f"delay {fmt(med)}/{fmt(p95)}/{fmt(mx)} ms | {cnt}"
          + "".join(f"\n       ! {f}" for f in fails) + "".join(f"\n       ~ {w}" for w in warns))
    json.dump({"name": name, "shown": shown, "total": total, "damaged": bad, "median": med, "p95": p95,
               "max": mx, "counters": counters, "pass": not fails}, open(path("summary.json"), "w"))
    return 1 if fails else 0


sys.exit(main())
