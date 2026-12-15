#!/usr/bin/env python3
"""rq_export — convert one verified RelayQ run into frontend JSON (relayq.frontend.v1).

HOST-side tool. Reads a QNX console capture, runs rq_verify on the chosen
run, and writes a self-describing JSON document for the browser frontend:

  * every record comes from the AUTHORITATIVE journal dump (RQF1 lines);
    the live console mirror (RQJ1) only sets the record's `mirrored` flag;
  * `origin` distinguishes "live" (mirrored), "dump_only" (in the dump, never
    reached the console: process died between file write and mirror) and
    "recovered" (TRANSITION_RECOVERED re-emitted from the WAL after a restart);
  * 64-bit identifiers and counters are emitted as decimal STRINGS (lossless
    in JavaScript); any other integer outside +/-(2^53-1) aborts the export;
  * the verifier verdict, per-check results and failure reasons are included;
  * only RelayQ framing lines are read: boot banner and other console text
    never enter the output. Host paths and user names are refused.

Usage: rq_export.py CAPTURE --scenario NAME [--out FILE] [--sample-note TEXT]
"""
import argparse
import hashlib
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rq_verify as V  # noqa: E402

FORMAT = "relayq.frontend.v1"
SAFE = 2 ** 53 - 1
# Fields that are u64 in the C sources: always strings, whatever their value.
U64_KEYS = {"t", "lease", "tid", "wal_seq", "transitions", "ckpt_gen", "lease_id", "basis_age_us",
            "records", "discarded_bytes", "conn"}
LEAK_RE = re.compile(r"/Users/|/home/|@[A-Za-z0-9.-]+\.[a-z]{2,}|qnxdev|license|licence key", re.I)


def lossless(v, key=None, path="$"):
    if isinstance(v, bool) or v is None or isinstance(v, str) or isinstance(v, float):
        return v
    if isinstance(v, int):
        if key in U64_KEYS:
            return str(v)
        if abs(v) > SAFE:
            raise SystemExit(f"rq_export: {path} = {v} exceeds 2^53-1 and is not a declared u64 field")
        return v
    if isinstance(v, list):
        return [lossless(x, None, f"{path}[{i}]") for i, x in enumerate(v)]
    if isinstance(v, dict):
        return {k: lossless(x, k, f"{path}.{k}") for k, x in v.items()}
    raise SystemExit(f"rq_export: unsupported JSON value at {path}")


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("capture")
    ap.add_argument("--scenario", required=True)
    ap.add_argument("--out")
    ap.add_argument("--sample-note", default="")
    a = ap.parse_args(argv)
    raw = open(a.capture, "rb").read()
    lines = raw.decode("utf-8", "replace").splitlines()
    res, begin = V.verify(lines, None, a.scenario)
    if not begin:
        raise SystemExit("rq_export: run not found")
    run = begin["run"]
    b = next(i for i, l in enumerate(lines) if l.startswith("RQB1 ") and json.loads(l[5:]).get("run") == run)
    e = next((i for i in range(b + 1, len(lines)) if lines[i].startswith("RQE1 ")), None)
    end = json.loads(lines[e][5:]) if e is not None else None
    live = {}
    for i in range(b + 1, e if e is not None else len(lines)):
        if lines[i].startswith("RQJ1 "):
            live.setdefault(lines[i][5:], i + 1)
    records, unparsed = [], []
    for i in range(b + 1, e if e is not None else len(lines)):
        l = lines[i]
        if not l.startswith("RQF1 "):
            continue
        parts = l.split(" ", 3)
        if len(parts) != 4 or parts[3].startswith("TORN "):
            unparsed.append(i + 1)
            continue
        _, f, n, text = parts
        try:
            r = json.loads(text)
            if not isinstance(r, dict) or set(r) != V.RECORD_KEYS or not n.isdigit():
                raise ValueError
        except ValueError:
            unparsed.append(i + 1)          # torn or foreign line: reported, never exported as a record
            continue
        mirrored = text in live
        origin = "recovered" if r["type"] == "TRANSITION_RECOVERED" else ("live" if mirrored else "dump_only")
        out = lossless(r)
        out["src"] = {"file": f, "line": int(n), "mirrored": mirrored, "origin": origin}
        records.append(out)
    records.sort(key=lambda r: (int(r["t"]), r["p"], r["e"], r["s"]))
    doc = {
        "format": FORMAT,
        "provenance": {
            "evidence": "TARGET capture (QNX 8.0 guest under QEMU), exported and verified on the host (HOST-VERIFY)",
            "capture_file": os.path.basename(a.capture),
            "capture_sha256": hashlib.sha256(raw).hexdigest(),
            "verifier_sha256": hashlib.sha256(open(V.__file__, "rb").read()).hexdigest(),
            "exporter": "tools/rq_export.py " + FORMAT,
            "note": a.sample_note,
            "scope": "Abstract S0/S1 software state machine with scripted synthetic events; not a protection "
                     "device; timings are functional observations under emulation, not performance claims.",
            "sanitized": "Only RelayQ framing lines (RQB1/RQJ1/RQF1/RQE1) are read; console text, host paths "
                         "and user names are excluded. 64-bit fields are decimal strings.",
        },
        "run": {"id": run, "scenario": begin.get("scenario"), "expect": begin.get("expect"),
                "begin": lossless(begin), "end": lossless(end) if end else None},
        "verdict": {"result": res.verdict(), "exit_code": V.EXIT[res.verdict()],
                    "checks": {k: {"result": v[0], "detail": v[1]} for k, v in res.checks.items()},
                    "fail": res.fail, "incomplete": res.incomplete, "notes": res.notes},
        "u64_string_fields": sorted(U64_KEYS),
        "unparsed_dump_lines": unparsed,
        "records": records,
    }
    text = json.dumps(doc, indent=1, ensure_ascii=True)
    m = LEAK_RE.search(text)
    if m:
        raise SystemExit(f"rq_export: refusing to write, possible private data: {m.group(0)!r}")
    if a.out:
        open(a.out, "w").write(text + "\n")
    else:
        print(text)
    print(f"rq_export: {run} {begin.get('scenario')} verdict={res.verdict()} records={len(records)} "
          f"live={sum(r['src']['origin'] == 'live' for r in records)} "
          f"dump_only={sum(r['src']['origin'] == 'dump_only' for r in records)} "
          f"recovered={sum(r['src']['origin'] == 'recovered' for r in records)}", file=sys.stderr)
    return V.EXIT[res.verdict()]


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
