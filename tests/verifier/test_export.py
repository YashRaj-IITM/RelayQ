#!/usr/bin/env python3
"""MODEL test for tools/rq_export.py: lossless 64-bit encoding, origin classes, leak refusal."""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_verifier as T  # noqa: E402

EXPORT = os.path.join(HERE, "..", "..", "tools", "rq_export.py")
ok = fail = 0


def chk(name, cond):
    global ok, fail
    ok += bool(cond)
    fail += not cond
    print(("ok   " if cond else "FAIL ") + name)


def run(lines):
    with tempfile.TemporaryDirectory() as d:
        cap, out = os.path.join(d, "c.log"), os.path.join(d, "o.json")
        open(cap, "w").writelines(lines)
        p = subprocess.run([sys.executable, EXPORT, cap, "--scenario", "app_rules", "--out", out],
                           capture_output=True, text=True)
        return p.returncode, (json.load(open(out)) if os.path.exists(out) else None), p.stderr


recs, interrupted = T.app_records()
big = 2 ** 62 + 12345
recs = [(p, t.replace('"lease":10', f'"lease":{big}').replace('"cmd":"0:10:1"', f'"cmd":"0:{big}:1"'))
        for p, t in recs]
rc, doc, _ = run(T.capture(recs, scenario="app_rules", omit_live=(interrupted,)))
chk("exit 0 for a PASS run", rc == 0 and doc and doc["verdict"]["result"] == "PASS")
leases = [r["d"]["lease"] for r in doc["records"] if "lease" in r["d"]]
chk("u64 lease above 2^53 kept exactly as a string", str(big) in leases and all(isinstance(x, str) for x in leases))
chk("timestamps are strings", all(isinstance(r["t"], str) for r in doc["records"]))
chk("interrupted record classified dump_only",
    [r["id"] for r in doc["records"] if r["src"]["origin"] == "dump_only"] == ["rq_gate:1:2"])
chk("format tag", doc["format"] == "relayq.frontend.v1")

bad = [(p, t.replace('"value":1', f'"value":{2 ** 60}', 1)) for p, t in T.app_records()[0]]
rc, doc, err = run(T.capture(bad, scenario="app_rules", omit_live=(T.app_records()[1],)))
chk("undeclared integer above 2^53 aborts the export", rc != 0 and doc is None and "exceeds 2^53-1" in err)

leak = [(p, t.replace('"status":"RECOVER_COLD"', '"status":"RECOVER_COLD","why":"/' + 'Users/someone/x"', 1))
        for p, t in T.app_records()[0]]
rc, doc, err = run(T.capture(leak, scenario="app_rules", omit_live=(T.app_records()[1],)))
chk("host path in a record refuses the export", rc != 0 and doc is None and "private data" in err)

full = T.capture(T.app_records()[0], scenario="app_rules", omit_live=(T.app_records()[1],))
cut = full[:-2] + [full[-2][: len(full[-2]) // 2]]          # torn last dump line, no RUN_END
rc, doc, err = run(cut)
chk("truncated capture exports as INCOMPLETE with exit 2", rc == 2 and doc and doc["verdict"]["result"] == "INCOMPLETE"
    and doc["run"]["end"] is None and len(doc["unparsed_dump_lines"]) == 1)
env = set(T.V.RECORD_KEYS) | {"src"}
chk("every exported record has the full envelope and src block",
    all(set(r) == env and set(r["src"]) == {"file", "line", "mirrored", "origin"} for r in doc["records"]))

print(f"MODEL export test: {ok} passed, {fail} failed")
sys.exit(1 if fail else 0)
