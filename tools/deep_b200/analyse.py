#!/usr/bin/env python3
# DEEP-1 analysis of one run folder (trace.txt, foxsdr.log, run.json) or, with --table, of every run under a root.
# Usage:  analyse.py <run folder>          prints the run's block and writes result.json beside the trace
#         analyse.py --table <runs root>   prints one line per run and the per-experiment verdicts
import json
import os
import statistics
import sys

OVF = -4          # SOAPY_SDR_OVERFLOW
LOCKFAIL = -100   # the read never reached the driver (device lock)


def parse_trace(path):
    cfg, sums, dumps = {}, [], []
    cur = None
    if not os.path.isfile(path):
        return cfg, sums, dumps
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            p = line.split()
            if not p:
                continue
            if p[0] == "C":
                for kv in p[1:]:
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        cfg[k] = v.strip("'")
            elif p[0] in ("S", "F"):
                d = {"tag": p[0]}
                for kv in p[1:]:
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        try:
                            d[k] = float(v) if "." in v else int(v)
                        except ValueError:
                            d[k] = v
                sums.append(d)
            elif p[0] == "D":
                cur = {"recs": []}
                for kv in p[1:]:
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        cur[k] = v if k == "kind" else int(v)
            elif p[0] == "R" and cur is not None and len(p) >= 9:
                seq, start, lock, stream, ret, attempt, backoff, stall = (int(x) for x in p[1:9])
                cur["recs"].append({"seq": seq, "start": start, "lock": lock, "stream": stream, "ret": ret, "attempt": attempt, "backoff": backoff, "stall": stall})
            elif p[0] == "E" and cur is not None:
                dumps.append(cur)
                cur = None
    return cfg, sums, dumps


def event_index(d):
    """Index of the event's overflow in a kind A dump: the first overflow that follows a long run of reads with samples."""
    recs = d["recs"]
    want = d.get("atSeq", 0) - 25   # the probe takes the dump 24 reads after the event's overflow
    for i, r in enumerate(recs):
        if r["seq"] == want and r["ret"] == OVF:
            return i
    run = 0
    for i, r in enumerate(recs):
        if r["ret"] > 0:
            run += 1
        elif r["ret"] == OVF:
            if run >= 50:
                return i
            run = 0
    for i, r in enumerate(recs):
        if r["seq"] == want and r["ret"] == OVF:
            return i
    for i, r in enumerate(recs):
        if r["ret"] == OVF:
            return i
    return None


def classify(d, chunk_us):
    """What the reader did in the 12 reads before the event's overflow."""
    recs = d["recs"]
    i = event_index(d)
    if i is None:
        return "NO-OVERFLOW-IN-DUMP", None, []
    lo = max(1, i - 12)
    rows = []
    max_lock = max_gap = max_stream = 0
    stalled = 0
    for k in range(lo, i + 1):
        a, b = recs[k - 1], recs[k]
        gap = b["start"] - (a["start"] + a["lock"] + a["stream"] + a["backoff"])   # time between two reads that was not read, lock or back-off
        rows.append((b["seq"], b["start"], gap, b["lock"], b["stream"], b["ret"], b["attempt"], b["backoff"], b["stall"]))
        if k < i:
            max_stream = max(max_stream, b["stream"])
        max_lock = max(max_lock, b["lock"])
        max_gap = max(max_gap, gap - b["stall"])
        stalled = max(stalled, b["stall"])
    if stalled > 0:
        cls = "INJECTED-PAUSE"
    elif max_lock >= 5000:
        cls = "LOCK-WAIT"          # a control call held the driver while the reader waited
    elif max_gap >= 5000:
        cls = "READER-LATE"        # late outside the read: scheduling, or the ring write
    elif max_stream >= chunk_us + 5000:
        cls = "SLOW-READ"          # on time, but the driver took long to give the samples: the bus or the driver's own thread
    else:
        cls = "ON-TIME"            # every read on time and of normal length: the overflow came from below us
    detail = {"maxLockUs": max_lock, "maxGapUs": max_gap, "maxStreamUs": max_stream, "stallUs": stalled}
    for k in range(i + 1, min(len(recs), i + 7)):
        a, b = recs[k - 1], recs[k]
        gap = b["start"] - (a["start"] + a["lock"] + a["stream"] + a["backoff"])
        rows.append((b["seq"], b["start"], gap, b["lock"], b["stream"], b["ret"], b["attempt"], b["backoff"], b["stall"]))
    return cls, detail, rows


def cycle(d):
    """The state's cycle from a dump: period between overflow answers, samples between them, the back-off slept, the length of the sample read."""
    recs = d["recs"]
    idx = [i for i, r in enumerate(recs) if r["ret"] == OVF]
    if len(idx) < 6:
        return None
    idx = idx[-min(len(idx), 60):]
    periods, samples, backoffs, sread = [], [], [], []
    for a, b in zip(idx, idx[1:]):
        periods.append(recs[b]["start"] - recs[a]["start"])
        samples.append(sum(r["ret"] for r in recs[a + 1:b] if r["ret"] > 0))
        backoffs.append(recs[a]["backoff"])
        with_s = [r["stream"] for r in recs[a + 1:b] if r["ret"] > 0]
        if with_s:
            sread.append(with_s[-1])
    return {"cycles": len(periods), "periodUs": statistics.median(periods), "samplesPerCycle": statistics.median(samples),
            "backoffUs": statistics.median(backoffs), "sampleReadUs": statistics.median(sread) if sread else 0}


def analyse(folder):
    meta = {}
    mp = os.path.join(folder, "run.json")
    if os.path.isfile(mp):
        with open(mp, encoding="utf-8-sig") as f:
            meta = json.load(f)
    rate = float(meta.get("rateHz", 8.0e6))
    chunk_us = 10000
    cfg, sums, dumps = parse_trace(os.path.join(folder, "trace.txt"))
    out = []
    res = {"id": meta.get("id", "?"), "run": meta.get("run", 0), "vehicle": meta.get("vehicle", "?"), "expect": meta.get("expect", ""), "rateHz": rate,
           "state": "NO-TRACE", "seconds": 0.0, "samplesPct": 0.0, "overflows": 0, "events": 0, "classes": [], "cycle": None}
    out.append("--- %s run %s (%s, %.0f S/s, plugins %s): %s" % (res["id"], res["run"], res["vehicle"], rate, meta.get("plugins", "?"), meta.get("what", "")))
    out.append("    switches: " + " ".join("%s=%s" % (k, cfg[k]) for k in ("stallAtS", "stallMs", "retry", "hires", "uhdArgs", "wire", "fake", "fakeDepth") if k in cfg))
    timed = [s for s in sums if isinstance(s.get("t"), float) and s["t"] >= 0.0]
    if timed:
        last = timed[-1]
        t = last["t"]
        res["seconds"] = t
        res["overflows"] = last.get("ovf", 0)
        res["events"] = last.get("events", 0)
        res["samplesPct"] = 100.0 * last.get("samp", 0) / (rate * t) if t > 0 else 0.0
        back10 = [s for s in timed if s["t"] <= t - 10.0]
        ovf10 = last.get("ovf", 0) - (back10[-1].get("ovf", 0) if back10 else 0)
        sleeps = [s.get("sleep1msUs", 0) for s in timed]
        if last.get("samp", 0) == 0:
            res["state"] = "NO-SAMPLES"
        elif ovf10 > 100:
            res["state"] = "LOCKED"          # the overflow state at the end of the run (it gives about 32 a second)
        elif last.get("ovf", 0) == 0:
            res["state"] = "CLEAN"
        else:
            res["state"] = "RECOVERED"       # overflows happened and the stream was carrying on at the end
        res["ovfLast10s"] = ovf10
        out.append("    stream %.1f s, reads %d (with samples %d), samples %d = %.1f %% of the rate, overflows %d (last 10 s: %d), events %d, retries %d, lock time-outs %d, pauses injected %d"
                   % (t, last.get("reads", 0), last.get("with", 0), last.get("samp", 0), res["samplesPct"], last.get("ovf", 0), ovf10, last.get("events", 0),
                      last.get("retries", 0), last.get("lockfail", 0), last.get("stalls", 0)))
        out.append("    back-offs %d, mean slept %d us; this process's own 1 ms sleep measured every 2 s: median %d us (min %d, max %d); longest gap between read starts in a 2 s window: %d us; dumps dropped %d"
                   % (last.get("backoffs", 0), last.get("backoffAvgUs", 0), statistics.median(sleeps), min(sleeps), max(sleeps), max(s.get("maxGapUs", 0) for s in timed),
                      last.get("dumpsDropped", 0)))
        # when the first overflow came: the first summary line that shows one
        first_ovf = next((s["t"] for s in timed if s.get("ovf", 0) > 0), None)
        if first_ovf is not None:
            out.append("    first overflow seen in the summary line at t=%.1f s (2 s steps)" % first_ovf)
    else:
        out.append("    NO TRACE SUMMARY: the reader never read (the radio did not open, or the run died); see runner.log")
    for d in dumps:
        if d.get("kind") == "A":
            cls, detail, rows = classify(d, chunk_us)
            res["classes"].append(cls)
            i = event_index(d)
            when = (d["recs"][i]["start"] - d.get("firstUs", 0)) / 1.0e6 if i is not None else -1.0
            out.append("    event %d at %.2f s: %s %s" % (d.get("event", 0), when, cls, json.dumps(detail) if detail else ""))
            if d.get("event", 0) <= 3:
                out.append("      seq      startUs   gapUs  lockUs streamUs     ret try backoffUs stallUs")
                for r in rows:
                    out.append("      %-6d %10d %7d %7d %8d %7d %3d %9d %7d" % r)
        elif d.get("kind") == "B":
            c = cycle(d)
            if c:
                res["cycle"] = c
                out.append("    the state 2 s after event %d: %d cycles, period %.0f us, %.0f samples a cycle, back-off slept %.0f us, the read with samples took %.0f us"
                           % (d.get("event", 0), c["cycles"], c["periodUs"], c["samplesPerCycle"], c["backoffUs"], c["sampleReadUs"]))
    log = os.path.join(folder, "foxsdr.log")
    if os.path.isfile(log):
        shed = 0
        with open(log, encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.rstrip()
                if "iq-shed" in line:
                    shed += 1
                    continue
                if any(k in line for k in ("stream health", "starved", "underrun", "source thread priority", "audio: output opened", "engine pass: waits")):
                    out.append("    log: " + line[:260])
        if shed:
            out.append("    log: %d iq-shed lines" % shed)
    else:
        out.append("    no foxsdr.log was found for this run")
    exp = res["expect"]
    if exp:
        res["match"] = "AS PREDICTED" if res["state"] == exp else "NOT AS PREDICTED"
        out.append("    predicted %s, seen %s: %s" % (exp, res["state"], res["match"]))
    else:
        res["match"] = ""
        out.append("    no prediction (a counting run): state at the end %s" % res["state"])
    with open(os.path.join(folder, "result.json"), "w", encoding="utf-8") as f:
        json.dump(res, f)
    return "\n".join(out)


def table(root):
    rows = []
    for name in sorted(os.listdir(root)):
        rp = os.path.join(root, name, "result.json")
        if os.path.isfile(rp):
            with open(rp, encoding="utf-8") as f:
                rows.append(json.load(f))
    out = ["", "=== TABLE (%d runs) ===" % len(rows),
           "%-8s %3s %-8s %7s %7s %6s %6s %-10s %-10s %-16s %s" % ("exp", "run", "vehicle", "sec", "samp%", "ovf", "events", "state", "predicted", "verdict", "event classes")]
    by = {}
    for r in rows:
        cls = {}
        for c in r.get("classes", []):
            cls[c] = cls.get(c, 0) + 1
        out.append("%-8s %3s %-8s %7.1f %7.1f %6d %6d %-10s %-10s %-16s %s" % (r["id"], r["run"], r["vehicle"], r["seconds"], r["samplesPct"], r["overflows"], r["events"], r["state"],
                                                                               r.get("expect", ""), r.get("match", ""), " ".join("%s:%d" % kv for kv in sorted(cls.items()))))
        b = by.setdefault(r["id"], {"runs": 0, "match": 0, "expect": r.get("expect", ""), "sec": 0.0, "events": 0, "cls": {}})
        b["runs"] += 1
        b["match"] += 1 if r.get("match") == "AS PREDICTED" else 0
        b["sec"] += r["seconds"]
        b["events"] += r["events"]
        for c, n in cls.items():
            b["cls"][c] = b["cls"].get(c, 0) + n
    out.append("")
    out.append("=== PER EXPERIMENT ===")
    for k in sorted(by):
        b = by[k]
        if b["expect"]:
            out.append("%-8s predicted %-10s: %d of %d runs as predicted" % (k, b["expect"], b["match"], b["runs"]))
        else:
            rate = b["events"] / (b["sec"] / 60.0) if b["sec"] > 0 else 0.0
            out.append("%-8s counting: %d events in %.0f s of stream = %.2f a minute; classes %s" % (k, b["events"], b["sec"], rate,
                                                                                                    " ".join("%s:%d" % kv for kv in sorted(b["cls"].items())) or "none"))
    return "\n".join(out)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--table":
        print(table(sys.argv[2]))
    elif len(sys.argv) == 2:
        print(analyse(sys.argv[1]))
    else:
        print("usage: analyse.py <run folder> | --table <runs root>")
        sys.exit(64)
