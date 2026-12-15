/*
 * rq_gate — RelayQ native gate service (Phase 3B-1: increments I3 + I4).
 *
 * ABSTRACT, NON-DEPLOYABLE SOFTWARE STATE-MACHINE EXERCISE. The gate owns one
 * abstract state (S0/S1). It changes it only for a validated command that
 * carries a live, connection-bound virtual authority (lease). No physical
 * interface, electrical parameter or protection logic exists here.
 *
 * Built on the tested pure core (src/core) and journal (src/common).
 *   - Resource manager at /dev/relayq/gate (single-threaded dispatch loop).
 *   - Identity: connection = per-OCB token (never reused); principal = euid
 *     from ConnectClientInfo(). The principal is captured at GRANT and checked
 *     again on every later use (a credential change on the same connection
 *     does not carry authority).
 *   - Expiry: a CLOCK_MONOTONIC timer delivers a pulse into the dispatch loop
 *     that retires the lease and journals it. Authorisation also checks the
 *     deadline inline, so correctness does not depend on pulse latency.
 *   - Commit order: decide -> WAL append (single write) -> in-memory commit ->
 *     journal (file, then console) -> reply. On restart the WAL is folded and
 *     committed-but-unpublished transitions are re-emitted once as
 *     TRANSITION_RECOVERED with WAL provenance (correction 2).
 *
 * Usage: rq_gate --run RUN [--dir /dev/shmem] [--allow-uid N]... [--test-hooks]
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct gate_ocb;
#define IOFUNC_OCB_T struct gate_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include "relayq/rq_core.h"
#include "relayq/rq_gate_proto.h"
#include "relayq/rq_journal.h"

struct gate_ocb {
    iofunc_ocb_t hdr;          /* must be first */
    uint64_t     conn_id;      /* unique per open, never reused in this epoch */
};

static rq_gate_t    G;
static rq_journal_t J;
static int          g_wal_fd = -1;
static uint32_t     g_allow[8];
static int          g_nallow;
static int          g_test_hooks;
static uint32_t     g_hook;
static uint64_t     g_conn_ctr;
static timer_t      g_timer;
static int          g_timer_ok;
static uint32_t     g_expiries, g_revocations, g_recovered, g_unprov, g_recovery_status;

/* ---------------- helpers ---------------- */
static void cmd_str(char *b, size_t n, const rq_cmdid_t *id)
{
    snprintf(b, n, "%" PRIu32 ":%" PRIu64 ":%" PRIu64, id->principal, id->session, id->seq);
}

static void emit(rq_jrec_t *r)
{
    /* Evidence integrity: if the journal cannot be written, stop serving
     * state changes (fail closed) rather than act without a record. */
    if (rq_jrec_emit(&J, r, NULL, 0) != 0)
        G.locked = true;
}

static rq_conn_t conn_of(resmgr_context_t *ctp, struct gate_ocb *ocb)
{
    struct _client_info ci;
    rq_conn_t c = { ocb->conn_id, UINT32_MAX };
    if (ConnectClientInfo(ctp->info.scoid, &ci, 0) == EOK)
        c.principal = (uint32_t)ci.cred.euid;
    return c;
}

static int principal_allowed(uint32_t p)
{
    for (int i = 0; i < g_nallow; i++) if (g_allow[i] == p) return 1;
    return 0;
}

static void arm_timer(uint64_t now)
{
    if (!g_timer_ok) return;
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    if (G.lease.held) {
        uint64_t d = G.lease.expires_ns > now ? G.lease.expires_ns - now : 1;
        its.it_value.tv_sec = (time_t)(d / 1000000000ull);
        its.it_value.tv_nsec = (long)(d % 1000000000ull);
    }
    timer_settime(g_timer, 0, &its, NULL);     /* zero value disarms */
}

static void lease_event(const char *type, const char *via, uint64_t lease, rq_conn_t c, int code, uint32_t term)
{
    rq_jrec_t r;
    rq_jrec_begin(&r, type);
    rq_jrec_u64(&r, "lease", lease);
    rq_jrec_u64(&r, "conn", c.conn);
    rq_jrec_u64(&r, "principal", c.principal);
    if (via) rq_jrec_str(&r, "via", via);
    if (code) rq_jrec_str(&r, "code", rq_code_name(code));
    if (term) rq_jrec_u64(&r, "term_ms", term);
    emit(&r);
}

/* ---------------- expiry pulse ---------------- */
static int expiry_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    uint64_t now = rq_now_ns();
    rq_conn_t holder = G.lease.holder;
    uint64_t lease = G.lease.lease_id;
    if (rq_lease_poll_expiry(&G.lease, now)) {
        g_expiries++;
        lease_event("LEASE_EXPIRED", "pulse", lease, holder, 0, 0);
    } else if (G.lease.held) {
        arm_timer(now);                       /* early or stale timer: re-arm */
    }
    return 0;
}

/* ---------------- io handlers ---------------- */
static int gate_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    static char buf[256];
    int n = snprintf(buf, sizeof buf,
        "state=S%d epoch=%" PRIu32 " transitions=%" PRIu64 " wal_seq=%" PRIu64 " locked=%d lease=%s\n",
        (int)G.state, G.epoch, G.transitions, G.wal_seq, (int)G.locked, G.lease.held ? "held" : "none");
    off_t off = ocb->hdr.offset;
    size_t nb = off >= n ? 0 : (size_t)(n - off);
    if (nb > msg->i.nbytes) nb = msg->i.nbytes;
    _IO_SET_READ_NBYTES(ctp, nb);
    if (nb == 0) return _RESMGR_NPARTS(0);
    SETIOV(ctp->iov, buf + off, nb);
    ocb->hdr.offset += (off_t)nb;
    return _RESMGR_NPARTS(1);
}

static int do_command(resmgr_context_t *ctp, struct gate_ocb *ocb, rq_gate_cmd_t *d)
{
    uint64_t now = rq_now_ns();                /* freshness judged at handling time */
    rq_conn_t c = conn_of(ctp, ocb);
    rq_wire_cmd_t cmd;
    rq_decision_t dec;
    memset(&dec, 0, sizeof dec);
    static const uint8_t zero[sizeof d->out];
    int code = memcmp(&d->out, zero, sizeof d->out) ? RQ_REJ_BAD_RESERVED
                                                    : rq_wire_cmd_validate(&d->in, sizeof d->in, &cmd);
    if (code == RQ_OK) {
        code = rq_gate_decide(&G, c, &cmd, now, &dec);
        if (code == RQ_APPLIED || code == RQ_NOOP_ALREADY) {
            rq_wal_rec_t wr;
            uint8_t buf[RQ_WAL_REC];
            rq_wal_from_decision(&G, &dec, &wr);
            rq_wal_encode(&wr, buf);
            if (g_wal_fd < 0 || write(g_wal_fd, buf, sizeof buf) != (ssize_t)sizeof buf) {
                G.locked = true;               /* cannot commit durably: fail closed */
                code = RQ_ERR_INTERNAL;
            } else {
                if (g_hook == RQ_HOOK_CRASH_AFTER_COMMIT && code == RQ_APPLIED)
                    _exit(99);                 /* TEST HOOK: committed, nothing published */
                rq_gate_commit(&G, &dec);
                if (code == RQ_APPLIED) {
                    char cs[80];
                    cmd_str(cs, sizeof cs, &dec.id);
                    rq_jrec_t r;
                    rq_jrec_begin(&r, "TRANSITION");
                    rq_jrec_u64(&r, "tid", dec.tid);
                    rq_jrec_str(&r, "cmd", cs);
                    rq_jrec_str(&r, "op", dec.op == RQ_OP_TO_S1 ? "TO_S1" : "TO_S0");
                    rq_jrec_str(&r, "from", dec.from == RQ_S1 ? "S1" : "S0");
                    rq_jrec_str(&r, "to", dec.to == RQ_S1 ? "S1" : "S0");
                    rq_jrec_u64(&r, "lease", cmd.lease_id);
                    rq_jrec_u64(&r, "conn", c.conn);
                    rq_jrec_u64(&r, "transitions", G.transitions);
                    rq_jrec_u64(&r, "basis_src", cmd.src_id);
                    rq_jrec_u64(&r, "basis_epoch", cmd.src_epoch);
                    rq_jrec_u64(&r, "basis_st", cmd.st_num);
                    rq_jrec_u64(&r, "basis_sq", cmd.sq_num);
                    rq_jrec_u64(&r, "basis_tal_ms", cmd.tal_ms);
                    rq_jrec_u64(&r, "basis_age_us", (now - cmd.gen_ns) / 1000u);   /* gen <= now: checked by decide */
                    if (g_hook == RQ_HOOK_CRASH_AFTER_JOURNAL_FILE)
                        J.crash_after_file = 1;     /* TEST HOOK: TRANSITION reaches the file, not the console */
                    emit(&r);
                }
            }
        }
    }
    /* OUTCOME for every command (accepted or rejected) */
    char cs[80];
    rq_cmdid_t id = { c.principal, d->in.lease_id, d->in.seq };
    cmd_str(cs, sizeof cs, &id);
    rq_jrec_t r;
    rq_jrec_begin(&r, "OUTCOME");
    rq_jrec_str(&r, "cmd", cs);
    rq_jrec_str(&r, "outcome", rq_code_name(code) ? rq_code_name(code) : "ERR_INTERNAL");
    if (code == RQ_APPLIED || code == RQ_DUPLICATE) rq_jrec_u64(&r, "tid", dec.tid);
    if (code == RQ_DUPLICATE) rq_jrec_str(&r, "orig", rq_code_name(dec.orig_outcome));
    rq_jrec_u64(&r, "conn", c.conn);
    emit(&r);

    memset(&d->out, 0, sizeof d->out);
    d->out.code = code;
    d->out.orig_outcome = dec.orig_outcome;
    d->out.tid = dec.tid;
    d->out.state = (uint8_t)G.state;
    d->out.transitions = G.transitions;
    return EOK;
}

static int gate_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    if (st != _RESMGR_DEFAULT) return st;
    unsigned dcmd = (unsigned)msg->i.dcmd;
    size_t want;
    int inbound = 1, mutating = 1;
    switch (dcmd) {
    case (unsigned)DCMD_RQ_STATUS:   want = sizeof(rq_gate_status_t); inbound = 0; mutating = 0; break;
    case (unsigned)DCMD_RQ_ACQUIRE:
    case (unsigned)DCMD_RQ_RENEW:
    case (unsigned)DCMD_RQ_RELEASE:  want = sizeof(rq_gate_lease_t); break;
    case (unsigned)DCMD_RQ_COMMAND:  want = sizeof(rq_gate_cmd_t); break;
    case (unsigned)DCMD_RQ_TEST_ARM: want = sizeof(rq_gate_hook_t); break;
    default: return ENOSYS;
    }
    if (msg->i.nbytes != want) return EINVAL;
    if (inbound && (ctp->info.srcmsglen < 0 || (size_t)ctp->info.srcmsglen != sizeof(msg->i) + want)) return EINVAL;
    if (mutating && !(ocb->hdr.ioflag & _IO_FLAG_WR)) return EPERM;
    void *data = _DEVCTL_DATA(msg->i);
    uint64_t now = rq_now_ns();

    if (dcmd == (unsigned)DCMD_RQ_STATUS) {
        rq_gate_status_t s;
        memset(&s, 0, sizeof s);
        s.version = 1;
        s.state = (uint8_t)G.state;
        s.locked = G.locked;
        s.lease_held = G.lease.held && now < G.lease.expires_ns;
        s.epoch = G.epoch;
        s.wal_seq = G.wal_seq;
        s.transitions = G.transitions;
        s.lease_id = s.lease_held ? G.lease.lease_id : 0;
        s.expires_in_ms = s.lease_held ? (G.lease.expires_ns - now) / RQ_NS_PER_MS : 0;
        s.expiries_by_pulse = g_expiries;
        s.revocations_on_close = g_revocations;
        s.recovered_unpublished = g_recovered;
        s.unprovenanced = g_unprov;
        s.recovery_status = g_recovery_status;
        memcpy(data, &s, sizeof s);
    } else if (dcmd == (unsigned)DCMD_RQ_COMMAND) {
        rq_gate_cmd_t d;
        memcpy(&d, data, sizeof d);
        do_command(ctp, ocb, &d);
        memcpy(data, &d, sizeof d);
    } else if (dcmd == (unsigned)DCMD_RQ_TEST_ARM) {
        rq_gate_hook_t h;
        memcpy(&h, data, sizeof h);
        if (!g_test_hooks) return EPERM;
        if (h.version != 1 || h.rsv || h.hook > RQ_HOOK_CRASH_AFTER_JOURNAL_FILE) return EINVAL;
        g_hook = h.hook;
        rq_jrec_t r;
        rq_jrec_begin(&r, "TEST_HOOK_ARMED");
        rq_jrec_str(&r, "hook", h.hook == RQ_HOOK_CRASH_AFTER_COMMIT ? "crash_after_commit" :
                               h.hook == RQ_HOOK_CRASH_AFTER_JOURNAL_FILE ? "crash_after_journal_file" : "none");
        emit(&r);
        return EOK;
    } else {
        rq_gate_lease_t l;
        memcpy(&l, data, sizeof l);
        rq_conn_t c = conn_of(ctp, ocb);
        int code;
        if (l.version != 1 || l.rsv || l.code || l.rsv2 || l.expires_in_ms ||
            (dcmd == (unsigned)DCMD_RQ_ACQUIRE && l.lease_id) ||
            (dcmd == (unsigned)DCMD_RQ_RELEASE && l.req_ms)) {
            code = RQ_REJ_BAD_RESERVED;
        } else if (G.locked) {
            code = RQ_REJ_LOCKED;
        } else if (dcmd == (unsigned)DCMD_RQ_ACQUIRE) {
            if (!principal_allowed(c.principal)) {
                code = RQ_REJ_PRINCIPAL;
            } else {
                int exp_prev = 0;
                uint64_t prev = G.lease.lease_id;
                rq_conn_t prev_holder = G.lease.holder;
                code = rq_gate_acquire(&G, c, l.req_ms, now, &l.lease_id, &exp_prev);
                if (exp_prev) lease_event("LEASE_EXPIRED", "acquire", prev, prev_holder, 0, 0);
            }
            if (code == RQ_OK) {
                lease_event("LEASE_GRANTED", NULL, l.lease_id, c, 0, l.req_ms);
                arm_timer(now);
            }
        } else if (dcmd == (unsigned)DCMD_RQ_RENEW) {
            code = rq_lease_renew(&G.lease, c, l.lease_id, l.req_ms, now);
            if (code == RQ_OK) { lease_event("LEASE_RENEWED", NULL, l.lease_id, c, 0, l.req_ms); arm_timer(now); }
            else if (code == RQ_REJ_LEASE_EXPIRED) lease_event("LEASE_EXPIRED", "renew", l.lease_id, c, 0, 0);
        } else {
            code = rq_lease_release(&G.lease, c, l.lease_id);
            if (code == RQ_OK) { lease_event("LEASE_RELEASED", NULL, l.lease_id, c, 0, 0); arm_timer(now); }
        }
        if (code != RQ_OK && code != RQ_REJ_LEASE_EXPIRED)
            lease_event("LEASE_REJECTED", dcmd == (unsigned)DCMD_RQ_ACQUIRE ? "acquire" :
                        dcmd == (unsigned)DCMD_RQ_RENEW ? "renew" : "release", l.lease_id, c, code, 0);
        l.code = code;
        l.expires_in_ms = (code == RQ_OK && G.lease.held) ? (G.lease.expires_ns - now) / RQ_NS_PER_MS : 0;
        if (dcmd == (unsigned)DCMD_RQ_ACQUIRE && code != RQ_OK) l.lease_id = 0;
        memcpy(data, &l, sizeof l);
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = (uint32_t)want;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + want);
}

static int gate_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    if (G.lease.held && G.lease.holder.conn == ocb->conn_id) {
        rq_conn_t h = G.lease.holder;
        uint64_t lease = G.lease.lease_id;
        int expired = rq_now_ns() >= G.lease.expires_ns;
        rq_lease_on_close(&G.lease, h);
        if (!expired) {
            g_revocations++;
            lease_event("LEASE_REVOKED_CLOSE", NULL, lease, h, 0, 0);
        } else {
            g_expiries++;
            lease_event("LEASE_EXPIRED", "close", lease, h, 0, 0);
        }
        arm_timer(rq_now_ns());
    }
    return iofunc_close_ocb_default(ctp, reserved, &ocb->hdr);
}

static IOFUNC_OCB_T *gate_ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    (void)ctp; (void)attr;
    struct gate_ocb *o = calloc(1, sizeof *o);
    if (o) o->conn_id = ++g_conn_ctr;
    return o;
}

static void gate_ocb_free(IOFUNC_OCB_T *o) { free(o); }

/* ---------------- recovery ---------------- */
typedef struct { rq_wal_rec_t *v; size_t n, cap; } recs_t;

static void visit(void *ctx, const rq_wal_rec_t *r)
{
    recs_t *rs = ctx;
    if (r->outcome == RQ_APPLIED && rs->n < rs->cap) rs->v[rs->n++] = *r;
}

static uint8_t *slurp(const char *path, size_t *len, int *err)
{
    *len = 0; *err = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { *err = errno == ENOENT ? 0 : errno; return NULL; }
    size_t cap = 4096, n = 0;
    uint8_t *b = malloc(cap);
    for (;;) {
        if (n == cap) { cap *= 2; uint8_t *nb = realloc(b, cap); if (!nb) { free(b); close(fd); *err = ENOMEM; return NULL; } b = nb; }
        ssize_t k = read(fd, b + n, cap - n);
        if (k < 0) { *err = errno; free(b); close(fd); return NULL; }
        if (k == 0) break;
        n += (size_t)k;
    }
    close(fd);
    *len = n;
    return b;
}

/* tids already published in this gate's own journal (complete lines only) */
static size_t published_tids(const char *path, uint64_t *out, size_t cap)
{
    size_t len; int err;
    uint8_t *b = slurp(path, &len, &err);
    size_t k = 0;
    if (!b) return 0;
    char *p = (char *)b, *end = p + len;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) break;                       /* torn final line: not evidence */
        *nl = '\0';
        if ((strstr(p, "\"type\":\"TRANSITION\"") || strstr(p, "\"type\":\"TRANSITION_RECOVERED\"")) && k < cap) {
            char *t = strstr(p, "\"tid\":");
            if (t) out[k++] = strtoull(t + 6, NULL, 10);
        }
        p = nl + 1;
    }
    free(b);
    return k;
}

static int recover(const char *dir, const char *run)
{
    char walp[200], jp[220];
    snprintf(walp, sizeof walp, "%s/rq-%s-rq_gate.wal", dir, run);
    snprintf(jp, sizeof jp, "%s.jsonl", J.base);
    size_t len; int err;
    uint8_t *wal = slurp(walp, &len, &err);
    rq_recover_info_t info;
    recs_t rs = { NULL, 0, len / RQ_WAL_REC + 1 };
    rs.v = calloc(rs.cap, sizeof *rs.v);
    rq_gate_policy_t pol = { false, false, false, false };
    if (err || !rs.v) {
        rq_gate_init(&G, J.epoch, &pol);
        G.locked = true;
        memset(&info, 0, sizeof info);
        info.status = RQ_RECOVER_INVALID;
        snprintf(info.why, sizeof info.why, "wal unreadable errno=%d", err);
    } else {
        rq_gate_recover(&G, wal, len, J.epoch, &pol, &info, visit, &rs);
    }
    g_recovery_status = (uint32_t)info.status;
    if (info.status == RQ_RECOVER_TORN_TAIL)    /* keep appends record-aligned */
        if (truncate(walp, (off_t)(info.records * RQ_WAL_REC)) != 0) { G.locked = true; snprintf(info.why, sizeof info.why, "tail truncate failed errno=%d", errno); }

    rq_jrec_t r;
    rq_jrec_begin(&r, "RECOVERY");
    rq_jrec_str(&r, "status", rq_code_name(info.status));
    rq_jrec_u64(&r, "records", info.records);
    rq_jrec_u64(&r, "discarded_bytes", info.discarded_bytes);
    rq_jrec_u64(&r, "max_wal_epoch", info.max_epoch);
    rq_jrec_str(&r, "why", info.why);
    rq_jrec_str(&r, "state", G.state == RQ_S1 ? "S1" : "S0");
    rq_jrec_u64(&r, "transitions", G.transitions);
    rq_jrec_bool(&r, "locked", G.locked);
    rq_jrec_str(&r, "scope", "process-restart; /dev/shmem not durable across guest reboot");
    emit(&r);

    if (!G.locked) {
        /* reconciliation: committed (WAL) vs published (journal) */
        uint64_t *committed = calloc(rs.n + 1, sizeof *committed);
        uint64_t *pub = calloc(4096, sizeof *pub);
        uint64_t *missing = calloc(rs.n + 1, sizeof *missing);
        size_t np = published_tids(jp, pub, 4096), nm = 0;
        for (size_t i = 0; i < rs.n; i++) committed[i] = rs.v[i].wal_seq;
        size_t orphans = rq_reconcile(committed, rs.n, pub, np, missing, &nm);
        for (size_t i = 0; i < nm; i++) {
            const rq_wal_rec_t *w = NULL;
            for (size_t k = 0; k < rs.n; k++) if (rs.v[k].wal_seq == missing[i]) w = &rs.v[k];
            if (!w) continue;
            uint8_t enc[RQ_WAL_REC];
            rq_wal_encode(w, enc);
            uint32_t crc = (uint32_t)enc[60] | (uint32_t)enc[61] << 8 | (uint32_t)enc[62] << 16 | (uint32_t)enc[63] << 24;
            char cs[80], prov[128];
            cmd_str(cs, sizeof cs, &w->id);
            snprintf(prov, sizeof prov, "{\"source\":\"wal\",\"wal_seq\":%" PRIu64 ",\"crc\":\"0x%08" PRIx32 "\",\"epoch\":%" PRIu32 "}",
                     w->wal_seq, crc, w->epoch);
            rq_jrec_begin(&r, "TRANSITION_RECOVERED");
            rq_jrec_u64(&r, "tid", w->wal_seq);
            rq_jrec_str(&r, "cmd", cs);
            rq_jrec_str(&r, "op", w->op == RQ_OP_TO_S1 ? "TO_S1" : "TO_S0");
            rq_jrec_str(&r, "from", w->from == RQ_S1 ? "S1" : "S0");
            rq_jrec_str(&r, "to", w->to == RQ_S1 ? "S1" : "S0");
            rq_jrec_u64(&r, "transitions", w->transitions_after);
            rq_jrec_raw(&r, "prov", prov);
            emit(&r);
            g_recovered++;
        }
        if (orphans) {
            for (size_t i = 0; i < np; i++) {
                int found = 0;
                for (size_t k = 0; k < rs.n; k++) if (committed[k] == pub[i]) found = 1;
                if (found) continue;
                rq_jrec_begin(&r, "UNPROVENANCED_PUBLICATION");
                rq_jrec_u64(&r, "tid", pub[i]);
                emit(&r);
            }
            g_unprov = (uint32_t)orphans;
            G.locked = true;                  /* evidence and WAL disagree: fail closed */
        }
        free(committed); free(pub); free(missing);
    }
    free(rs.v);
    free(wal);
    g_wal_fd = open(walp, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (g_wal_fd < 0) G.locked = true;
    return 0;
}

/* ---------------- main ---------------- */
int main(int argc, char **argv)
{
    const char *run = NULL, *dir = "/dev/shmem";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--run") && i + 1 < argc) run = argv[++i];
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--allow-uid") && i + 1 < argc && g_nallow < 8) g_allow[g_nallow++] = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--test-hooks")) g_test_hooks = 1;
        else { fprintf(stderr, "rq_gate: bad argument %s\n", argv[i]); return 2; }
    }
    if (!run) { fprintf(stderr, "usage: rq_gate --run RUN [--dir D] [--allow-uid N]... [--test-hooks]\n"); return 2; }
    if (g_nallow == 0) g_allow[g_nallow++] = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (rq_journal_open(&J, dir, "rq_gate", run, "", 1) != 0) {
        fprintf(stderr, "rq_gate: journal open failed at %s errno=%d; refusing to serve\n",
                J.err_stage ? J.err_stage : "args", J.err_no);
        return 3;
    }
    {
        rq_jrec_t r;
        char allow[64] = "";
        size_t al = 0;
        for (int i = 0; i < g_nallow; i++) al += (size_t)snprintf(allow + al, sizeof allow - al, "%s%" PRIu32, i ? "," : "", g_allow[i]);
        rq_jrec_begin(&r, "PROC_START");
        rq_jrec_str(&r, "role", "gate");
        rq_jrec_u64(&r, "epoch", J.epoch);
        rq_jrec_bool(&r, "test_hooks", g_test_hooks);
        rq_jrec_str(&r, "allow_uids", allow);
        rq_jrec_str(&r, "model", "abstract S0/S1 state machine; not a protection device");
        emit(&r);
    }
    recover(dir, run);

    dispatch_t *dpp = dispatch_create();
    resmgr_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.nparts_max = 1;
    ra.msg_max_size = 2048;
    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t iof;
    static iofunc_funcs_t ocbf = { .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = gate_ocb_calloc, .ocb_free = gate_ocb_free };
    static iofunc_mount_t mnt;
    static iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.read = gate_read;
    iof.devctl = gate_devctl;
    iof.close_ocb = gate_close_ocb;
    mnt.funcs = &ocbf;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.uid = 0; attr.gid = 0;
    attr.mount = &mnt;

    int pcode = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, expiry_pulse, NULL);
    int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (pcode >= 0 && coid >= 0) {
        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, pcode, 0);
        g_timer_ok = timer_create(CLOCK_MONOTONIC, &ev, &g_timer) == 0;
    }
    int id = dpp ? resmgr_attach(dpp, &ra, RQ_GATE_PATH, _FTYPE_ANY, 0, &cf, &iof, &attr) : -1;
    {
        rq_jrec_t r;
        rq_jrec_begin(&r, "READY");
        rq_jrec_str(&r, "path", RQ_GATE_PATH);
        rq_jrec_bool(&r, "attached", id != -1);
        rq_jrec_bool(&r, "expiry_timer", g_timer_ok);
        rq_jrec_bool(&r, "locked", G.locked);
        rq_jrec_str(&r, "state", G.state == RQ_S1 ? "S1" : "S0");
        rq_jrec_u64(&r, "epoch", G.epoch);
        emit(&r);
    }
    if (id == -1 || !g_timer_ok) return 4;   /* no expiry delivery: do not serve */
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) break;
        dispatch_handler(ctp);
    }
    return 0;
}
