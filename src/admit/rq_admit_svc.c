/*
 * rq_admit — RelayQ synthetic-event admission process (Phase 3B-2, I5).
 *
 * ABSTRACT, NON-DEPLOYABLE SOFTWARE STATE-MACHINE EXERCISE. Admits abstract
 * synthetic events from rq_synth and, once requalified, asks the virtual gate
 * (rq_gate) for the abstract state the latest fresh event calls for.
 *
 *  - IPC: name_attach("relayq_admit"); synchronous MsgSend/MsgReply. Senders
 *    may queue (correction 5): freshness is judged when the event is HANDLED.
 *  - Admission uses the tested core (rq_admit_check / commit / tick):
 *    TAL bounds, future timestamps, age, source, and the persisted watermark.
 *  - Persistence: the candidate watermark is written to an A/B checkpoint in
 *    /dev/shmem BEFORE the event is acknowledged or acted on. On restart the
 *    watermark is restored (replays rejected) and the process must requalify
 *    with K fresh events before it may command. An invalid checkpoint locks.
 *    Scope: process restart only; not durable across a guest reboot.
 *  - Authority: a lease from rq_gate, renewed from a 100 ms timer pulse. A
 *    command whose outcome is unknown (gate unreachable) is retried with the
 *    SAME identity after reconnecting; DUPLICATE proves it was applied, FENCED
 *    means "unknown" and the gate status is consulted before reissuing.
 *
 * Usage: rq_admit --run RUN [--src-id N] [--k N] [--lease-ms N]
 *                 [--allow-uid N]... [--abl-age] [--abl-watermark] [--abl-requal]
 *                 [--test-hooks]   (accept RQ_MSG_TEST_CLOCK: simulated clock regression)
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>
#include "relayq/rq_admit_proto.h"
#include "relayq/rq_core.h"
#include "relayq/rq_gate_proto.h"
#include "relayq/rq_journal.h"

#define TICK_CODE (_PULSE_CODE_MINAVAIL + 1)

static rq_journal_t J;
static rq_admit_t   A;
static char         g_run[48], g_ckpt_path[200];
static int          g_ckpt_fd = -1;
static uint64_t     g_ckpt_gen;
static int          g_ckpt_status;
static uint32_t     g_allow[8];
static int          g_nallow;
static uint32_t     g_lease_ms = 1500;
static uint32_t     g_self;              /* own euid: principal the gate will see */
static int          g_test_hooks;
static uint64_t     g_regress_ns;        /* TEST ONLY: simulated clock regression */

static uint64_t admit_now(void)
{
    uint64_t n = rq_now_ns();
    return n > g_regress_ns ? n - g_regress_ns : 0;
}

static int      g_gate_fd = -1;
static uint64_t g_lease, g_cmd_seq, g_last_renew, g_last_try;
static int      g_gate_state = -1;       /* last known abstract gate state, -1 unknown */
static int      g_last_acq_code = -1;
static uint64_t g_admitted, g_rejected, g_commands, g_auth_losses;
static int32_t  g_retry_code;
static uint64_t g_retry_tid;

static struct {
    int           valid;
    rq_gate_cmd_t c;
    char          evid[64];
} g_pend;

/* ---------------- journal helpers ---------------- */
static void emit(rq_jrec_t *r, char *id, size_t n)
{
    if (rq_jrec_emit(&J, r, id, n) != 0)
        rq_admit_persist_failed(&A);        /* no evidence -> stop acting (fail closed) */
}

static void cmd_str(char *b, size_t n, uint64_t lease, uint64_t seq)
{
    snprintf(b, n, "%" PRIu32 ":%" PRIu64 ":%" PRIu64, g_self, lease, seq);
}

static void key_fields(rq_jrec_t *r, const rq_event_msg_t *m)
{
    rq_jrec_u64(r, "src", m->src_id);
    rq_jrec_u64(r, "src_epoch", m->src_epoch);
    rq_jrec_u64(r, "st", m->st_num);
    rq_jrec_u64(r, "sq", m->sq_num);
    rq_jrec_u64(r, "value", m->value);
    rq_jrec_u64(r, "tal_ms", m->tal_ms);
}

static void wm_fields(rq_jrec_t *r)
{
    rq_jrec_bool(r, "wm_valid", A.wm.valid);
    rq_jrec_u64(r, "wm_epoch", A.wm.src_epoch);
    rq_jrec_u64(r, "wm_st", A.wm.st_num);
    rq_jrec_u64(r, "wm_sq", A.wm.sq_num);
}

static void authority_lost(const char *reason, int code, int err)
{
    if (g_lease) {
        rq_jrec_t r;
        rq_jrec_begin(&r, "AUTHORITY_LOST");
        rq_jrec_u64(&r, "lease", g_lease);
        rq_jrec_str(&r, "reason", reason);
        if (code > 0 && rq_code_name(code)) rq_jrec_str(&r, "code", rq_code_name(code));
        if (err) rq_jrec_i64(&r, "errno", err);
        emit(&r, NULL, 0);
        g_auth_losses++;
    }
    g_lease = 0;
    if (err && g_gate_fd >= 0) { close(g_gate_fd); g_gate_fd = -1; }
}

/* ---------------- gate client ---------------- */
static int gate_status(rq_gate_status_t *s)
{
    memset(s, 0, sizeof *s);
    return g_gate_fd < 0 ? EBADF : devctl(g_gate_fd, DCMD_RQ_STATUS, s, sizeof *s, NULL);
}

static int gate_lease_op(unsigned dcmd, uint64_t *lid, int *code)
{
    rq_gate_lease_t l;
    memset(&l, 0, sizeof l);
    l.version = 1;
    l.req_ms = dcmd == (unsigned)DCMD_RQ_RELEASE ? 0 : g_lease_ms;
    l.lease_id = dcmd == (unsigned)DCMD_RQ_ACQUIRE ? 0 : *lid;
    int e = devctl(g_gate_fd, (int)dcmd, &l, sizeof l, NULL);
    *code = e == EOK ? l.code : -1;
    if (e == EOK && dcmd == (unsigned)DCMD_RQ_ACQUIRE) *lid = l.lease_id;
    return e;
}

static int gate_send(rq_gate_cmd_t *c)
{
    memset(&c->out, 0, sizeof c->out);
    int e = devctl(g_gate_fd, DCMD_RQ_COMMAND, c, sizeof *c, NULL);
    return e;
}

static void resolve_pending(void);

static void gate_connect(uint64_t now, int force)
{
    if (g_lease || A.locked) return;
    if (!force && now - g_last_try < 500 * RQ_NS_PER_MS) return;
    g_last_try = now;
    if (g_gate_fd < 0) g_gate_fd = open(RQ_GATE_PATH, O_RDWR);
    if (g_gate_fd < 0) return;
    uint64_t lid = 0; int code;
    int e = gate_lease_op(DCMD_RQ_ACQUIRE, &lid, &code);
    if (e != EOK) { close(g_gate_fd); g_gate_fd = -1; return; }
    if (code != RQ_OK) {
        if (code != g_last_acq_code) {
            rq_jrec_t r;
            rq_jrec_begin(&r, "AUTHORITY_REJECTED");
            rq_jrec_str(&r, "code", rq_code_name(code) ? rq_code_name(code) : "?");
            emit(&r, NULL, 0);
        }
        g_last_acq_code = code;
        return;
    }
    g_last_acq_code = RQ_OK;
    g_lease = lid; g_cmd_seq = 0; g_last_renew = now;
    rq_gate_status_t s;
    if (gate_status(&s) == EOK) g_gate_state = s.state;
    rq_jrec_t r;
    rq_jrec_begin(&r, "AUTHORITY_ACQUIRED");
    rq_jrec_u64(&r, "lease", lid);
    rq_jrec_u64(&r, "term_ms", g_lease_ms);
    rq_jrec_u64(&r, "gate_epoch", lid >> 32);
    rq_jrec_str(&r, "gate_state", g_gate_state == 1 ? "S1" : "S0");
    emit(&r, NULL, 0);
    if (g_pend.valid) resolve_pending();
}

static void journal_cmd(const char *type, const rq_gate_cmd_t *c, int err, const char *evid)
{
    char cs[80];
    cmd_str(cs, sizeof cs, c->in.lease_id, c->in.seq);
    rq_jrec_t r;
    rq_jrec_begin(&r, type);
    rq_jrec_str(&r, "cmd", cs);
    rq_jrec_str(&r, "op", c->in.op == RQ_OP_TO_S1 ? "TO_S1" : "TO_S0");
    rq_jrec_u64(&r, "lease", c->in.lease_id);
    rq_jrec_u64(&r, "basis_epoch", c->in.src_epoch);
    rq_jrec_u64(&r, "basis_st", c->in.st_num);
    rq_jrec_u64(&r, "basis_sq", c->in.sq_num);
    if (err) {
        rq_jrec_str(&r, "gate_outcome", "UNKNOWN");
        rq_jrec_i64(&r, "errno", err);
    } else {
        rq_jrec_str(&r, "gate_outcome", rq_code_name(c->out.code) ? rq_code_name(c->out.code) : "?");
        if (c->out.tid) rq_jrec_u64(&r, "tid", c->out.tid);
    }
    if (evid && *evid) rq_jrec_ref(&r, evid);
    emit(&r, NULL, 0);
}

static int is_authority_code(int c)
{
    return c == RQ_REJ_NO_AUTHORITY || c == RQ_REJ_LEASE_EXPIRED || c == RQ_REJ_LEASE_MISMATCH ||
           c == RQ_REJ_FENCED || c == RQ_REJ_NOT_OWNER || c == RQ_REJ_LOCKED;
}

/* Returns gate code, or -1 if the outcome is unknown. */
static int issue(const rq_event_msg_t *ev, const char *evid, uint64_t *tid)
{
    rq_gate_cmd_t c;
    memset(&c, 0, sizeof c);
    c.in.type = RQ_MSG_CMD; c.in.version = RQ_PROTO_VERSION;
    c.in.op = ev->value ? RQ_OP_TO_S1 : RQ_OP_TO_S0;
    c.in.lease_id = g_lease; c.in.seq = ++g_cmd_seq;
    c.in.src_id = ev->src_id; c.in.src_epoch = ev->src_epoch;
    c.in.st_num = ev->st_num; c.in.sq_num = ev->sq_num;
    c.in.tal_ms = ev->tal_ms; c.in.gen_ns = ev->gen_ns;   /* basis = the admitted event */
    g_commands++;
    int e = gate_send(&c);
    journal_cmd("COMMAND_RESULT", &c, e, evid);
    if (e != EOK) {
        g_pend.valid = 1; g_pend.c = c;
        snprintf(g_pend.evid, sizeof g_pend.evid, "%s", evid);
        authority_lost("gate_unreachable", 0, e);
        gate_connect(admit_now(), 1);                         /* gate may already be back */
        return g_pend.valid ? -1 : g_retry_code;
    }
    g_gate_state = c.out.state;
    if (is_authority_code(c.out.code)) authority_lost("rejected", c.out.code, 0);
    *tid = c.out.tid;
    return c.out.code;
}

/* Outcome-unknown command: retry the SAME identity first. */
static void resolve_pending(void)
{
    rq_gate_cmd_t c = g_pend.c;
    int e = gate_send(&c);
    if (e != EOK) return;                                      /* still unreachable */
    g_pend.valid = 0;
    journal_cmd("COMMAND_RETRY", &c, 0, g_pend.evid);
    g_retry_code = c.out.code;
    g_retry_tid = c.out.tid;
    rq_gate_status_t s;
    if (gate_status(&s) == EOK) g_gate_state = s.state;      /* gate truth decides what happened */
}

/* ---------------- checkpoint ---------------- */
static int persist(const rq_wm_t *cand)
{
    uint8_t slot[RQ_CKPT_SLOT];
    uint64_t gen = g_ckpt_gen + 1;
    rq_ckpt_encode(cand, gen, slot);
    off_t off = (off_t)((gen % 2) * RQ_CKPT_SLOT);
    if (g_ckpt_fd < 0 || pwrite(g_ckpt_fd, slot, sizeof slot, off) != (ssize_t)sizeof slot)
        return -1;
    g_ckpt_gen = gen;
    return 0;
}

static void recover_ckpt(rq_wm_t *wm, int *locked)
{
    uint8_t buf[RQ_CKPT_FILE + 1];
    ssize_t n = 0;
    int fd = open(g_ckpt_path, O_RDONLY);
    if (fd >= 0) { n = read(fd, buf, sizeof buf); close(fd); }
    else if (errno != ENOENT) n = -1;
    g_ckpt_status = n < 0 ? RQ_RECOVER_INVALID : rq_ckpt_recover(buf, (size_t)n, wm, &g_ckpt_gen);
    *locked = g_ckpt_status == RQ_RECOVER_INVALID;
    if (!*locked) g_ckpt_fd = open(g_ckpt_path, O_RDWR | O_CREAT, 0600);
    if (g_ckpt_fd < 0) *locked = 1;
}

/* ---------------- event handling ---------------- */
static void handle_event(rcvid_t rcvid, const rq_event_msg_t *m, size_t srclen, const struct _msg_info64 *mi)
{
    uint64_t now = admit_now();                                /* handling time (correction 5) */
    rq_event_reply_t rep;
    memset(&rep, 0, sizeof rep);
    struct _client_info ci;
    uint32_t principal = ConnectClientInfo(mi->scoid, &ci, 0) == EOK ? (uint32_t)ci.cred.euid : UINT32_MAX;
    int allowed = 0;
    for (int i = 0; i < g_nallow; i++) if (g_allow[i] == principal) allowed = 1;
    int code;
    if (srclen != sizeof *m) code = RQ_REJ_BAD_SIZE;
    else if (m->version != 1) code = RQ_REJ_BAD_VERSION;
    else if (m->value > 1) code = RQ_REJ_BAD_ENUM;
    else if (m->rsv0 || m->rsv1 || m->rsv2) code = RQ_REJ_BAD_RESERVED;
    else if (!allowed) code = RQ_REJ_PRINCIPAL;
    else code = RQ_OK;

    /* age of the event as the sender claims it; saturated to +/-(2^53-1) so a
     * hostile timestamp can never produce a journal integer JavaScript cannot hold */
    int64_t age_us = (int64_t)(now / 1000u) - (int64_t)(m->gen_ns / 1000u);
    const int64_t js_max = 9007199254740991LL;
    if (age_us > js_max) age_us = js_max;
    if (age_us < -js_max) age_us = -js_max;
    rq_wm_t cand;
    if (code == RQ_OK) {
        rq_evkey_t k = { m->src_id, m->src_epoch, m->st_num, m->sq_num, m->tal_ms, m->gen_ns };
        code = rq_admit_check(&A, &k, now, &cand);
    }
    char evid[64] = "";
    if (code == RQ_OK) {
        if (persist(&cand) != 0) {                             /* watermark first, then act */
            rq_admit_persist_failed(&A);
            code = RQ_REJ_LOCKED;
        }
    }
    if (code == RQ_OK) {
        int was_armed = A.armed;
        code = rq_admit_commit(&A, &cand, now, m->tal_ms);
        g_admitted++;
        rq_jrec_t r;
        rq_jrec_begin(&r, "EVENT_ADMITTED");
        key_fields(&r, m);
        rq_jrec_i64(&r, "age_us", age_us);
        rq_jrec_str(&r, "result", rq_code_name(code));
        rq_jrec_bool(&r, "armed", A.armed);
        rq_jrec_u64(&r, "accepted_since_start", A.accepted_since_start);
        rq_jrec_u64(&r, "k", A.k_required);
        rq_jrec_u64(&r, "ckpt_gen", g_ckpt_gen);
        emit(&r, evid, sizeof evid);
        if (!was_armed && A.armed) {
            rq_jrec_begin(&r, "ADMIT_ARMED");
            rq_jrec_u64(&r, "accepted_since_start", A.accepted_since_start);
            rq_jrec_ref(&r, evid);
            emit(&r, NULL, 0);
        }
        if (A.armed && !A.locked && code == RQ_ACC_OK && (int)m->value != g_gate_state) {
            if (!g_lease) gate_connect(now, 1);
            if (g_lease) {
                uint64_t tid = 0;
                rep.gate_code = issue(m, evid, &tid);
                rep.tid = tid ? tid : (rep.gate_code == RQ_DUPLICATE ? g_retry_tid : 0);
            } else {
                rq_jrec_begin(&r, "COMMAND_SUPPRESSED");
                rq_jrec_str(&r, "reason", "no_authority");
                rq_jrec_ref(&r, evid);
                emit(&r, NULL, 0);
                rep.gate_code = RQ_REJ_NO_AUTHORITY;
            }
        }
    } else {
        g_rejected++;
        rq_jrec_t r;
        rq_jrec_begin(&r, "EVENT_REJECTED");
        if (srclen == sizeof *m) { key_fields(&r, m); rq_jrec_i64(&r, "age_us", age_us); }
        rq_jrec_u64(&r, "msg_bytes", srclen);
        rq_jrec_str(&r, "code", rq_code_name(code));
        rq_jrec_u64(&r, "sender_principal", principal);
        wm_fields(&r);
        emit(&r, NULL, 0);
    }
    rep.code = code;
    rep.armed = A.armed;
    rep.locked = A.locked;
    rep.accepted_since_start = A.accepted_since_start;
    MsgReply(rcvid, EOK, &rep, sizeof rep);
}

static void tick(void)
{
    uint64_t now = admit_now();
    if (rq_admit_tick(&A, now)) {
        rq_jrec_t r;
        rq_jrec_begin(&r, A.locked ? "ADMIT_LOCKED" : "ADMIT_DISARMED");
        rq_jrec_str(&r, "reason", A.locked ? "clock_regression" : "input_stale");
        emit(&r, NULL, 0);
    }
    if (A.locked && g_lease) {                       /* fail closed: give the authority back */
        uint64_t lid = g_lease; int code;
        (void)gate_lease_op(DCMD_RQ_RELEASE, &lid, &code);
        authority_lost("admit_locked", 0, 0);
        return;
    }
    if (g_lease && now - g_last_renew >= (uint64_t)g_lease_ms * RQ_NS_PER_MS / 3) {
        int code;
        uint64_t lid = g_lease;
        int e = gate_lease_op(DCMD_RQ_RENEW, &lid, &code);
        if (e != EOK) authority_lost("gate_unreachable", 0, e);
        else if (code != RQ_OK) authority_lost("renew_rejected", code, 0);
        else g_last_renew = now;
    }
    if (!g_lease) gate_connect(now, 0);
    else if (g_pend.valid) resolve_pending();
}

int main(int argc, char **argv)
{
    uint32_t src = 7, k = 3;
    rq_admit_policy_t pol = { false, false, false };
    char abl[64] = "";
    const char *run = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--run") && i + 1 < argc) run = argv[++i];
        else if (!strcmp(argv[i], "--src-id") && i + 1 < argc) src = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--k") && i + 1 < argc) k = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--lease-ms") && i + 1 < argc) g_lease_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--allow-uid") && i + 1 < argc && g_nallow < 8) g_allow[g_nallow++] = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--abl-age")) { pol.abl_age = true; strcat(abl, abl[0] ? ",abl_age" : "abl_age"); }
        else if (!strcmp(argv[i], "--abl-watermark")) { pol.abl_watermark = true; strcat(abl, abl[0] ? ",abl_watermark" : "abl_watermark"); }
        else if (!strcmp(argv[i], "--abl-requal")) { pol.abl_requal = true; strcat(abl, abl[0] ? ",abl_requal" : "abl_requal"); }
        else if (!strcmp(argv[i], "--test-hooks")) g_test_hooks = 1;
        else { fprintf(stderr, "rq_admit: bad argument %s\n", argv[i]); return 2; }
    }
    if (!run || strlen(run) >= sizeof g_run) { fprintf(stderr, "usage: rq_admit --run RUN ...\n"); return 2; }
    if (g_nallow == 0) g_allow[g_nallow++] = 0;
    strcpy(g_run, run);
    g_self = (uint32_t)geteuid();
    setvbuf(stdout, NULL, _IONBF, 0);
    if (rq_journal_open(&J, "/dev/shmem", "rq_admit", run, abl, 1) != 0) {
        fprintf(stderr, "rq_admit: journal open failed; refusing to run\n");
        return 3;
    }
    snprintf(g_ckpt_path, sizeof g_ckpt_path, "/dev/shmem/rq-%s-rq_admit.ckpt", run);
    rq_wm_t wm; int locked;
    memset(&wm, 0, sizeof wm);
    recover_ckpt(&wm, &locked);
    rq_admit_init(&A, src, k, g_ckpt_status == RQ_RECOVER_OK ? &wm : NULL, locked, &pol);
    rq_jrec_t r;
    rq_jrec_begin(&r, "PROC_START");
    rq_jrec_str(&r, "role", "admit");
    rq_jrec_u64(&r, "epoch", J.epoch);
    rq_jrec_u64(&r, "src", src);
    rq_jrec_u64(&r, "k", A.k_required);
    rq_jrec_u64(&r, "lease_ms", g_lease_ms);
    rq_jrec_bool(&r, "test_hooks", g_test_hooks);
    rq_jrec_str(&r, "model", "abstract synthetic events; not a protection device");
    emit(&r, NULL, 0);
    rq_jrec_begin(&r, "ADMIT_RECOVERY");
    rq_jrec_str(&r, "status", rq_code_name(g_ckpt_status));
    rq_jrec_u64(&r, "ckpt_gen", g_ckpt_gen);
    wm_fields(&r);
    rq_jrec_bool(&r, "locked", A.locked);
    rq_jrec_bool(&r, "armed", A.armed);
    rq_jrec_str(&r, "scope", "process-restart; /dev/shmem not durable across guest reboot");
    emit(&r, NULL, 0);

    name_attach_t *att = name_attach(NULL, RQ_ADMIT_NAME, 0);
    int coid = att ? ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0) : -1;
    timer_t tmr;
    int tok = 0;
    if (coid != -1) {
        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, TICK_CODE, 0);
        struct itimerspec its = { { 0, 100000000 }, { 0, 100000000 } };
        tok = timer_create(CLOCK_MONOTONIC, &ev, &tmr) == 0 && timer_settime(tmr, 0, &its, NULL) == 0;
    }
    gate_connect(admit_now(), 1);
    rq_jrec_begin(&r, "READY");
    rq_jrec_str(&r, "name", RQ_ADMIT_NAME);
    rq_jrec_bool(&r, "attached", att != NULL);
    rq_jrec_bool(&r, "tick_timer", tok);
    rq_jrec_bool(&r, "authority", g_lease != 0);
    emit(&r, NULL, 0);
    if (!att || !tok) return 4;

    union { struct _pulse pulse; uint16_t type; rq_event_msg_t ev; rq_admit_status_req_t st; char raw[256]; } buf;
    struct _msg_info64 mi;
    for (;;) {
        rcvid_t rcvid = MsgReceive(att->chid, &buf, sizeof buf, &mi);
        if (rcvid == -1) { if (errno == EINTR) continue; break; }
        if (rcvid == 0) {
            if (buf.pulse.code == TICK_CODE) tick();
            else if (buf.pulse.code == _PULSE_CODE_DISCONNECT) ConnectDetach(buf.pulse.scoid);
            continue;
        }
        if (mi.srcmsglen < 4) { MsgError(rcvid, EBADMSG); continue; }
        if (buf.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (buf.type == RQ_MSG_EVENT) { handle_event(rcvid, &buf.ev, (size_t)mi.srcmsglen, &mi); continue; }
        if (buf.type == RQ_MSG_TEST_CLOCK && g_test_hooks && mi.srcmsglen == sizeof(rq_admit_test_clock_t)) {
            const rq_admit_test_clock_t *tc = (const rq_admit_test_clock_t *)&buf;
            if (tc->version != 1 || tc->regress_ms == 0 || tc->regress_ms > 60000) { MsgError(rcvid, EINVAL); continue; }
            g_regress_ns += (uint64_t)tc->regress_ms * RQ_NS_PER_MS;
            rq_jrec_t r;
            rq_jrec_begin(&r, "TEST_HOOK_ARMED");
            rq_jrec_str(&r, "hook", "clock_regression");
            rq_jrec_u64(&r, "regress_ms", tc->regress_ms);
            emit(&r, NULL, 0);
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (buf.type == RQ_MSG_ADMIT_STATUS && mi.srcmsglen == sizeof(rq_admit_status_req_t)) {
            rq_admit_status_t s;
            memset(&s, 0, sizeof s);
            s.armed = A.armed; s.locked = A.locked; s.lease_held = g_lease != 0; s.wm_valid = A.wm.valid;
            s.epoch = J.epoch; s.accepted_since_start = A.accepted_since_start; s.k_required = A.k_required;
            s.wm_epoch = A.wm.src_epoch; s.wm_st = A.wm.st_num; s.wm_sq = A.wm.sq_num;
            s.ckpt_status = (uint32_t)g_ckpt_status; s.lease_id = g_lease;
            s.admitted = g_admitted; s.rejected = g_rejected; s.commands = g_commands;
            s.authority_losses = g_auth_losses; s.last_retry_code = g_retry_code; s.last_retry_tid = g_retry_tid;
            MsgReply(rcvid, EOK, &s, sizeof s);
            continue;
        }
        MsgError(rcvid, ENOSYS);
    }
    return 0;
}
