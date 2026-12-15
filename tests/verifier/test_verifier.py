#!/usr/bin/env python3
"""Self-test for tools/rq_verify.py (MODEL evidence for the host verifier).

Builds synthetic captures in memory (also written to tests/verifier/fixtures/
for inspection) and asserts the verdict for each. The core property under
test: nothing but a complete, consistent, fully-covered capture may PASS.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
import rq_verify as V  # noqa: E402

RUN = "fx-1"


def rec(p, e, s, typ, d, run=RUN, refs=()):
    return json.dumps({"v": 1, "run": run, "t": 1000 + s, "p": p, "pid": 7, "e": e, "s": s,
                       "id": f"{p}:{e}:{s}", "type": typ, "abl": [], "d": d, "refs": list(refs)},
                      separators=(",", ":"))


def capture(records, scenario="transitions", expect=(), live=True, end=True, complete=True,
            files=None, noise=True, omit_live=()):
    """records: list of (proc, json_text)."""
    out = []
    if noise:
        out += ["---> Starting misc", "RQ_SMOKE_BEGIN"]
    out.append("RQB1 " + json.dumps({"v": 1, "run": RUN, "scenario": scenario,
                                     "expect": list(expect), "abl": []}))
    if live:
        out += ["RQJ1 " + t for _, t in records if t not in omit_live]
    per = {}
    for p, t in records:
        per.setdefault(p, []).append(t)
    for p in sorted(per):
        for i, t in enumerate(per[p], 1):
            out.append(f"RQF1 {p}.jsonl {i} {t}")
    if end:
        fl = files if files is not None else {f"{p}.jsonl": len(v) for p, v in per.items()}
        out.append("RQE1 " + json.dumps({"v": 1, "run": RUN, "complete": complete, "files": fl}))
    return [l + "\n" for l in out]


def good_transitions():
    return [
        ("brk", rec("brk", 1, 1, "TRANSITION", {"tid": 1, "cmd": "1000:4294967297:1"})),
        ("brk", rec("brk", 1, 2, "OUTCOME", {"cmd": "1000:4294967297:1", "outcome": "DUPLICATE", "tid": 1})),
        ("brk", rec("brk", 2, 1, "TRANSITION_RECOVERED",
                    {"tid": 2, "cmd": "1000:4294967297:2",
                     "prov": {"source": "wal", "wal_seq": 2, "crc": "0x1a2b3c4d"}})),
    ]


CASES = []


def case(name, lines, want):
    CASES.append((name, lines, want))


case("empty", [], V.INCOMPLETE)
case("whitespace_only", ["\n", "  \n"], V.INCOMPLETE)
case("boot_noise_only", ["---> Starting misc\n", "Startup complete\n"], V.INCOMPLETE)
case("good_transitions", capture(good_transitions()), V.PASS)
case("no_run_end_truncated", capture(good_transitions(), end=False), V.INCOMPLETE)
full = capture(good_transitions())
case("truncated_mid_dump", full[:-3], V.INCOMPLETE)
case("run_end_incomplete", capture(good_transitions(), complete=False), V.INCOMPLETE)
case("dump_count_mismatch", capture(good_transitions(), files={"brk.jsonl": 5}), V.INCOMPLETE)
bad = capture(good_transitions())
bad[4] = bad[4][:40] + "\n"       # corrupt a live RQJ1 line
case("malformed_live_line", bad, V.FAIL)
bad2 = capture(good_transitions())
bad2 = [l.replace('"tid":1,"cmd"', '"tid":1,,"cmd"', 1) if l.startswith("RQF1") else l for l in bad2]
case("malformed_dump_line", bad2, V.FAIL)
inter = capture(good_transitions())
inter.insert(5, "xxRQJ1 " + good_transitions()[0][1] + "\n")
case("interleaved_line", inter, V.FAIL)
dup = good_transitions() + [("brk", rec("brk", 2, 2, "TRANSITION", {"tid": 1, "cmd": "1000:4294967297:1"}))]
case("double_counted_tid", capture(dup), V.FAIL)
inv1 = good_transitions() + [("brk", rec("brk", 2, 2, "TRANSITION", {"tid": 3, "cmd": "1000:4294967297:1"}))]
case("inv1_second_transition_same_cmd", capture(inv1), V.FAIL)
inv11 = good_transitions() + [("brk", rec("brk", 2, 2, "OUTCOME",
                                          {"cmd": "1000:4294967297:1", "outcome": "REJ_OUT_OF_ORDER"}))]
case("inv11_outcome_misreport", capture(inv11), V.FAIL)
noprov = [("brk", rec("brk", 1, 1, "TRANSITION_RECOVERED", {"tid": 1, "cmd": "c", "prov": {"source": "guess"}}))]
case("recovered_without_provenance", capture(noprov), V.FAIL)
live_extra = capture(good_transitions())
live_extra.insert(3, "RQJ1 " + rec("brk", 9, 1, "TRANSITION", {"tid": 9, "cmd": "x"}) + "\n")
case("live_record_absent_from_dump", live_extra, V.FAIL)
gap = [good_transitions()[0], ("brk", rec("brk", 1, 3, "OUTCOME", {"cmd": "q", "outcome": "APPLIED"}))]
case("sequence_gap", capture(gap), V.INCOMPLETE)
other = [("brk", rec("brk", 1, 1, "TRANSITION", {"tid": 1, "cmd": "c"}, run="other"))]
case("record_from_other_run", capture(other), V.FAIL)
case("unknown_scenario", capture(good_transitions(), scenario="made_up"), V.INCOMPLETE)
notr = [("brk", rec("brk", 1, 1, "INFO", {"name": "x"}))]
case("scenario_evidence_missing", capture(notr), V.INCOMPLETE)
chk = good_transitions() + [("brk", rec("brk", 2, 2, "CHECK", {"name": "A", "result": "PASS"}))]
case("declared_check_missing", capture(chk, expect=["A", "B"]), V.INCOMPLETE)
chkf = good_transitions() + [("brk", rec("brk", 2, 2, "CHECK", {"name": "A", "result": "FAIL"}))]
case("declared_check_failed", capture(chkf, expect=["A"]), V.FAIL)
smoke_partial = [("smoke_main", rec("smoke_main", 1, 1, "CHECK", {"name": "MS_ATTACH", "result": "PASS"}))]
case("smoke_registry_enforced_despite_short_expect", capture(smoke_partial, scenario="smoke3a", expect=["MS_ATTACH"]), V.INCOMPLETE)
torn = capture(good_transitions())
torn.insert(-1, "RQF1 brk.jsonl 4 TORN {\"v\":1,\"run\n")
torn[-1] = torn[-1].replace('"brk.jsonl": 3', '"brk.jsonl": 4')
case("torn_tail_line_ignored", torn, V.PASS)
auth_ok = [("rq_gate", rec("rq_gate", 1, 1, "LEASE_GRANTED", {"lease": 9})),
           ("rq_gate", rec("rq_gate", 1, 2, "TRANSITION", {"tid": 1, "cmd": "0:9:1", "lease": 9}))]
case("authority_chain_ok", capture(auth_ok), V.PASS)
auth_none = [("rq_gate", rec("rq_gate", 1, 1, "TRANSITION", {"tid": 1, "cmd": "0:9:1", "lease": 9}))]
case("inv4_transition_without_grant", capture(auth_none), V.FAIL)
auth_exp = [("rq_gate", rec("rq_gate", 1, 1, "LEASE_GRANTED", {"lease": 9})),
            ("rq_gate", rec("rq_gate", 1, 2, "LEASE_EXPIRED", {"lease": 9})),
            ("rq_gate", rec("rq_gate", 1, 3, "TRANSITION", {"tid": 1, "cmd": "0:9:1", "lease": 9}))]
case("inv4_transition_after_expiry", capture(auth_exp), V.FAIL)
auth_old = [("rq_gate", rec("rq_gate", 1, 1, "LEASE_GRANTED", {"lease": 9})),
            ("rq_gate", rec("rq_gate", 2, 1, "TRANSITION", {"tid": 1, "cmd": "0:9:1", "lease": 9}))]
case("inv4_lease_from_previous_gate_epoch", capture(auth_old), V.FAIL)
gate_partial = [("rq_ctl", rec("rq_ctl", 1, 1, "CHECK", {"name": "G_GATE_START", "result": "PASS"}))]
case("gate3b1_registry_enforced", capture(gate_partial, scenario="gate3b1", expect=["G_GATE_START"]), V.INCOMPLETE)


# ---- Phase 3B-2 application rules (scenario "app_rules") ----
def app_records(k2=2, rec2_status="RECOVER_OK", sq3=3, basis_sq_t2=4, with_retry=True):
    A, G = "rq_admit", "rq_gate"
    ev = lambda e, s, sq, v, res: rec(A, e, s, "EVENT_ADMITTED",
                                      {"src": 7, "src_epoch": 1, "st": 1, "sq": sq, "value": v, "result": res})
    cmd = lambda e, s, t, c, bsq, out, ref, tid=None: rec(A, e, s, t, dict(
        {"cmd": c, "basis_epoch": 1, "basis_st": 1, "basis_sq": bsq, "gate_outcome": out},
        **({"tid": tid} if tid else {})), refs=[ref])
    a1 = [rec(A, 1, 1, "PROC_START", {"k": 2}),
          rec(A, 1, 2, "ADMIT_RECOVERY", {"status": "RECOVER_COLD", "wm_valid": False, "locked": False}),
          ev(1, 3, 1, 1, "ACC_REQUALIFYING"), ev(1, 4, 2, 1, "ACC_OK"),
          rec(A, 1, 5, "ADMIT_ARMED", {}),
          cmd(1, 6, "COMMAND_RESULT", "0:9:1", 2, "UNKNOWN", "rq_admit:1:4")]
    if with_retry:
        a1.append(cmd(1, 7, "COMMAND_RETRY", "0:9:1", 2, "DUPLICATE", "rq_admit:1:4", 1))
    a2 = [rec(A, 2, 1, "PROC_START", {"k": k2}),
          rec(A, 2, 2, "ADMIT_RECOVERY", {"status": rec2_status, "wm_valid": True, "wm_epoch": 1, "wm_st": 1,
                                          "wm_sq": 2, "locked": False}),
          ev(2, 3, sq3, 0, "ACC_REQUALIFYING"), ev(2, 4, 4, 0, "ACC_OK"),
          rec(A, 2, 5, "ADMIT_ARMED", {}),
          cmd(2, 6, "COMMAND_RESULT", "0:10:1", 4, "APPLIED", "rq_admit:2:4", 2)]
    interrupted = rec(G, 1, 2, "TRANSITION", {"tid": 1, "cmd": "0:9:1", "op": "TO_S1", "lease": 9,
                                              "basis_epoch": 1, "basis_st": 1, "basis_sq": 2})
    g = [rec(G, 1, 1, "LEASE_GRANTED", {"lease": 9}), interrupted,
         rec(G, 2, 1, "LEASE_GRANTED", {"lease": 10}),
         rec(G, 2, 2, "TRANSITION", {"tid": 2, "cmd": "0:10:1", "op": "TO_S0", "lease": 10,
                                     "basis_epoch": 1, "basis_st": 1, "basis_sq": basis_sq_t2})]
    return [(A, t) for t in a1 + a2] + [(G, t) for t in g], interrupted


def app_case(name, want, omit_extra=False, mirror_all=False, **kw):
    recs, interrupted = app_records(**kw)
    omit = () if mirror_all else (interrupted,) + ((recs[2][1],) if omit_extra else ())
    case(name, capture(recs, scenario="app_rules", omit_live=omit), want)


app_case("app_rules_ok", V.PASS)
app_case("app_replay_admitted_after_restart", V.FAIL, sq3=2)
app_case("app_watermark_lost_on_restart", V.FAIL, rec2_status="RECOVER_COLD")
app_case("app_armed_before_k_fresh_events", V.FAIL, k2=5)
app_case("app_transition_basis_not_admitted", V.FAIL, basis_sq_t2=9)
app_case("app_unknown_outcome_never_resolved", V.FAIL, with_retry=False)
app_case("app_other_record_missing_from_mirror", V.FAIL, omit_extra=True)
app_case("app_interruption_not_exercised", V.INCOMPLETE, mirror_all=True)


# ---- Phase 3C rules: provenance alarm and admitter fail-closed ----
def alarm_records(tid=1, operate_after=False):
    G = "rq_gate"
    g = [rec(G, 1, 1, "LEASE_GRANTED", {"lease": 9}),
         rec(G, 1, 2, "TRANSITION", {"tid": 1, "cmd": "0:9:1", "lease": 9}),
         rec(G, 2, 1, "RECOVERY", {"status": "RECOVER_OK"}),
         rec(G, 2, 2, "UNPROVENANCED_PUBLICATION", {"tid": tid}),
         rec(G, 2, 3, "READY", {"locked": True})]
    if operate_after:
        g.append(rec(G, 2, 4, "LEASE_GRANTED", {"lease": 8589934593}))
    return [(G, t) for t in g]


case("alarm_expected_ok", capture(alarm_records(), scenario="alarm_rules"), V.PASS)
case("alarm_names_unpublished_tid", capture(alarm_records(tid=5), scenario="alarm_rules"), V.FAIL)
case("alarm_gate_keeps_operating", capture(alarm_records(operate_after=True), scenario="alarm_rules"), V.FAIL)
case("alarm_in_normal_scenario_fails", capture(alarm_records(), scenario="transitions"), V.FAIL)
case("alarm_not_exercised", capture(alarm_records()[:2], scenario="alarm_rules"), V.INCOMPLETE)


def lock_records(admit_after=False, release=True):
    A = "rq_admit"
    a = [rec(A, 1, 1, "ADMIT_DISARMED", {"reason": "input_stale"}),
         rec(A, 1, 2, "ADMIT_LOCKED", {"reason": "clock_regression"})]
    if release:
        a.append(rec(A, 1, 3, "AUTHORITY_LOST", {"lease": 9, "reason": "admit_locked"}))
    if admit_after:
        a.append(rec(A, 1, len(a) + 1, "EVENT_ADMITTED", {"src_epoch": 1, "st": 1, "sq": 9, "result": "ACC_OK"}))
    return [(A, t) for t in a]


case("lock_fail_closed_ok", capture(lock_records(), scenario="lock_rules"), V.PASS)
case("lock_then_admits_again", capture(lock_records(admit_after=True), scenario="lock_rules"), V.FAIL)
case("lock_keeps_authority", capture(lock_records(release=False), scenario="lock_rules"), V.FAIL)


def main():
    os.makedirs(os.path.join(HERE, "fixtures"), exist_ok=True)
    failures = 0
    for name, lines, want in CASES:
        with open(os.path.join(HERE, "fixtures", name + ".log"), "w") as fh:
            fh.writelines(lines)
        res, _ = V.verify(lines)
        got = res.verdict()
        ok = got == want
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name:48s} want={want:10s} got={got}"
              + ("" if ok else f"  fail={res.fail} incomplete={res.incomplete}"))
    passes = sum(1 for _, l, w in CASES if w == V.PASS)
    print(f"MODEL verifier self-test: {len(CASES) - failures}/{len(CASES)} cases as expected "
          f"({passes} PASS-expected, {len(CASES) - passes} must-not-PASS)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
