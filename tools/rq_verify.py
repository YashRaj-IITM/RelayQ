#!/usr/bin/env python3
"""RelayQ capture verifier (HOST-VERIFY evidence).

Reads a serial-console capture and judges ONE run, delimited by
    RQB1 {...RUN_BEGIN...}   ...   RQE1 {...RUN_END...}
Inside the run:
    RQJ1 <json>                    live console mirror of a journal record
    RQF1 <file> <lineno> <json>    authoritative dump of the journal files

Verdicts and exit codes:
    PASS 0        every required check present and passing, evidence consistent
    FAIL 1        malformed evidence, a failing check or an invariant violation
    INCOMPLETE 2  empty/truncated capture, no run boundary, missing evidence,
                  sequence gaps, or missing required checks

It never returns PASS for an empty, truncated, malformed or scenario-incomplete
capture (correction 6). The verifier uses only the Python standard library.
"""
import json
import re
import sys

PASS, FAIL, INCOMPLETE = "PASS", "FAIL", "INCOMPLETE"
EXIT = {PASS: 0, FAIL: 1, INCOMPLETE: 2}

# Built-in scenario registry: the verifier's own minimum, unioned with what the
# run declares. A run cannot shrink its obligations by declaring fewer checks.
SCENARIOS = {
    "smoke3a": {      # v1 (runs 1-4): 2 writers x 150 records
        "checks": [
            "MS_ATTACH", "MS_QUEUED_SENDERS", "MS_IDENTITY_SERVER_DERIVED", "MS_VALIDATION",
            "MS_TIMERTIMEOUT", "MS_DISCONNECT_PULSES", "MS_SERVER_EXIT", "TIMER_PULSES",
            "RM_ATTACH", "RM_PATH_PRESENT", "RM_DEVCTL_ROUNDTRIP", "RM_DEVCTL_BAD_SIZE",
            "RM_PERMISSIONS", "RM_CLOSE_ON_CLIENT_KILL", "RM_SERVER_DEATH_VISIBLE",
            "SHMEM_PROCESS_RESTART_PERSISTENCE", "CONSOLE_FLOOD_WRITERS_DONE",
        ],
        "verifier_checks": ["V_MIRROR_EQUAL", "V_FLOOD_COUNT"],
        "flood_records": 300,
        "mirror_must_equal": True,
    },
    "smoke3a.v2": {   # I1 exit check: 2 writers x 1,000 records
        "checks": [
            "MS_ATTACH", "MS_QUEUED_SENDERS", "MS_IDENTITY_SERVER_DERIVED", "MS_VALIDATION",
            "MS_TIMERTIMEOUT", "MS_DISCONNECT_PULSES", "MS_SERVER_EXIT", "TIMER_PULSES",
            "RM_ATTACH", "RM_PATH_PRESENT", "RM_DEVCTL_ROUNDTRIP", "RM_DEVCTL_BAD_SIZE",
            "RM_PERMISSIONS", "RM_CLOSE_ON_CLIENT_KILL", "RM_SERVER_DEATH_VISIBLE",
            "SHMEM_PROCESS_RESTART_PERSISTENCE", "CONSOLE_FLOOD_WRITERS_DONE",
        ],
        "verifier_checks": ["V_MIRROR_EQUAL", "V_FLOOD_COUNT"],
        "flood_records": 2000,
        "mirror_must_equal": True,
    },
    # Phase 3B-1 native gate scenario (rq_ctl all).
    "gate3b1": {
        "checks": [
            "G_GATE_START", "G_NORMAL_TRANSITION", "G_DUPLICATE_HANDLING", "G_MALFORMED_REJECTED",
            "G_IDENTITY_BOUND_AT_GRANT", "G_LEASE_EXPIRY_PULSE", "G_DISCONNECT_REVOKES",
            "G_COMMIT_BEFORE_PUBLICATION_RECOVERED", "G_RESTART_INVALIDATES_AUTHORITY",
            "G_PROCESS_RESTART_RECOVERY", "G_CORRUPT_WAL_FAILS_CLOSED",
        ],
        "verifier_checks": ["V_MIRROR_EQUAL", "V_TRANSITIONS_PRESENT", "V_RECOVERED_PRESENT", "V_AUTHORITY_CHAIN"],
        "mirror_must_equal": True,
    },
    # Phase 3B-2 integrated application scenario (rq_ctl app): rq_synth ->
    # rq_admit -> rq_gate. One gate crash deliberately falls between the
    # journal-file write and the console mirror, so the mirror is a strict
    # subset of the dump by exactly that one record.
    "app3b2": {
        "checks": [
            "A_APP_START", "A_NORMAL_ADMISSION", "A_STALE_REJECTED", "A_MALFORMED_REJECTED",
            "A_ADMIT_RESTART_WATERMARK", "A_OLD_EVENTS_REJECTED_AFTER_RESTART", "A_FRESH_REQUALIFICATION",
            "A_AUTHORITY_EXPIRED", "A_GATE_CRASH_COMMIT_RECOVERED", "A_JOURNAL_FILE_CONSOLE_INTERRUPTION",
            "A_CORRUPT_CKPT_FAILS_CLOSED",
        ],
        "verifier_checks": ["V_MIRROR_DUMP_ONLY", "V_AUTHORITY_CHAIN", "V_RECOVERED_PRESENT", "V_EVENT_BASIS",
                            "V_WATERMARK_MONOTONIC", "V_REQUAL_BEFORE_COMMAND", "V_RETRY_RESOLVED"],
        "mirror_must_equal": False,
        "dump_only_expected": 1,
    },
    # Phase 3C edge scenario (rq_ctl edge): stale-input disarm, simulated
    # clock regression, and a deliberately provoked journal provenance alarm.
    "edge3c": {
        "checks": ["A_APP_START", "E_STALE_INPUT_DISARMS", "E_CLOCK_REGRESSION_FAILS_CLOSED", "E_PROVENANCE_ALARM_LOCKS"],
        "verifier_checks": ["V_MIRROR_EQUAL", "V_AUTHORITY_CHAIN", "V_EVENT_BASIS", "V_REQUAL_BEFORE_COMMAND",
                            "V_ADMIT_FAIL_CLOSED", "V_PROVENANCE_ALARM"],
        "mirror_must_equal": True,
        "provenance_alarm_expected": True,
    },
    # Model/fixture scenario exercising the application rules alone.
    "app_rules": {
        "checks": [],
        "verifier_checks": ["V_MIRROR_DUMP_ONLY", "V_EVENT_BASIS", "V_WATERMARK_MONOTONIC",
                            "V_REQUAL_BEFORE_COMMAND", "V_RETRY_RESOLVED"],
        "mirror_must_equal": False,
        "dump_only_expected": 1,
    },
    # Model/fixture scenarios for the Phase 3C rules alone.
    "alarm_rules": {"checks": [], "verifier_checks": ["V_PROVENANCE_ALARM"], "mirror_must_equal": True,
                    "provenance_alarm_expected": True},
    "lock_rules": {"checks": [], "verifier_checks": ["V_ADMIT_FAIL_CLOSED"], "mirror_must_equal": True},
    # Model/fixture scenario exercising transition evidence rules.
    "transitions": {
        "checks": [],
        "verifier_checks": ["V_TRANSITIONS_PRESENT"],
        "mirror_must_equal": False,
    },
}

RECORD_KEYS = {"v", "run", "t", "p", "pid", "e", "s", "id", "type", "abl", "d", "refs"}
ID_RE = re.compile(r"^[a-z0-9_]+:[0-9]+:[0-9]+$")
FILE_RE = re.compile(r"^[a-z0-9_]+\.jsonl$")


class Result:
    def __init__(self):
        self.fail, self.incomplete, self.notes = [], [], []
        self.checks = {}

    def verdict(self):
        if self.fail:
            return FAIL
        if self.incomplete:
            return INCOMPLETE
        return PASS


def parse_record(text, res, where):
    try:
        rec = json.loads(text)
    except ValueError as exc:
        res.fail.append(f"{where}: malformed JSON ({exc.msg})")
        return None
    if not isinstance(rec, dict) or set(rec) != RECORD_KEYS:
        res.fail.append(f"{where}: record keys {sorted(rec) if isinstance(rec, dict) else type(rec).__name__}")
        return None
    ok = (rec["v"] == 1 and isinstance(rec["run"], str) and isinstance(rec["p"], str)
          and all(isinstance(rec[k], int) and not isinstance(rec[k], bool) and rec[k] >= 0
                  for k in ("t", "pid", "e", "s"))
          and rec["e"] >= 1 and rec["s"] >= 1
          and isinstance(rec["type"], str) and isinstance(rec["d"], dict)
          and isinstance(rec["refs"], list) and isinstance(rec["abl"], list)
          and isinstance(rec["id"], str) and ID_RE.match(rec["id"])
          and rec["id"] == f'{rec["p"]}:{rec["e"]}:{rec["s"]}')
    if not ok:
        res.fail.append(f"{where}: record field types/identity invalid")
        return None
    return rec


def verify(lines, want_run=None, want_scenario=None):
    res = Result()
    lines = [l.rstrip("\r\n").replace("\r", "") for l in lines]
    if not any(l.strip() for l in lines):
        res.incomplete.append("empty capture")
        return res, None

    # Locate run boundaries.
    begins = [i for i, l in enumerate(lines) if l.startswith("RQB1 ")]
    for i, l in enumerate(lines):
        for tag in ("RQB1 ", "RQE1 ", "RQJ1 ", "RQF1 "):
            if tag in l and not l.startswith(tag):
                res.fail.append(f"line {i+1}: {tag.strip()} not at line start (interleaved output)")
    if not begins:
        res.incomplete.append("no RUN_BEGIN (RQB1)")
        return res, None
    if want_scenario is not None:
        sel = []
        for i in begins:
            try:
                if json.loads(lines[i][5:]).get("scenario") == want_scenario:
                    sel.append(i)
            except ValueError:
                pass
        if not sel:
            res.incomplete.append(f"no run of scenario {want_scenario!r} in capture")
            return res, None
        begins = sel
    if want_run is None and len(begins) > 1:
        res.notes.append(f"{len(begins)} matching runs in capture; judging the last one")
    b = begins[-1]
    begin = None
    for i in begins:
        try:
            cand = json.loads(lines[i][5:])
        except ValueError:
            if want_run is None and i == begins[-1]:
                res.fail.append(f"line {i+1}: malformed RUN_BEGIN")
                return res, None
            continue
        if want_run is None or cand.get("run") == want_run:
            b, begin = i, cand
    if begin is None:
        res.incomplete.append(f"run {want_run!r} not found")
        return res, None
    if not isinstance(begin, dict) or begin.get("v") != 1 or not isinstance(begin.get("run"), str) \
            or not isinstance(begin.get("scenario"), str) or not isinstance(begin.get("expect"), list) \
            or not isinstance(begin.get("abl"), list):
        res.fail.append("RUN_BEGIN missing v/run/scenario/expect/abl")
        return res, begin
    run, scen = begin["run"], begin["scenario"]
    if scen not in SCENARIOS:
        res.incomplete.append(f"unknown scenario {scen!r}: no registered evidence requirements")
        return res, begin
    reg = SCENARIOS[scen]

    ends = [i for i in range(b + 1, len(lines)) if lines[i].startswith("RQE1 ")]
    nxt = [i for i in range(b + 1, len(lines)) if lines[i].startswith("RQB1 ")]
    if not ends or (nxt and ends[0] > nxt[0]):
        res.incomplete.append("no RUN_END (RQE1): capture truncated or run did not finish")
        return res, begin
    e = ends[0]
    try:
        end = json.loads(lines[e][5:])
    except ValueError:
        res.fail.append("malformed RUN_END")
        return res, begin
    if not isinstance(end, dict) or end.get("run") != run:
        res.fail.append("RUN_END run id mismatch")
        return res, begin
    if end.get("complete") is not True:
        res.incomplete.append(f"RUN_END declares incomplete: {end.get('why', '')}")
        return res, begin
    files = end.get("files")
    if not isinstance(files, dict) or not files or not all(
            isinstance(k, str) and FILE_RE.match(k) and isinstance(v, int) and v >= 0 for k, v in files.items()):
        res.fail.append("RUN_END files map invalid or empty")
        return res, begin

    # Collect live mirror and dump inside the run.
    live, dump = [], {}
    for i in range(b + 1, e):
        l = lines[i]
        if l.startswith("RQJ1 "):
            live.append((i + 1, l[5:]))
        elif l.startswith("RQF1 "):
            parts = l.split(" ", 3)
            if len(parts) != 4 or not FILE_RE.match(parts[1]) or not parts[2].isdigit():
                res.fail.append(f"line {i+1}: malformed RQF1 framing")
                continue
            dump.setdefault(parts[1], []).append((int(parts[2]), parts[3], i + 1))

    # Dump completeness against RUN_END declaration.
    for f, n in files.items():
        got = dump.get(f, [])
        nums = [x[0] for x in got]
        if nums != list(range(1, len(nums) + 1)):
            res.fail.append(f"{f}: dump line numbers not contiguous from 1")
        if len(got) != n:
            res.incomplete.append(f"{f}: RUN_END declares {n} lines, dump has {len(got)}")
    for f in dump:
        if f not in files:
            res.fail.append(f"{f}: dumped but not declared in RUN_END")

    # Parse authoritative records.
    records, dump_texts = [], set()
    for f, got in sorted(dump.items()):
        for k, (num, text, ln) in enumerate(got):
            if text.startswith("TORN "):
                if k == len(got) - 1:
                    res.notes.append(f"{f}:{num}: torn final journal line ignored (not evidence)")
                else:
                    res.fail.append(f"{f}:{num}: torn line before end of file")
                continue
            rec = parse_record(text, res, f"{f}:{num}")
            if rec is None:
                continue
            if rec["run"] != run:
                res.fail.append(f"{f}:{num}: record belongs to run {rec['run']!r}")
                continue
            if f != rec["p"] + ".jsonl":
                res.fail.append(f"{f}:{num}: record from process {rec['p']!r} in wrong file")
                continue
            rec["_text"] = text
            records.append(rec)
            dump_texts.add(text)
    if not records:
        res.incomplete.append("no journal records in dump")
        return res, begin

    # Per (process, epoch): sequence contiguity and unique ids.
    seqs = {}
    for r in records:
        seqs.setdefault((r["p"], r["e"]), []).append(r["s"])
    for (p, ep), ss in sorted(seqs.items()):
        if sorted(ss) != list(range(1, len(ss) + 1)):
            res.incomplete.append(f"{p} epoch {ep}: sequence gap or duplicate {sorted(ss)[:5]}...")
    ids = [r["id"] for r in records]
    if len(ids) != len(set(ids)):
        res.fail.append("duplicate record identity in dump")

    # Live mirror must be a subset of the dump (no evidence without provenance).
    live_ok = 0
    for ln, text in live:
        rec = parse_record(text, res, f"capture line {ln}")
        if rec is None:
            continue
        if text not in dump_texts:
            res.fail.append(f"capture line {ln}: live record {rec['id']} absent from authoritative dump")
        else:
            live_ok += 1
    mirror_equal = live_ok == len(records) and len(live) == len(records)
    if reg.get("mirror_must_equal"):
        res.checks["V_MIRROR_EQUAL"] = (PASS if mirror_equal else FAIL,
                                        f"live={len(live)} matched={live_ok} dump_records={len(records)}")
    else:
        res.notes.append(f"live mirror {live_ok}/{len(records)} (subset rule enforced)")

    # Transition evidence rules (correction 2, INV-1, INV-11).
    tids, by_cmd, outcomes = {}, {}, []
    for r in records:
        d = r["d"]
        if r["type"] in ("TRANSITION", "TRANSITION_RECOVERED"):
            tid, cmd = d.get("tid"), d.get("cmd")
            if not isinstance(tid, int) or tid < 1 or not isinstance(cmd, str):
                res.fail.append(f"{r['id']}: transition without stable tid/cmd")
                continue
            if r["type"] == "TRANSITION_RECOVERED":
                prov = d.get("prov")
                if not (isinstance(prov, dict) and prov.get("source") == "wal"
                        and prov.get("wal_seq") == tid and isinstance(prov.get("crc"), str)):
                    res.fail.append(f"{r['id']}: recovered transition without WAL provenance")
                    continue
            if tid in tids:
                res.fail.append(f"tid {tid} reported twice ({tids[tid]} and {r['id']}): double count")
                continue
            tids[tid] = r["id"]
            if cmd in by_cmd:
                res.fail.append(f"INV-1: command {cmd} caused transitions {by_cmd[cmd]} and {tid}")
            by_cmd[cmd] = tid
        elif r["type"] == "OUTCOME":
            outcomes.append(r)
        elif r["type"] == "UNPROVENANCED_PUBLICATION" and not reg.get("provenance_alarm_expected"):
            res.fail.append(f"{r['id']}: a published transition had no committed WAL record")
    for r in outcomes:
        cmd, oc = r["d"].get("cmd"), r["d"].get("outcome")
        if cmd in by_cmd and oc in ("NOOP_ALREADY", "REJ_OUT_OF_ORDER"):
            res.fail.append(f"INV-11: {r['id']} reports {oc} for {cmd}, which was applied as tid {by_cmd[cmd]}")
        if cmd in by_cmd and oc == "DUPLICATE" and r["d"].get("tid") != by_cmd[cmd]:
            res.fail.append(f"INV-11: duplicate reply for {cmd} names the wrong tid")
    # INV-4 over the journal: a TRANSITION naming a lease must follow that
    # lease's LEASE_GRANTED in the same gate process epoch, with no
    # LEASE_EXPIRED / LEASE_RELEASED / LEASE_REVOKED_CLOSE for it in between.
    auth_checked, auth_bad = 0, 0
    by_pe = {}
    for r in records:
        by_pe.setdefault((r["p"], r["e"]), []).append(r)
    for (p, ep), rs in by_pe.items():
        rs.sort(key=lambda x: x["s"])
        granted = set()
        for r in rs:
            lease = r["d"].get("lease")
            if r["type"] == "LEASE_GRANTED":
                granted.add(lease)
            elif r["type"] in ("LEASE_EXPIRED", "LEASE_RELEASED", "LEASE_REVOKED_CLOSE"):
                granted.discard(lease)
            elif r["type"] == "TRANSITION" and "lease" in r["d"]:
                auth_checked += 1
                if lease not in granted:
                    auth_bad += 1
                    res.fail.append(f"INV-4: {r['id']} transition under lease {lease} without a live grant in {p}:{ep}")
    if "V_AUTHORITY_CHAIN" in reg.get("verifier_checks", []):
        res.checks["V_AUTHORITY_CHAIN"] = ((PASS if auth_bad == 0 else FAIL) if auth_checked else INCOMPLETE,
                                           f"transitions_checked={auth_checked} violations={auth_bad}")
    if "V_RECOVERED_PRESENT" in reg.get("verifier_checks", []):
        nrec = sum(1 for r in records if r["type"] == "TRANSITION_RECOVERED")
        res.checks["V_RECOVERED_PRESENT"] = (PASS if nrec else INCOMPLETE, f"recovered_with_provenance={nrec}")
    if "V_TRANSITIONS_PRESENT" in reg.get("verifier_checks", []):
        res.checks["V_TRANSITIONS_PRESENT"] = (PASS if tids else INCOMPLETE, f"tids={len(tids)}")

    vc = reg.get("verifier_checks", [])
    if "V_MIRROR_DUMP_ONLY" in vc:
        app_mirror_rule(res, records, live, reg)
    if any(c in vc for c in ("V_EVENT_BASIS", "V_WATERMARK_MONOTONIC", "V_REQUAL_BEFORE_COMMAND", "V_RETRY_RESOLVED",
                             "V_ADMIT_FAIL_CLOSED")):
        app_rules(res, records, by_cmd, vc)
    if "V_PROVENANCE_ALARM" in vc:
        alarm_rule(res, records)

    # Scenario-specific evidence coverage.
    if "flood_records" in reg:
        n = sum(1 for r in records if r["type"] == "FLOOD")
        res.checks["V_FLOOD_COUNT"] = (PASS if n == reg["flood_records"] else (INCOMPLETE if n == 0 else FAIL),
                                       f"flood_records={n} expected={reg['flood_records']}")

    required = list(dict.fromkeys(reg["checks"] + [c for c in begin["expect"] if isinstance(c, str)]))
    reported = {}
    for r in records:
        if r["type"] == "CHECK":
            name, result = r["d"].get("name"), r["d"].get("result")
            if result not in (PASS, FAIL) or not isinstance(name, str):
                res.fail.append(f"{r['id']}: invalid CHECK record")
                continue
            if name in reported:
                res.fail.append(f"check {name} reported twice")
            reported[name] = (result, r["d"].get("detail", ""))
    for name in required:
        if name not in reported:
            res.incomplete.append(f"required check {name} missing")
        else:
            res.checks[name] = reported[name]
    for name, (result, detail) in reported.items():
        if name not in required:
            res.checks[name] = (result, detail)
    for name in reg.get("verifier_checks", []):
        if name not in res.checks:
            res.incomplete.append(f"verifier check {name} not evaluated")
    for name, (result, detail) in res.checks.items():
        if result == FAIL:
            res.fail.append(f"check {name} FAILED: {detail}")
        elif result != PASS:
            res.incomplete.append(f"check {name} {result}: {detail}")
    return res, begin


def key3(d, a, b, c):
    v = (d.get(a), d.get(b), d.get(c))
    return v if all(isinstance(x, int) for x in v) else None


def app_mirror_rule(res, records, live, reg):
    """Mirror is a subset of the dump (checked above). The only records allowed
    to be dump-only are gate TRANSITIONs that were the final record of a gate
    process epoch which was then succeeded by a recovered epoch: i.e. the gate
    died after the journal-file write and before the console mirror."""
    live_texts = {t for _, t in live}
    last_s, epochs = {}, {}
    for r in records:
        k = (r["p"], r["e"])
        last_s[k] = max(last_s.get(k, 0), r["s"])
        epochs.setdefault(r["p"], set()).add(r["e"])
    only = [r for r in records if r["_text"] not in live_texts]
    bad = []
    for r in only:
        later = any(e > r["e"] for e in epochs.get(r["p"], ()))
        if not (r["p"] == "rq_gate" and r["type"] == "TRANSITION" and r["s"] == last_s[(r["p"], r["e"])] and later):
            bad.append(r["id"])
    for i in bad:
        res.fail.append(f"{i}: record missing from the console mirror is not an interrupted final gate TRANSITION")
    want = reg.get("dump_only_expected", 0)
    det = f"dump_only={len(only)} expected={want} live={len(live)} dump_records={len(records)}"
    if only:
        det += " ids=" + ",".join(r["id"] for r in only)
    res.checks["V_MIRROR_DUMP_ONLY"] = (FAIL if bad or len(only) > want else (PASS if len(only) == want else INCOMPLETE), det)


def app_rules(res, records, gate_by_cmd, vc):
    adm = sorted((r for r in records if r["p"] == "rq_admit"), key=lambda r: (r["e"], r["s"]))
    gate = [r for r in records if r["p"] == "rq_gate"]
    by_id = {r["id"]: r for r in records}
    accepted = {}
    for r in adm:
        if r["type"] == "EVENT_ADMITTED" and r["d"].get("result") == "ACC_OK":
            k = key3(r["d"], "src_epoch", "st", "sq")
            if k:
                accepted[k] = r
    if "V_EVENT_BASIS" in vc:
        n, bad = 0, 0
        for r in gate:
            if r["type"] == "TRANSITION" and "basis_sq" in r["d"]:
                n += 1
                k = key3(r["d"], "basis_epoch", "basis_st", "basis_sq")
                ev = accepted.get(k)
                want_v = 1 if r["d"].get("op") == "TO_S1" else 0
                if ev is None or ev["d"].get("value") != want_v:
                    bad += 1
                    res.fail.append(f"{r['id']}: gate transition basis {k} is not an armed, admitted event asking for that state")
        for r in adm:
            if r["type"] in ("COMMAND_RESULT", "COMMAND_RETRY"):
                n += 1
                refs = r.get("refs") or []
                ev = by_id.get(refs[0]) if refs else None
                if (ev is None or ev["type"] != "EVENT_ADMITTED" or ev["d"].get("result") != "ACC_OK"
                        or key3(ev["d"], "src_epoch", "st", "sq") != key3(r["d"], "basis_epoch", "basis_st", "basis_sq")):
                    bad += 1
                    res.fail.append(f"{r['id']}: command not caused by an admitted ACC_OK event with the same key")
        res.checks["V_EVENT_BASIS"] = ((PASS if bad == 0 else FAIL) if n else INCOMPLETE, f"checked={n} violations={bad}")
    if "V_WATERMARK_MONOTONIC" in vc:
        last, n, bad, restores = None, 0, 0, 0
        for r in adm:
            d = r["d"]
            if r["type"] == "EVENT_ADMITTED":
                k = key3(d, "src_epoch", "st", "sq")
                n += 1
                if k is None or (last is not None and k <= last):
                    bad += 1
                    res.fail.append(f"{r['id']}: admitted key {k} not above previously admitted {last} (replay admitted)")
                else:
                    last = k
            elif r["type"] == "ADMIT_RECOVERY":
                st = d.get("status")
                if st == "RECOVER_OK":
                    restores += 1
                    wm = key3(d, "wm_epoch", "wm_st", "wm_sq") if d.get("wm_valid") else None
                    if last is not None and (wm is None or wm < last):
                        bad += 1
                        res.fail.append(f"{r['id']}: restored watermark {wm} below last admitted {last}")
                elif st == "RECOVER_COLD" and last is not None:
                    bad += 1
                    res.fail.append(f"{r['id']}: cold start after admissions: watermark lost")
                elif st == "RECOVER_INVALID" and d.get("locked") is not True:
                    bad += 1
                    res.fail.append(f"{r['id']}: invalid checkpoint without fail-closed lock")
        res.checks["V_WATERMARK_MONOTONIC"] = ((PASS if bad == 0 else FAIL) if n and restores else INCOMPLETE,
                                               f"admitted={n} restores={restores} violations={bad}")
    if "V_REQUAL_BEFORE_COMMAND" in vc:
        n, bad, ep, armed, cnt, k, after_restart, rearmed, after_rearm = 0, 0, None, False, 0, None, 0, False, 0
        for r in adm:
            if r["e"] != ep:
                ep, armed, cnt, k, rearmed = r["e"], False, 0, None, False
            t, d = r["type"], r["d"]
            if t == "PROC_START":
                k = d.get("k")
            elif t == "EVENT_ADMITTED" and d.get("result") in ("ACC_OK", "ACC_REQUALIFYING"):
                cnt += 1
            elif t == "ADMIT_ARMED":
                if not isinstance(k, int) or cnt < k:
                    bad += 1
                    res.fail.append(f"{r['id']}: armed after {cnt} fresh events, requires k={k}")
                armed = True
            elif t in ("ADMIT_DISARMED", "ADMIT_LOCKED"):
                armed, cnt, rearmed = False, 0, True
            elif t == "COMMAND_RESULT":
                n += 1
                after_restart += ep > 1
                after_rearm += rearmed
                if not armed:
                    bad += 1
                    res.fail.append(f"{r['id']}: command issued before requalification")
        res.checks["V_REQUAL_BEFORE_COMMAND"] = ((PASS if bad == 0 else FAIL) if n and (after_restart or after_rearm)
                                                 else INCOMPLETE,
                                                 f"commands={n} after_restart={after_restart} after_rearm={after_rearm} "
                                                 f"violations={bad}")
    if "V_ADMIT_FAIL_CLOSED" in vc:
        bad, disarms, locks = 0, 0, 0
        for i, r in enumerate(adm):
            if r["type"] == "ADMIT_DISARMED" and r["d"].get("reason") == "input_stale":
                disarms += 1
            if r["type"] == "ADMIT_LOCKED":
                locks += 1
                rest = [x for x in adm[i + 1:] if x["e"] == r["e"]]
                if any(x["type"] in ("EVENT_ADMITTED", "COMMAND_RESULT", "COMMAND_RETRY", "AUTHORITY_ACQUIRED")
                       for x in rest):
                    bad += 1
                    res.fail.append(f"{r['id']}: admitter kept admitting, commanding or acquiring after it locked")
                if not any(x["type"] == "AUTHORITY_LOST" and x["d"].get("reason") == "admit_locked" for x in rest):
                    bad += 1
                    res.fail.append(f"{r['id']}: locked admitter did not give up its gate authority")
        res.checks["V_ADMIT_FAIL_CLOSED"] = ((PASS if bad == 0 else FAIL) if disarms and locks else INCOMPLETE,
                                             f"stale_disarms={disarms} locks={locks} violations={bad}")
    if "V_RETRY_RESOLVED" in vc:
        n, bad = 0, 0
        for i, r in enumerate(adm):
            if r["type"] == "COMMAND_RESULT" and r["d"].get("gate_outcome") == "UNKNOWN":
                n += 1
                cmd = r["d"].get("cmd")
                ok = any(x["type"] == "COMMAND_RETRY" and x["e"] == r["e"] and x["d"].get("cmd") == cmd
                         and x["d"].get("gate_outcome") in ("DUPLICATE", "APPLIED") for x in adm[i + 1:])
                if not ok or cmd not in gate_by_cmd:
                    bad += 1
                    res.fail.append(f"{r['id']}: outcome-unknown command {cmd} not resolved to exactly one gate transition")
        res.checks["V_RETRY_RESOLVED"] = ((PASS if bad == 0 else FAIL) if n else INCOMPLETE,
                                          f"unknown_outcomes={n} unresolved={bad}")


def alarm_rule(res, records):
    """A deliberately provoked provenance alarm must name a transition that
    was published by an earlier gate epoch, and the alarming epoch must come
    up locked and publish no transition."""
    gate = [r for r in records if r["p"] == "rq_gate"]
    alarms = [r for r in gate if r["type"] == "UNPROVENANCED_PUBLICATION"]
    det = f"alarms={len(alarms)}"
    if not alarms:
        res.checks["V_PROVENANCE_ALARM"] = (INCOMPLETE, det + " (alarm not exercised)")
        return
    bad = 0
    if len(alarms) != 1:
        bad += 1
        res.fail.append(f"expected exactly one provenance alarm, found {len(alarms)}")
    for a in alarms:
        tid = a["d"].get("tid")
        if not any(r["type"] == "TRANSITION" and r["e"] < a["e"] and r["d"].get("tid") == tid for r in gate):
            bad += 1
            res.fail.append(f"{a['id']}: alarm names tid {tid}, which no earlier gate epoch published")
        same = [r for r in gate if r["e"] == a["e"]]
        if any(r["type"] in ("TRANSITION", "TRANSITION_RECOVERED", "LEASE_GRANTED") for r in same):
            bad += 1
            res.fail.append(f"{a['id']}: gate epoch {a['e']} kept operating after the provenance alarm")
        if not any(r["type"] == "READY" and r["d"].get("locked") is True for r in same):
            bad += 1
            res.fail.append(f"{a['id']}: gate epoch {a['e']} did not come up locked")
        det += f" tid={tid} epoch={a['e']}"
    res.checks["V_PROVENANCE_ALARM"] = (PASS if bad == 0 else FAIL, det + f" violations={bad}")


def main(argv):
    if len(argv) < 2:
        print("usage: rq_verify.py <capture> [--run RUN | --scenario NAME] [--json]", file=sys.stderr)
        return 2
    want = argv[argv.index("--run") + 1] if "--run" in argv else None
    want_sc = argv[argv.index("--scenario") + 1] if "--scenario" in argv else None
    try:
        with open(argv[1], "r", encoding="utf-8", errors="replace") as fh:
            lines = fh.readlines()
    except OSError as exc:
        print(f"HOST-VERIFY INCOMPLETE: cannot read capture: {exc}")
        return 2
    res, begin = verify(lines, want, want_sc)
    v = res.verdict()
    if "--json" in argv:
        print(json.dumps({"verdict": v, "run": (begin or {}).get("run"), "fail": res.fail,
                          "incomplete": res.incomplete, "notes": res.notes,
                          "checks": {k: list(x) for k, x in res.checks.items()}}, indent=1))
    else:
        print(f"HOST-VERIFY verdict={v} run={(begin or {}).get('run')} scenario={(begin or {}).get('scenario')}")
        for k, (r, d) in res.checks.items():
            print(f"  [{r}] {k}: {d}")
        for m in res.fail:
            print(f"  FAIL: {m}")
        for m in res.incomplete:
            print(f"  INCOMPLETE: {m}")
        for m in res.notes:
            print(f"  note: {m}")
    return EXIT[v]


if __name__ == "__main__":
    sys.exit(main(sys.argv))
