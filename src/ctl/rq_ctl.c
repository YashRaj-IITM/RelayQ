/*
 * rq_ctl — RelayQ test client and scenario runner for the native gate
 * (Phase 3B-1). Abstract S0/S1 state machine only; not a protection device.
 *
 *   rq_ctl status         print gate status
 *   rq_ctl app            run scenario app3b2 (Phase 3B-2): rq_gate + rq_admit +
 *                         scripted rq_synth events, restarts and crash windows.
 *   rq_ctl edge           run scenario edge3c (Phase 3C): stale-input disarm,
 *                         simulated clock regression, journal provenance alarm.
 *   rq_ctl all            run scenario gate3b1: starts rq_gate (from the same
 *                         directory as rq_ctl), exercises it, restarts it,
 *                         and emits RUN_BEGIN / journal dump / RUN_END.
 *
 * Only the parent process journals. Children report through pipes, so every
 * journal stream stays strictly sequential.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libgen.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include "relayq/rq_admit_proto.h"
#include "relayq/rq_core.h"
#include "relayq/rq_gate_proto.h"
#include "relayq/rq_journal.h"

#define UNPRIV 1001
#define MSLEEP(ms) usleep((useconds_t)(ms) * 1000u)

static rq_journal_t J;
static int n_pass, n_fail;
static char g_gate_bin[256], g_run[48], g_dir[200];
static pid_t g_gate = -1;

static void check(const char *name, int pass, const char *detail)
{
    rq_jrec_t r;
    rq_jrec_begin(&r, "CHECK");
    rq_jrec_str(&r, "name", name);
    rq_jrec_str(&r, "result", pass ? "PASS" : "FAIL");
    rq_jrec_str(&r, "detail", detail);
    if (rq_jrec_emit(&J, &r, NULL, 0) != 0) pass = 0;
    if (pass) n_pass++; else n_fail++;
}

/* ---------------- client helpers ---------------- */
static int g_status(int fd, rq_gate_status_t *s)
{
    memset(s, 0, sizeof *s);
    return devctl(fd, DCMD_RQ_STATUS, s, sizeof *s, NULL);
}

/* returns devctl errno; semantic code in *code */
static int g_lease(int fd, unsigned dcmd, uint64_t *lid, uint32_t ms, int *code)
{
    rq_gate_lease_t l;
    memset(&l, 0, sizeof l);
    l.version = 1;
    l.req_ms = dcmd == (unsigned)DCMD_RQ_RELEASE ? 0 : ms;
    l.lease_id = dcmd == (unsigned)DCMD_RQ_ACQUIRE ? 0 : *lid;
    int e = devctl(fd, (int)dcmd, &l, sizeof l, NULL);
    *code = e == EOK ? l.code : -1;
    if (e == EOK && dcmd == (unsigned)DCMD_RQ_ACQUIRE) *lid = l.lease_id;
    return e;
}

static void mkcmd(rq_gate_cmd_t *c, uint64_t lease, uint64_t seq, uint8_t op, uint64_t gen, uint32_t tal)
{
    memset(c, 0, sizeof *c);
    c->in.type = RQ_MSG_CMD; c->in.version = RQ_PROTO_VERSION; c->in.op = op;
    c->in.lease_id = lease; c->in.seq = seq;
    c->in.src_id = 1; c->in.src_epoch = 1; c->in.tal_ms = tal; c->in.gen_ns = gen;
}

static int g_send(int fd, rq_gate_cmd_t *c)
{
    int e = devctl(fd, DCMD_RQ_COMMAND, c, sizeof *c, NULL);
    return e == EOK ? c->out.code : -1000 - e;
}

static int g_cmd(int fd, uint64_t lease, uint64_t seq, uint8_t op, uint64_t *tid)
{
    rq_gate_cmd_t c;
    mkcmd(&c, lease, seq, op, rq_now_ns(), 3000);
    int o = g_send(fd, &c);
    if (tid) *tid = c.out.tid;
    return o;
}

static const char *cn(int c)
{
    static char b[4][24]; static int k;
    const char *n = c >= 0 ? rq_code_name(c) : NULL;
    k = (k + 1) % 4;
    if (n) return n;
    snprintf(b[k], sizeof b[k], c <= -1000 ? "errno%d" : "code%d", c <= -1000 ? -(c + 1000) : c);
    return b[k];
}

/* ---------------- gate process control ---------------- */
static int wait_path(int present, int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        if ((access(RQ_GATE_PATH, F_OK) == 0) == present) return 0;
        MSLEEP(10);
    }
    return -1;
}

static int start_gate(void)
{
    g_gate = fork();
    if (g_gate == 0) {
        execl(g_gate_bin, g_gate_bin, "--run", g_run, "--allow-uid", "0", "--test-hooks", (char *)NULL);
        _exit(127);
    }
    return wait_path(1, 5000);
}

static int reap_gate(void)
{
    int st = 0;
    if (g_gate <= 0 || waitpid(g_gate, &st, 0) != g_gate) return -1;
    g_gate = -1;
    wait_path(0, 2000);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static int kill_gate(int sig)
{
    if (g_gate > 0) kill(g_gate, sig);
    return reap_gate();
}

/* ---------------- tests ---------------- */
static uint64_t L;          /* current lease of the main connection */
static int FD;              /* main connection (root, O_RDWR) */
static uint64_t SEQ;
static uint64_t T3;         /* tid of the third command in t_normal */

static void t_normal(void)
{
    char d[300]; int code; rq_gate_status_t s0, s1;
    g_status(FD, &s0);
    int e = g_lease(FD, DCMD_RQ_ACQUIRE, &L, 5000, &code);
    uint64_t t1 = 0, t3 = 0;
    int a = g_cmd(FD, L, 1, RQ_OP_TO_S1, &t1);
    int b = g_cmd(FD, L, 2, RQ_OP_TO_S1, NULL);
    int c = g_cmd(FD, L, 3, RQ_OP_TO_S0, &t3);
    g_status(FD, &s1);
    SEQ = 3;
    T3 = t3;
    snprintf(d, sizeof d, "acquire=%d/%s lease=0x%" PRIx64 " TO_S1=%s(tid %" PRIu64 ") TO_S1_again=%s TO_S0=%s(tid %" PRIu64 ") "
             "transitions %" PRIu64 "->%" PRIu64 " state=S%u", e, cn(code), L, cn(a), t1, cn(b), cn(c), t3,
             s0.transitions, s1.transitions, s1.state);
    check("G_NORMAL_TRANSITION", e == EOK && code == RQ_OK && a == RQ_APPLIED && b == RQ_NOOP_ALREADY &&
          c == RQ_APPLIED && s1.transitions == s0.transitions + 2 && s1.state == RQ_S0 && t1 && t3 > t1, d);
}

static void t_duplicate(void)
{
    char d[300]; rq_gate_status_t s0, s1; uint64_t ta = 0, tb = 0, t2 = 0;
    g_status(FD, &s0);
    int latest = g_cmd(FD, L, 3, RQ_OP_TO_S0, &ta);        /* duplicate of the latest */
    int older = g_cmd(FD, L, 1, RQ_OP_TO_S1, &tb);         /* duplicate after intervening transition */
    int noop = g_cmd(FD, L, 2, RQ_OP_TO_S1, &t2);          /* duplicate of an accepted no-op */
    int conflict = g_cmd(FD, L, 1, RQ_OP_TO_S0, NULL);     /* same id, different content */
    int n5 = g_cmd(FD, L, 5, RQ_OP_TO_S0, NULL);           /* new, no-op */
    int n4 = g_cmd(FD, L, 4, RQ_OP_TO_S1, NULL);           /* never seen, older than 5 */
    g_status(FD, &s1);
    SEQ = 5;
    snprintf(d, sizeof d, "dup_latest=%s(tid %" PRIu64 ") dup_older=%s(tid %" PRIu64 ") dup_noop=%s conflict=%s new5=%s stale4=%s "
             "transitions %" PRIu64 "->%" PRIu64 " state=S%u",
             cn(latest), ta, cn(older), tb, cn(noop), cn(conflict), cn(n5), cn(n4), s0.transitions, s1.transitions, s1.state);
    check("G_DUPLICATE_HANDLING", latest == RQ_DUPLICATE && ta == T3 && ta > 0 &&
          older == RQ_DUPLICATE && tb > 0 && tb < ta && noop == RQ_DUPLICATE && t2 == 0 &&
          conflict == RQ_REJ_ID_CONFLICT && n5 == RQ_NOOP_ALREADY && n4 == RQ_REJ_OUT_OF_ORDER &&
          s1.transitions == s0.transitions && s1.state == RQ_S0, d);
}

static void t_malformed(void)
{
    char d[600]; rq_gate_status_t s0, s1; rq_gate_cmd_t c;
    uint64_t now = rq_now_ns();
    g_status(FD, &s0);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, now, 3000);
    int short_e = devctl(FD, DCMD_RQ_COMMAND, &c, sizeof c - 8, NULL);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, rq_now_ns(), 3000); c.in.version = 2;   int ver = g_send(FD, &c);
    mkcmd(&c, L, 100, 9, rq_now_ns(), 3000);                                 int en = g_send(FD, &c);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, rq_now_ns(), 3000); c.in.rsv4 = 1;      int rsv = g_send(FD, &c);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, rq_now_ns(), 3000); c.out.tid = 7;      int outnz = g_send(FD, &c);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, rq_now_ns(), 0);                        int tal = g_send(FD, &c);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, rq_now_ns() + 5000000000ull, 3000);     int fut = g_send(FD, &c);
    uint64_t n2 = rq_now_ns();
    mkcmd(&c, L, 100, RQ_OP_TO_S1, n2 > 2000000000ull ? n2 - 2000000000ull : 0, 1000); int stale = g_send(FD, &c);
    /* QNX devctl() reports an unsupported dcmd as ENOTTY (run 1 expected ENOSYS and failed). */
    rq_gate_lease_t junk; memset(&junk, 0, sizeof junk);
    int unk = devctl(FD, __DIOTF(_DCMD_MISC, 0x7F, rq_gate_lease_t), &junk, sizeof junk, NULL);
    rq_gate_hook_t h = { 1, 0, 7 };
    int badhook = devctl(FD, DCMD_RQ_TEST_ARM, &h, sizeof h, NULL);
    int ro = open(RQ_GATE_PATH, O_RDONLY);
    mkcmd(&c, L, 100, RQ_OP_TO_S1, rq_now_ns(), 3000);
    int ro_e = devctl(ro, DCMD_RQ_COMMAND, &c, sizeof c, NULL);
    rq_gate_status_t rs; int ro_st = g_status(ro, &rs);
    close(ro);
    g_status(FD, &s1);
    snprintf(d, sizeof d, "short_nbytes=errno%d version=%s op_enum=%s reserved=%s out_nonzero=%s tal0=%s future_ts=%s "
             "stale_basis=%s unknown_dcmd=errno%d bad_hook=errno%d rdonly_command=errno%d rdonly_status=errno%d transitions %" PRIu64 "->%" PRIu64,
             short_e, cn(ver), cn(en), cn(rsv), cn(outnz), cn(tal), cn(fut), cn(stale), unk, badhook, ro_e, ro_st,
             s0.transitions, s1.transitions);
    check("G_MALFORMED_REJECTED", short_e == EINVAL && ver == RQ_REJ_BAD_VERSION && en == RQ_REJ_BAD_ENUM &&
          rsv == RQ_REJ_BAD_RESERVED && outnz == RQ_REJ_BAD_RESERVED && tal == RQ_REJ_BAD_TAL &&
          fut == RQ_REJ_FUTURE_TS && stale == RQ_REJ_STALE_BASIS && (unk == ENOTTY || unk == ENOSYS) && badhook == EINVAL &&
          ro_e == EPERM && ro_st == EOK && s1.transitions == s0.transitions, d);
}

static void t_identity(void)
{
    char d[600]; int code;
    rq_gate_status_t s0, s1;
    g_status(FD, &s0);
    /* (a) same uid, different connection */
    int fd2 = open(RQ_GATE_PATH, O_RDWR);
    int other_cmd = g_cmd(fd2, L, 101, RQ_OP_TO_S1, NULL);
    uint64_t l = L; int other_renew; g_lease(fd2, DCMD_RQ_RENEW, &l, 5000, &other_renew);
    int other_rel; g_lease(fd2, DCMD_RQ_RELEASE, &l, 0, &other_rel);
    /* (b) forged future session on the granting connection */
    int forged = g_cmd(FD, L + 1, 1, RQ_OP_TO_S1, NULL);
    /* (c) principal outside the grant allowlist */
    int pf[2]; int res[3] = { -1, -1, -1 };
    if (pipe(pf) == 0) {
        pid_t c = fork();
        if (c == 0) {
            close(pf[0]);
            int r[3] = { -1, -1, -1 };
            if (setgid(UNPRIV) == 0 && setuid(UNPRIV) == 0) {
                int f = open(RQ_GATE_PATH, O_RDWR);
                uint64_t x = 0; int cc = -1;
                r[0] = f >= 0 ? 0 : errno;
                if (f >= 0) { g_lease(f, DCMD_RQ_ACQUIRE, &x, 1000, &cc); r[1] = cc; r[2] = g_cmd(f, L, 102, RQ_OP_TO_S1, NULL); }
            }
            (void)!write(pf[1], r, sizeof r);
            _exit(0);
        }
        close(pf[1]);
        (void)!read(pf[0], res, sizeof res);
        close(pf[0]);
        waitpid(c, NULL, 0);
    }
    /* (d) credentials changed on the granting connection after the grant */
    int rel; g_lease(FD, DCMD_RQ_RELEASE, &L, 0, &rel);
    int cres[3] = { -1, -1, -1 };
    if (pipe(pf) == 0) {
        pid_t c = fork();
        if (c == 0) {
            close(pf[0]);
            int r[3] = { -1, -1, -1 };
            int f = open(RQ_GATE_PATH, O_RDWR);
            uint64_t x = 0; int cc = -1;
            g_lease(f, DCMD_RQ_ACQUIRE, &x, 5000, &cc); r[0] = cc;            /* granted to uid 0 */
            rq_gate_status_t cs; g_status(f, &cs);
            r[1] = g_cmd(f, x, 1, cs.state == RQ_S1 ? RQ_OP_TO_S0 : RQ_OP_TO_S1, NULL);   /* applies */
            if (setgid(UNPRIV) == 0 && setuid(UNPRIV) == 0)
                r[2] = g_cmd(f, x, 2, cs.state == RQ_S1 ? RQ_OP_TO_S1 : RQ_OP_TO_S0, NULL);  /* same conn, new euid */
            (void)!write(pf[1], r, sizeof r);
            _exit(0);                                                          /* close revokes */
        }
        close(pf[1]);
        (void)!read(pf[0], cres, sizeof cres);
        close(pf[0]);
        waitpid(c, NULL, 0);
    }
    MSLEEP(50);
    int reacq = g_lease(FD, DCMD_RQ_ACQUIRE, &L, 5000, &code);
    SEQ = 0;
    close(fd2);
    g_status(FD, &s1);
    snprintf(d, sizeof d, "other_conn_same_uid: cmd=%s renew=%s release=%s | forged_future_session=%s | uid1001: open=%d acquire=%s cmd=%s | "
             "grant_as_uid0_then_setuid1001: acquire=%s cmd_before=%s cmd_after=%s | release=%s reacquire=%d/%s",
             cn(other_cmd), cn(other_renew), cn(other_rel), cn(forged), res[0], cn(res[1]), cn(res[2]),
             cn(cres[0]), cn(cres[1]), cn(cres[2]), cn(rel), reacq, cn(code));
    check("G_IDENTITY_BOUND_AT_GRANT", other_cmd == RQ_REJ_NOT_OWNER && other_renew == RQ_REJ_NOT_OWNER &&
          other_rel == RQ_REJ_NOT_OWNER && forged == RQ_REJ_NO_AUTHORITY && res[0] == 0 &&
          res[1] == RQ_REJ_PRINCIPAL && (res[2] == RQ_REJ_NOT_OWNER || res[2] == RQ_REJ_FENCED) &&
          cres[0] == RQ_OK && cres[1] == RQ_APPLIED && cres[2] == RQ_REJ_NOT_OWNER &&
          rel == RQ_OK && reacq == EOK && code == RQ_OK, d);
}

static void t_expiry(void)
{
    char d[400]; int code, c2, ren, nc;
    rq_gate_status_t s0, s1;
    int rel; g_lease(FD, DCMD_RQ_RELEASE, &L, 0, &rel);
    g_status(FD, &s0);
    uint64_t l = 0;
    g_lease(FD, DCMD_RQ_ACQUIRE, &l, 300, &code);
    int before = g_cmd(FD, l, 1, s0.state == RQ_S1 ? RQ_OP_TO_S0 : RQ_OP_TO_S1, NULL);
    MSLEEP(700);
    g_status(FD, &s1);
    int after = g_cmd(FD, l, 2, RQ_OP_TO_S0, NULL);
    uint64_t lx = l; g_lease(FD, DCMD_RQ_RENEW, &lx, 300, &ren);
    int fd2 = open(RQ_GATE_PATH, O_RDWR);
    uint64_t l2 = 0; g_lease(fd2, DCMD_RQ_ACQUIRE, &l2, 1000, &c2);
    int r2; g_lease(fd2, DCMD_RQ_RELEASE, &l2, 0, &r2);
    close(fd2);
    g_lease(FD, DCMD_RQ_ACQUIRE, &L, 8000, &nc);
    SEQ = 0;
    snprintf(d, sizeof d, "acquire(300ms)=%s cmd_within=%s | after 700 ms: lease_held=%u expiries_by_pulse %u->%u "
             "cmd_after=%s renew_after=%s other_conn_acquire=%s release=%s | main reacquire=%s",
             cn(code), cn(before), s1.lease_held, s0.expiries_by_pulse, s1.expiries_by_pulse,
             cn(after), cn(ren), cn(c2), cn(r2), cn(nc));
    check("G_LEASE_EXPIRY_PULSE", code == RQ_OK && before == RQ_APPLIED && s1.lease_held == 0 &&
          s1.expiries_by_pulse == s0.expiries_by_pulse + 1 &&
          (after == RQ_REJ_NO_AUTHORITY || after == RQ_REJ_LEASE_EXPIRED) && ren == RQ_REJ_LEASE_MISMATCH &&
          c2 == RQ_OK && r2 == RQ_OK && nc == RQ_OK, d);
}

static void t_disconnect(void)
{
    char d[400]; int code;
    rq_gate_status_t s0, s1;
    int rel; g_lease(FD, DCMD_RQ_RELEASE, &L, 0, &rel);
    g_status(FD, &s0);
    int pf[2]; uint64_t child_l = 0;
    if (pipe(pf) != 0) return;
    pid_t c = fork();
    if (c == 0) {
        close(pf[0]);
        int f = open(RQ_GATE_PATH, O_RDWR);
        uint64_t x = 0; int cc;
        g_lease(f, DCMD_RQ_ACQUIRE, &x, 10000, &cc);
        (void)!write(pf[1], &x, sizeof x);
        for (;;) pause();
    }
    close(pf[1]);
    (void)!read(pf[0], &child_l, sizeof child_l);
    close(pf[0]);
    uint64_t x = 0; int held; g_lease(FD, DCMD_RQ_ACQUIRE, &x, 1000, &held);
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    int k = 0;
    for (; k < 100; k++) { g_status(FD, &s1); if (s1.revocations_on_close > s0.revocations_on_close) break; MSLEEP(10); }
    int acq = g_lease(FD, DCMD_RQ_ACQUIRE, &L, 8000, &code);
    int old = g_cmd(FD, child_l, 1, RQ_OP_TO_S0, NULL);
    SEQ = 0;
    snprintf(d, sizeof d, "child lease=0x%" PRIx64 " | while child alive: acquire=%s | after SIGKILL: revocations %u->%u lease_held=%u "
             "(polls=%d) | reacquire=%d/%s | killed client's lease used by another conn=%s",
             child_l, cn(held), s0.revocations_on_close, s1.revocations_on_close, s1.lease_held, k, acq, cn(code), cn(old));
    check("G_DISCONNECT_REVOKES", child_l != 0 && held == RQ_REJ_HELD &&
          s1.revocations_on_close == s0.revocations_on_close + 1 && s1.lease_held == 0 &&
          acq == EOK && code == RQ_OK && (old == RQ_REJ_FENCED || old == RQ_REJ_NOT_OWNER || old == RQ_REJ_LEASE_MISMATCH), d);
}

static void t_crash_after_commit(void)
{
    char d[700]; int code;
    rq_gate_status_t s0, s1, s2;
    g_status(FD, &s0);
    uint8_t op = s0.state == RQ_S1 ? RQ_OP_TO_S0 : RQ_OP_TO_S1;
    rq_gate_hook_t h = { 1, 0, RQ_HOOK_CRASH_AFTER_COMMIT };
    int arm = devctl(FD, DCMD_RQ_TEST_ARM, &h, sizeof h, NULL);
    uint64_t lease_before = L, seq = ++SEQ;
    int crashed = g_cmd(FD, lease_before, seq, op, NULL);           /* gate exits after the WAL write */
    int gexit = reap_gate();
    int old_fd = g_status(FD, &s1);                                 /* old connection after gate death */
    close(FD);
    int up = start_gate();
    FD = open(RQ_GATE_PATH, O_RDWR);
    g_status(FD, &s1);
    int acq = g_lease(FD, DCMD_RQ_ACQUIRE, &L, 8000, &code);
    uint64_t tid = 0;
    int retry = g_cmd(FD, lease_before, seq, op, &tid);             /* lost-reply retry, same identity */
    int fenced = g_cmd(FD, lease_before, seq + 1, op, NULL);        /* old authority, new command */
    g_status(FD, &s2);
    SEQ = 0;
    snprintf(d, sizeof d, "arm=%d crashed_cmd=%s gate_exit=%d old_fd_status=errno%d respawn=%d | after recovery: epoch %u->%u "
             "state S%u->S%u transitions %" PRIu64 "->%" PRIu64 " wal_seq=%" PRIu64 " recovered_unpublished=%u unprovenanced=%u "
             "recovery=%s | acquire=%s retry_same_id=%s(tid %" PRIu64 ") old_lease_new_seq=%s transitions_after_retry=%" PRIu64,
             arm, cn(crashed), gexit, old_fd, up, s0.epoch, s1.epoch, s0.state, s1.state, s0.transitions, s1.transitions,
             s1.wal_seq, s1.recovered_unpublished, s1.unprovenanced, cn((int)s1.recovery_status), cn(code), cn(retry), tid,
             cn(fenced), s2.transitions);
    check("G_COMMIT_BEFORE_PUBLICATION_RECOVERED", arm == EOK && crashed <= -1000 && gexit == 99 && up == 0 &&
          s1.epoch == s0.epoch + 1 && s1.state != s0.state && s1.transitions == s0.transitions + 1 &&
          s1.recovered_unpublished == 1 && s1.unprovenanced == 0 && acq == EOK && code == RQ_OK &&
          retry == RQ_DUPLICATE && tid == s1.wal_seq && s2.transitions == s1.transitions, d);
    snprintf(d, sizeof d, "old connection after gate exit: status errno%d; pre-restart lease 0x%" PRIx64 " with new seq -> %s; "
             "new lease 0x%" PRIx64 " (epoch %u)", old_fd, lease_before, cn(fenced), L, (unsigned)(L >> 32));
    check("G_RESTART_INVALIDATES_AUTHORITY", old_fd != EOK && fenced == RQ_REJ_FENCED && (L >> 32) == s1.epoch, d);
}

static void t_restart_recovery(void)
{
    char d[400];
    rq_gate_status_t s0, s1;
    uint64_t tid;
    rq_gate_status_t st;
    g_status(FD, &st);
    uint8_t first = st.state == RQ_S1 ? RQ_OP_TO_S0 : RQ_OP_TO_S1;
    int a = g_cmd(FD, L, ++SEQ, first, &tid);
    int b = g_cmd(FD, L, ++SEQ, first == RQ_OP_TO_S1 ? RQ_OP_TO_S0 : RQ_OP_TO_S1, &tid);
    g_status(FD, &s0);
    int kexit = kill_gate(SIGKILL);
    close(FD);
    int up = start_gate();
    FD = open(RQ_GATE_PATH, O_RDWR);
    g_status(FD, &s1);
    snprintf(d, sizeof d, "pre-kill cmds=%s,%s | SIGKILL exit=%d respawn=%d | epoch %u->%u state S%u->S%u transitions %" PRIu64 "->%" PRIu64
             " wal_seq %" PRIu64 "->%" PRIu64 " recovery=%s recovered_unpublished=%u lease_held=%u",
             cn(a), cn(b), kexit, up, s0.epoch, s1.epoch, s0.state, s1.state, s0.transitions, s1.transitions,
             s0.wal_seq, s1.wal_seq, cn((int)s1.recovery_status), s1.recovered_unpublished, s1.lease_held);
    check("G_PROCESS_RESTART_RECOVERY", a == RQ_APPLIED && b == RQ_APPLIED && up == 0 && s1.epoch == s0.epoch + 1 &&
          s1.state == s0.state && s1.transitions == s0.transitions && s1.wal_seq == s0.wal_seq &&
          s1.recovery_status == RQ_RECOVER_OK && s1.recovered_unpublished == 0 && s1.lease_held == 0, d);
}

static void t_corrupt_wal(void)
{
    char d[400], path[200]; int code;
    rq_gate_status_t s1;
    kill_gate(SIGKILL);
    close(FD);
    snprintf(path, sizeof path, "/dev/shmem/rq-%s-rq_gate.wal", g_run);
    int f = open(path, O_RDWR);
    uint8_t b = 0; int okc = 0;
    if (f >= 0 && pread(f, &b, 1, 20) == 1) { b ^= 0x5A; okc = pwrite(f, &b, 1, 20) == 1; }   /* inside record 1 of several */
    if (f >= 0) close(f);
    int up = start_gate();
    FD = open(RQ_GATE_PATH, O_RDWR);
    g_status(FD, &s1);
    uint64_t l = 0;
    g_lease(FD, DCMD_RQ_ACQUIRE, &l, 1000, &code);
    int cmd = g_cmd(FD, L, 1, RQ_OP_TO_S1, NULL);
    snprintf(d, sizeof d, "corrupted=%d respawn=%d recovery=%s locked=%u acquire=%s command=%s",
             okc, up, cn((int)s1.recovery_status), s1.locked, cn(code), cn(cmd));
    check("G_CORRUPT_WAL_FAILS_CLOSED", okc && up == 0 && s1.recovery_status == RQ_RECOVER_INVALID && s1.locked &&
          code == RQ_REJ_LOCKED && cmd == RQ_REJ_LOCKED, d);
}

static const char *EXPECT =
    "\"G_GATE_START\",\"G_NORMAL_TRANSITION\",\"G_DUPLICATE_HANDLING\",\"G_MALFORMED_REJECTED\",\"G_IDENTITY_BOUND_AT_GRANT\","
    "\"G_LEASE_EXPIRY_PULSE\",\"G_DISCONNECT_REVOKES\",\"G_COMMIT_BEFORE_PUBLICATION_RECOVERED\","
    "\"G_RESTART_INVALIDATES_AUTHORITY\",\"G_PROCESS_RESTART_RECOVERY\",\"G_CORRUPT_WAL_FAILS_CLOSED\"";

static int run_all(void)
{
    char line[1400];
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    snprintf(g_run, sizeof g_run, "g3b-%ld-%d", (long)rt.tv_sec, (int)getpid());
    int n = snprintf(line, sizeof line,
        "RQB1 {\"v\":1,\"run\":\"%s\",\"scenario\":\"gate3b1\",\"expect\":[%s],\"abl\":[],\"jdir\":\"/dev/shmem\","
        "\"persistence_scope\":\"process-restart\"}\n", g_run, EXPECT);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    if (rq_journal_open(&J, "/dev/shmem", "rq_ctl", g_run, "", 1) != 0) {
        n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":false,\"why\":\"journal open failed\"}\n", g_run);
        (void)!write(STDOUT_FILENO, line, (size_t)n);
        return 1;
    }
    int up = start_gate();
    FD = open(RQ_GATE_PATH, O_RDWR);
    rq_gate_status_t s; int se = g_status(FD, &s);
    char d[200];
    snprintf(d, sizeof d, "path_up=%d status=errno%d epoch=%u state=S%u recovery=%s locked=%u", up, se, s.epoch, s.state,
             cn((int)s.recovery_status), s.locked);
    check("G_GATE_START", up == 0 && se == EOK && s.epoch == 1 && s.recovery_status == RQ_RECOVER_COLD && !s.locked, d);
    if (up == 0 && se == EOK) {
        t_normal();
        t_duplicate();
        t_malformed();
        t_identity();
        t_expiry();
        t_disconnect();
        t_crash_after_commit();
        t_restart_recovery();
        t_corrupt_wal();
    }
    close(FD);
    kill_gate(SIGTERM);
    rq_jrec_t r;
    rq_jrec_begin(&r, "SUMMARY");
    rq_jrec_u64(&r, "pass", (uint64_t)n_pass);
    rq_jrec_u64(&r, "fail", (uint64_t)n_fail);
    (void)rq_jrec_emit(&J, &r, NULL, 0);
    rq_journal_close(&J);
    char counts[1024];
    long total = rq_journal_dump("/dev/shmem", g_run, counts, sizeof counts);
    n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":%s,\"files\":%s,\"dump_lines\":%ld}\n",
                 g_run, total >= 0 ? "true" : "false", total >= 0 ? counts : "{}", total);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    return n_fail ? 1 : 0;
}

/* ======================= Phase 3B-2: scenario app3b2 ======================= */
#define SRC 7u
#define K_REQ 3
static pid_t g_admit = -1;
static int g_admit_hooks;                  /* start rq_admit with --test-hooks (edge3c) */
static uint32_t EV_SQ;                      /* next unused synthetic sequence number */

typedef struct { int code, gate; uint64_t tid; } evr_t;

static int admit_open(int ms)
{
    for (int i = 0; i < ms / 20; i++) {
        int c = name_open(RQ_ADMIT_NAME, 0);
        if (c != -1) return c;
        MSLEEP(20);
    }
    return -1;
}

static int a_status(rq_admit_status_t *s)
{
    memset(s, 0, sizeof *s);
    int c = name_open(RQ_ADMIT_NAME, 0);
    if (c == -1) return errno;
    rq_admit_status_req_t q = { RQ_MSG_ADMIT_STATUS, 1, 0 };
    int e = MsgSend(c, &q, sizeof q, s, sizeof *s) == -1 ? errno : EOK;
    name_close(c);
    return e;
}

/* raw message to rq_admit; returns admission code, or -1000-errno */
static int a_raw(const void *m, size_t n)
{
    int c = name_open(RQ_ADMIT_NAME, 0);
    if (c == -1) return -1000 - errno;
    rq_event_reply_t rep;
    memset(&rep, 0, sizeof rep);
    int r = MsgSend(c, m, n, &rep, sizeof rep) == -1 ? -1000 - errno : rep.code;
    name_close(c);
    return r;
}

static void mkev(rq_event_msg_t *m, uint32_t sq, uint8_t v)
{
    memset(m, 0, sizeof *m);
    m->type = RQ_MSG_EVENT; m->version = 1; m->value = v;
    m->src_id = SRC; m->src_epoch = 1; m->st_num = 1; m->sq_num = sq;
    m->tal_ms = 3000; m->gen_ns = rq_now_ns();
}

static int start_admit(void)
{
    g_admit = fork();
    if (g_admit == 0) {
        char bin[256];
        snprintf(bin, sizeof bin, "%s/rq_admit", g_dir);
        execl(bin, bin, "--run", g_run, "--k", "3", "--lease-ms", "1500", "--allow-uid", "0",
              g_admit_hooks ? "--test-hooks" : (char *)NULL, (char *)NULL);
        _exit(127);
    }
    int c = admit_open(5000);
    if (c == -1) return -1;
    name_close(c);
    for (int i = 0; i < 100; i++) {                 /* wait until it holds (or was refused) authority */
        rq_admit_status_t s;
        if (a_status(&s) == EOK && (s.lease_held || s.locked)) break;
        MSLEEP(20);
    }
    return 0;
}

static int stop_admit(int sig)
{
    int st = 0;
    if (g_admit <= 0) return -1;
    kill(g_admit, sig);
    if (waitpid(g_admit, &st, 0) != g_admit) return -1;
    g_admit = -1;
    for (int i = 0; i < 100; i++) {                 /* name must disappear */
        int c = name_open(RQ_ADMIT_NAME, 0);
        if (c == -1) break;
        name_close(c);
        MSLEEP(20);
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

/* Run one rq_synth script; results in out[]; returns number of results. */
static int synth(const char *script, uint32_t epoch, uint32_t sq, int count, const char *values,
                 uint32_t tal, long backdate, evr_t *out, int max)
{
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t p = fork();
    if (p == 0) {
        close(pfd[0]);
        char bin[256], a[8][24];
        snprintf(bin, sizeof bin, "%s/rq_synth", g_dir);
        snprintf(a[0], 24, "%u", epoch); snprintf(a[1], 24, "%u", sq); snprintf(a[2], 24, "%d", count);
        snprintf(a[3], 24, "%u", tal); snprintf(a[4], 24, "%ld", backdate); snprintf(a[5], 24, "%d", pfd[1]);
        execl(bin, bin, "--run", g_run, "--script", script, "--epoch", a[0], "--st", "1", "--sq", a[1],
              "--count", a[2], "--values", values, "--period-ms", "30", "--tal-ms", a[3], "--backdate-ms", a[4],
              "--src-id", "7", "--result-fd", a[5], (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    FILE *f = fdopen(pfd[0], "r");
    int n = 0;
    evr_t x;
    while (f && n < max && fscanf(f, "%d %d %" SCNu64, &x.code, &x.gate, &x.tid) == 3) out[n++] = x;
    if (f) fclose(f); else close(pfd[0]);
    int st;
    waitpid(p, &st, 0);
    return n;
}

static int g_reopen(void)
{
    if (FD >= 0) close(FD);
    FD = open(RQ_GATE_PATH, O_RDWR);
    return FD;
}

static void ev_str(char *d, size_t n, const evr_t *r, int k)
{
    size_t o = strlen(d);
    for (int i = 0; i < k && o < n; i++)
        o += (size_t)snprintf(d + o, n - o, "%s%s/%s", i ? "," : "", cn(r[i].code), r[i].gate ? cn(r[i].gate) : "none");
}

static void a_start(void)
{
    char d[300];
    int up = start_gate();
    g_reopen();
    rq_gate_status_t g; g_status(FD, &g);
    int au = start_admit();
    rq_admit_status_t s; int se = a_status(&s);
    snprintf(d, sizeof d, "gate_up=%d gate_epoch=%u gate_state=S%u admit_up=%d status=errno%d ckpt=%s armed=%u wm_valid=%u "
             "lease_held=%u k=%u", up, g.epoch, g.state, au, se, cn((int)s.ckpt_status), s.armed, s.wm_valid, s.lease_held,
             s.k_required);
    check("A_APP_START", up == 0 && g.state == RQ_S0 && au == 0 && se == EOK && s.ckpt_status == RQ_RECOVER_COLD &&
          !s.armed && !s.wm_valid && s.lease_held && s.k_required == K_REQ, d);
}

static void a_normal(void)
{
    char d[600] = "events ";
    evr_t r[8], r2[2];
    int n = synth("normal_qualify", 1, EV_SQ, 4, "1", 3000, 0, r, 8);
    EV_SQ += 4;
    rq_gate_status_t g1; g_status(FD, &g1);
    int n2 = synth("normal_change", 1, EV_SQ, 1, "0", 3000, 0, r2, 2);
    EV_SQ += 1;
    rq_gate_status_t g2; g_status(FD, &g2);
    rq_admit_status_t s; a_status(&s);
    ev_str(d, sizeof d, r, n); strcat(d, " | then "); ev_str(d, sizeof d, r2, n2);
    size_t o = strlen(d);
    snprintf(d + o, sizeof d - o, " | gate after 4: S%u transitions=%" PRIu64 "; after 5th: S%u transitions=%" PRIu64
             " | admit armed=%u wm_sq=%u commands=%" PRIu64, g1.state, g1.transitions, g2.state, g2.transitions,
             s.armed, s.wm_sq, s.commands);
    check("A_NORMAL_ADMISSION", n == 4 && n2 == 1 &&
          r[0].code == RQ_ACC_REQUALIFYING && r[0].gate == 0 && r[1].code == RQ_ACC_REQUALIFYING && r[1].gate == 0 &&
          r[2].code == RQ_ACC_OK && r[2].gate == RQ_APPLIED && r[3].code == RQ_ACC_OK && r[3].gate == 0 &&
          r2[0].code == RQ_ACC_OK && r2[0].gate == RQ_APPLIED && g1.state == RQ_S1 && g1.transitions == 1 &&
          g2.state == RQ_S0 && g2.transitions == 2 && s.armed && s.wm_sq == EV_SQ - 1 && s.commands == 2, d);
}

static void a_stale(void)
{
    char d[600];
    evr_t x[1], y[1], z[1], w[2], v[1];
    rq_admit_status_t s0, s1; a_status(&s0);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    int a = synth("stale_expired", 1, EV_SQ, 1, "1", 1000, 1500, x, 1);      /* older than its lifetime */
    int b = synth("stale_future", 1, EV_SQ, 1, "1", 1000, -2000, y, 1);      /* generated in the future */
    int c = synth("stale_bad_tal", 1, EV_SQ, 1, "1", 0, 0, z, 1);            /* lifetime out of bounds */
    int e = synth("stale_replay", 1, EV_SQ - 3, 2, "1", 3000, 0, w, 2);      /* at/below watermark */
    int f = synth("stale_old_epoch", 0, 900, 1, "1", 3000, 0, v, 1);         /* older source epoch */
    a_status(&s1); g_status(FD, &g1);
    snprintf(d, sizeof d, "expired=%s future=%s bad_tal=%s replay=%s,%s old_epoch=%s | gate transitions %" PRIu64 "->%" PRIu64
             " | admit wm_sq %u->%u admitted %" PRIu64 "->%" PRIu64, a == 1 ? cn(x[0].code) : "-", b == 1 ? cn(y[0].code) : "-",
             c == 1 ? cn(z[0].code) : "-", e == 2 ? cn(w[0].code) : "-", e == 2 ? cn(w[1].code) : "-",
             f == 1 ? cn(v[0].code) : "-", g0.transitions, g1.transitions, s0.wm_sq, s1.wm_sq, s0.admitted, s1.admitted);
    check("A_STALE_REJECTED", a == 1 && x[0].code == RQ_REJ_EXPIRED && b == 1 && y[0].code == RQ_REJ_FUTURE_TS &&
          c == 1 && z[0].code == RQ_REJ_BAD_TAL && e == 2 && w[0].code == RQ_REJ_REPLAY && w[1].code == RQ_REJ_REPLAY &&
          f == 1 && v[0].code == RQ_REJ_OLD_EPOCH && g1.transitions == g0.transitions &&
          s1.wm_sq == s0.wm_sq && s1.admitted == s0.admitted, d);
}

static void a_malformed(void)
{
    char d[600];
    rq_admit_status_t s0, s1; a_status(&s0);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    rq_event_msg_t m;
    mkev(&m, EV_SQ, 1); int shortm = a_raw(&m, 20);
    mkev(&m, EV_SQ, 1); m.version = 2; int ver = a_raw(&m, sizeof m);
    mkev(&m, EV_SQ, 2); int en = a_raw(&m, sizeof m);
    mkev(&m, EV_SQ, 1); m.rsv2 = 1; int rsv = a_raw(&m, sizeof m);
    mkev(&m, EV_SQ, 1); m.src_id = 8; int srcx = a_raw(&m, sizeof m);
    struct { rq_event_msg_t m; uint8_t extra[8]; } big;
    memset(&big, 0, sizeof big); mkev(&big.m, EV_SQ, 1); int longm = a_raw(&big, sizeof big);
    uint16_t unk[4] = { 0x0499, 1, 0, 0 }; int unknown = a_raw(unk, sizeof unk);
    int pfd[2]; int unpriv = -9999;
    if (pipe(pfd) == 0) {
        pid_t p = fork();
        if (p == 0) {
            close(pfd[0]);
            int rr = setuid(UNPRIV) == 0 ? 0 : -2000;
            if (rr == 0) { rq_event_msg_t mm; mkev(&mm, EV_SQ, 1); rr = a_raw(&mm, sizeof mm); }
            (void)!write(pfd[1], &rr, sizeof rr);
            _exit(0);
        }
        close(pfd[1]);
        if (read(pfd[0], &unpriv, sizeof unpriv) != sizeof unpriv) unpriv = -9999;
        close(pfd[0]);
        waitpid(p, NULL, 0);
    }
    a_status(&s1); g_status(FD, &g1);
    snprintf(d, sizeof d, "short=%s long=%s version=%s value_enum=%s reserved=%s unknown_source=%s unknown_msg_type=%s "
             "uid%d_sender=%s | gate transitions %" PRIu64 "->%" PRIu64 " | admit admitted %" PRIu64 "->%" PRIu64 " wm_sq %u->%u",
             cn(shortm), cn(longm), cn(ver), cn(en), cn(rsv), cn(srcx), cn(unknown), UNPRIV, cn(unpriv),
             g0.transitions, g1.transitions, s0.admitted, s1.admitted, s0.wm_sq, s1.wm_sq);
    /* a non-allowlisted sender is refused either by admission (REJ_PRINCIPAL) or by the name's permissions */
    int unpriv_ok = unpriv == RQ_REJ_PRINCIPAL || unpriv == -1000 - EACCES || unpriv == -1000 - EPERM;
    check("A_MALFORMED_REJECTED", shortm == RQ_REJ_BAD_SIZE && longm == RQ_REJ_BAD_SIZE && ver == RQ_REJ_BAD_VERSION &&
          en == RQ_REJ_BAD_ENUM && rsv == RQ_REJ_BAD_RESERVED && srcx == RQ_REJ_UNKNOWN_SOURCE &&
          unknown == -1000 - ENOSYS && unpriv_ok && g1.transitions == g0.transitions &&
          s1.admitted == s0.admitted && s1.wm_sq == s0.wm_sq, d);
}

static uint32_t WM_BEFORE_RESTART;

static void a_restart(void)
{
    char d[500];
    rq_admit_status_t s0, s1; a_status(&s0);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    WM_BEFORE_RESTART = s0.wm_sq;
    int ex = stop_admit(SIGKILL);
    MSLEEP(50);
    g_status(FD, &g1);
    int up = start_admit();
    a_status(&s1);
    snprintf(d, sizeof d, "before: epoch=%u armed=%u wm=(%u,%u,%u) | SIGKILL exit=%d; gate revocations_on_close %u->%u lease_held=%u "
             "| after restart: epoch=%u ckpt=%s wm_valid=%u wm=(%u,%u,%u) armed=%u accepted_since_start=%u new_lease_held=%u",
             s0.epoch, s0.armed, s0.wm_epoch, s0.wm_st, s0.wm_sq, ex, g0.revocations_on_close, g1.revocations_on_close,
             g1.lease_held, s1.epoch, cn((int)s1.ckpt_status), s1.wm_valid, s1.wm_epoch, s1.wm_st, s1.wm_sq, s1.armed,
             s1.accepted_since_start, s1.lease_held);
    check("A_ADMIT_RESTART_WATERMARK", s0.armed && ex == 128 + SIGKILL && g1.revocations_on_close == g0.revocations_on_close + 1 &&
          up == 0 && s1.epoch == s0.epoch + 1 && s1.ckpt_status == RQ_RECOVER_OK && s1.wm_valid &&
          s1.wm_epoch == s0.wm_epoch && s1.wm_st == s0.wm_st && s1.wm_sq == s0.wm_sq && !s1.armed &&
          s1.accepted_since_start == 0 && s1.lease_held, d);
}

static void a_old_after_restart(void)
{
    char d[500];
    evr_t w[3], x[1];
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    int a = synth("replay_after_restart", 1, WM_BEFORE_RESTART - 2, 3, "1", 3000, 0, w, 3);  /* keys already admitted */
    int b = synth("generated_before_restart", 1, EV_SQ + 50, 1, "1", 1000, 1600, x, 1);      /* lifetime spent */
    rq_admit_status_t s; a_status(&s);
    g_status(FD, &g1);
    snprintf(d, sizeof d, "replayed sq %u..%u -> %s,%s,%s | aged event -> %s | admit armed=%u accepted_since_start=%u "
             "wm_sq=%u | gate transitions %" PRIu64 "->%" PRIu64, WM_BEFORE_RESTART - 2, WM_BEFORE_RESTART,
             a == 3 ? cn(w[0].code) : "-", a == 3 ? cn(w[1].code) : "-", a == 3 ? cn(w[2].code) : "-",
             b == 1 ? cn(x[0].code) : "-", s.armed, s.accepted_since_start, s.wm_sq, g0.transitions, g1.transitions);
    check("A_OLD_EVENTS_REJECTED_AFTER_RESTART", a == 3 && w[0].code == RQ_REJ_REPLAY && w[1].code == RQ_REJ_REPLAY &&
          w[2].code == RQ_REJ_REPLAY && b == 1 && x[0].code == RQ_REJ_EXPIRED && !s.armed && s.accepted_since_start == 0 &&
          s.wm_sq == WM_BEFORE_RESTART && g1.transitions == g0.transitions, d);
}

static void a_requal(void)
{
    char d[500] = "fresh events ";
    evr_t r[3];
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    rq_admit_status_t s0, s1; a_status(&s0);
    const char *v = g0.state == RQ_S1 ? "0" : "1";       /* every event asks for a change */
    int n = synth("requalify", 1, EV_SQ, 3, v, 3000, 0, r, 3);
    EV_SQ += 3;
    g_status(FD, &g1); a_status(&s1);
    ev_str(d, sizeof d, r, n);
    size_t o = strlen(d);
    snprintf(d + o, sizeof d - o, " | commands %" PRIu64 "->%" PRIu64 " | gate S%u->S%u transitions %" PRIu64 "->%" PRIu64
             " | armed=%u", s0.commands, s1.commands, g0.state, g1.state, g0.transitions, g1.transitions, s1.armed);
    check("A_FRESH_REQUALIFICATION", n == 3 && r[0].code == RQ_ACC_REQUALIFYING && r[0].gate == 0 &&
          r[1].code == RQ_ACC_REQUALIFYING && r[1].gate == 0 && r[2].code == RQ_ACC_OK && r[2].gate == RQ_APPLIED &&
          s1.commands == s0.commands + 1 && g1.transitions == g0.transitions + 1 && g1.state != g0.state && s1.armed, d);
}

static void a_expired_authority(void)
{
    char d[800];
    evr_t k[1], x[1], y[1];
    int code = -1, rel = -1;
    synth("keepalive", 1, EV_SQ++, 1, "0", 8000, 0, k, 1);           /* long lifetime: stays armed */
    rq_gate_status_t g0, g1, g2, g3; g_status(FD, &g0);
    rq_admit_status_t s0, s1, s2; a_status(&s0);
    const char *want = g0.state == RQ_S1 ? "0" : "1";
    kill(g_admit, SIGSTOP);                                            /* holder cannot renew */
    MSLEEP(2300);
    g_status(FD, &g1);
    uint64_t mine = 0;
    int acq = g_lease(FD, DCMD_RQ_ACQUIRE, &mine, 6000, &code);       /* authority is now free */
    kill(g_admit, SIGCONT);
    MSLEEP(400);
    a_status(&s1);
    int n1 = synth("while_authority_expired", 1, EV_SQ++, 1, want, 8000, 0, x, 1);
    g_status(FD, &g2);
    g_lease(FD, DCMD_RQ_RELEASE, &mine, 0, &rel);
    MSLEEP(800);                                                       /* admission reacquires */
    a_status(&s2);
    int n2 = synth("after_reacquire", 1, EV_SQ++, 1, want, 8000, 0, y, 1);
    g_status(FD, &g3);
    snprintf(d, sizeof d, "admit lease 0x%" PRIx64 " (1500 ms) holder stopped 2300 ms | gate lease_held=%u expiries_by_pulse "
             "%u->%u | other connection acquire=%s | admit after resume: lease_held=%u authority_losses %"
             PRIu64 "->%" PRIu64 " armed=%u | event -> %s/%s gate S%u transitions %" PRIu64 "->%" PRIu64
             " | after release=%s: admit lease 0x%" PRIx64 " event -> %s/%s gate S%u transitions %" PRIu64,
             s0.lease_id, g1.lease_held, g0.expiries_by_pulse, g1.expiries_by_pulse, acq == EOK ? cn(code) : "devctl-fail",
             s1.lease_held, s0.authority_losses, s1.authority_losses, s1.armed, n1 ? cn(x[0].code) : "-",
             n1 ? cn(x[0].gate) : "-", g2.state, g0.transitions, g2.transitions, cn(rel), s2.lease_id,
             n2 ? cn(y[0].code) : "-", n2 ? cn(y[0].gate) : "-", g3.state, g3.transitions);
    check("A_AUTHORITY_EXPIRED", s0.lease_held && s0.armed && !g1.lease_held &&
          g1.expiries_by_pulse == g0.expiries_by_pulse + 1 && acq == EOK && code == RQ_OK && !s1.lease_held &&
          s1.authority_losses == s0.authority_losses + 1 && n1 == 1 && x[0].code == RQ_ACC_OK &&
          x[0].gate == RQ_REJ_NO_AUTHORITY && g2.transitions == g0.transitions && g2.state == g0.state && rel == RQ_OK &&
          s2.lease_held && s2.lease_id != s0.lease_id && n2 == 1 && y[0].code == RQ_ACC_OK && y[0].gate == RQ_APPLIED &&
          g3.transitions == g0.transitions + 1, d);
}

/* Gate crash in one of the two publication windows, while rq_admit is commanding. */
static void a_gate_crash(uint32_t hook, int want_exit, const char *name)
{
    char d[800];
    evr_t x[1];
    rq_gate_status_t g0, g1;
    g_status(FD, &g0);
    rq_admit_status_t s0, s1; a_status(&s0);
    const char *want = g0.state == RQ_S1 ? "0" : "1";
    rq_gate_hook_t h = { 1, 0, hook };
    int arm = devctl(FD, DCMD_RQ_TEST_ARM, &h, sizeof h, NULL);
    int n = synth(hook == RQ_HOOK_CRASH_AFTER_COMMIT ? "gate_crash_after_commit" : "gate_crash_after_journal_file",
                  1, EV_SQ++, 1, want, 8000, 0, x, 1);
    int gexit = reap_gate();
    int up = start_gate();
    g_reopen();
    for (int i = 0; i < 150; i++) {                                     /* admission reconnects and retries */
        a_status(&s1);
        if (s1.lease_held && s1.last_retry_code != s0.last_retry_code) break;
        if (s1.lease_held && s1.last_retry_tid != s0.last_retry_tid) break;
        MSLEEP(20);
    }
    a_status(&s1);
    g_status(FD, &g1);
    int ok_rec = hook == RQ_HOOK_CRASH_AFTER_COMMIT ? g1.recovered_unpublished == 1 : g1.recovered_unpublished == 0;
    snprintf(d, sizeof d, "arm=%d event -> %s gate_result=%s | gate exit=%d respawn=%d epoch %u->%u recovery=%s state S%u->S%u "
             "transitions %" PRIu64 "->%" PRIu64 " wal_seq=%" PRIu64 " recovered_unpublished=%u unprovenanced=%u | admit "
             "retry with same identity -> %s tid %" PRIu64 " lease_held=%u",
             arm, n ? cn(x[0].code) : "-", n ? (x[0].gate < 0 ? "UNKNOWN" : cn(x[0].gate)) : "-", gexit, up, g0.epoch,
             g1.epoch, cn((int)g1.recovery_status), g0.state, g1.state, g0.transitions, g1.transitions, g1.wal_seq,
             g1.recovered_unpublished, g1.unprovenanced, cn(s1.last_retry_code), s1.last_retry_tid, s1.lease_held);
    check(name, arm == EOK && n == 1 && x[0].code == RQ_ACC_OK && x[0].gate == -1 && gexit == want_exit && up == 0 &&
          g1.epoch == g0.epoch + 1 && g1.recovery_status == RQ_RECOVER_OK && g1.state != g0.state &&
          g1.transitions == g0.transitions + 1 && ok_rec && g1.unprovenanced == 0 &&
          s1.last_retry_code == RQ_DUPLICATE && s1.last_retry_tid == g1.wal_seq && s1.lease_held, d);
}

static void a_corrupt_ckpt(void)
{
    char d[400], path[200];
    evr_t x[1];
    stop_admit(SIGKILL);
    snprintf(path, sizeof path, "/dev/shmem/rq-%s-rq_admit.ckpt", g_run);
    int f = open(path, O_RDWR), okc = 0;
    uint8_t b[2];
    if (f >= 0 && pread(f, &b[0], 1, 18) == 1 && pread(f, &b[1], 1, 18 + RQ_CKPT_SLOT) == 1) {
        b[0] ^= 0x5A; b[1] ^= 0x5A;                                     /* both A/B slots */
        okc = pwrite(f, &b[0], 1, 18) == 1 && pwrite(f, &b[1], 1, 18 + RQ_CKPT_SLOT) == 1;
    }
    if (f >= 0) close(f);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    int up = start_admit();
    rq_admit_status_t s; a_status(&s);
    int n = synth("after_corrupt_checkpoint", 1, EV_SQ++, 1, "1", 3000, 0, x, 1);
    g_status(FD, &g1);
    snprintf(d, sizeof d, "corrupted=%d restart=%d ckpt=%s locked=%u lease_held=%u | fresh event -> %s | gate transitions %"
             PRIu64 "->%" PRIu64, okc, up, cn((int)s.ckpt_status), s.locked, s.lease_held, n ? cn(x[0].code) : "-",
             g0.transitions, g1.transitions);
    check("A_CORRUPT_CKPT_FAILS_CLOSED", okc && up == 0 && s.ckpt_status == RQ_RECOVER_INVALID && s.locked &&
          !s.lease_held && n == 1 && x[0].code == RQ_REJ_LOCKED && g1.transitions == g0.transitions, d);
}

static const char *APP_EXPECT =
    "\"A_APP_START\",\"A_NORMAL_ADMISSION\",\"A_STALE_REJECTED\",\"A_MALFORMED_REJECTED\",\"A_ADMIT_RESTART_WATERMARK\","
    "\"A_OLD_EVENTS_REJECTED_AFTER_RESTART\",\"A_FRESH_REQUALIFICATION\",\"A_AUTHORITY_EXPIRED\","
    "\"A_GATE_CRASH_COMMIT_RECOVERED\",\"A_JOURNAL_FILE_CONSOLE_INTERRUPTION\",\"A_CORRUPT_CKPT_FAILS_CLOSED\"";

static int run_app(void)
{
    char line[1400];
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    snprintf(g_run, sizeof g_run, "a3b-%ld-%d", (long)rt.tv_sec, (int)getpid());
    int n = snprintf(line, sizeof line,
        "RQB1 {\"v\":1,\"run\":\"%s\",\"scenario\":\"app3b2\",\"expect\":[%s],\"abl\":[],\"jdir\":\"/dev/shmem\","
        "\"persistence_scope\":\"process-restart\"}\n", g_run, APP_EXPECT);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    if (rq_journal_open(&J, "/dev/shmem", "rq_ctl", g_run, "", 1) != 0) {
        n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":false,\"why\":\"journal open failed\"}\n", g_run);
        (void)!write(STDOUT_FILENO, line, (size_t)n);
        return 1;
    }
    FD = -1;
    EV_SQ = 1;
    a_start();
    if (n_fail == 0) {
        a_normal();
        a_stale();
        a_malformed();
        a_restart();
        a_old_after_restart();
        a_requal();
        a_expired_authority();
        a_gate_crash(RQ_HOOK_CRASH_AFTER_COMMIT, 99, "A_GATE_CRASH_COMMIT_RECOVERED");
        a_gate_crash(RQ_HOOK_CRASH_AFTER_JOURNAL_FILE, 98, "A_JOURNAL_FILE_CONSOLE_INTERRUPTION");
        a_corrupt_ckpt();
    }
    stop_admit(SIGTERM);
    if (FD >= 0) close(FD);
    kill_gate(SIGTERM);
    rq_jrec_t r;
    rq_jrec_begin(&r, "SUMMARY");
    rq_jrec_u64(&r, "pass", (uint64_t)n_pass);
    rq_jrec_u64(&r, "fail", (uint64_t)n_fail);
    (void)rq_jrec_emit(&J, &r, NULL, 0);
    rq_journal_close(&J);
    char counts[1024];
    long total = rq_journal_dump("/dev/shmem", g_run, counts, sizeof counts);
    n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":%s,\"files\":%s,\"dump_lines\":%ld}\n",
                 g_run, total >= 0 ? "true" : "false", total >= 0 ? counts : "{}", total);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    return n_fail ? 1 : 0;
}

/* ======================= Phase 3C: scenario edge3c ======================= */
static void e_stale_disarm(void)
{
    char d[600] = "short-lived events ";
    evr_t r[3], q[1];
    int n = synth("short_lived_qualify", 1, EV_SQ, 3, "1", 500, 0, r, 3);
    EV_SQ += 3;
    rq_admit_status_t s0, s1; a_status(&s0);
    MSLEEP(900);                                                        /* input goes stale */
    a_status(&s1);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    int m = synth("after_stale_gap", 1, EV_SQ++, 1, "0", 3000, 0, q, 1);
    g_status(FD, &g1);
    ev_str(d, sizeof d, r, n);
    size_t o = strlen(d);
    snprintf(d + o, sizeof d - o, " | armed before gap=%u after 900 ms gap: armed=%u accepted_since_start=%u | next fresh event "
             "(asks S0, gate S%u) -> %s/%s | gate transitions %" PRIu64 "->%" PRIu64, s0.armed, s1.armed,
             s1.accepted_since_start, g0.state, m ? cn(q[0].code) : "-", m ? (q[0].gate ? cn(q[0].gate) : "none") : "-",
             g0.transitions, g1.transitions);
    check("E_STALE_INPUT_DISARMS", n == 3 && r[2].code == RQ_ACC_OK && r[2].gate == RQ_APPLIED && s0.armed && !s1.armed &&
          s1.accepted_since_start == 0 && g0.state == RQ_S1 && m == 1 && q[0].code == RQ_ACC_REQUALIFYING &&
          q[0].gate == 0 && g1.transitions == g0.transitions, d);
}

static void e_clock_regression(void)
{
    char d[700] = "requalify ";
    evr_t r[2], x[1];
    int n = synth("requalify_after_stale", 1, EV_SQ, 2, "0", 8000, 0, r, 2);
    EV_SQ += 2;
    rq_admit_status_t s0, s1; a_status(&s0);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    int c = name_open(RQ_ADMIT_NAME, 0), arm = -1;
    if (c != -1) {
        rq_admit_test_clock_t t = { RQ_MSG_TEST_CLOCK, 1, 5000 };
        arm = MsgSend(c, &t, sizeof t, NULL, 0) == -1 ? errno : EOK;
        name_close(c);
    }
    MSLEEP(400);                                                        /* next ticks see time go backwards */
    a_status(&s1);
    int m = synth("after_clock_regression", 1, EV_SQ++, 1, "1", 8000, 0, x, 1);
    g_status(FD, &g1);
    ev_str(d, sizeof d, r, n);
    size_t o = strlen(d);
    snprintf(d + o, sizeof d - o, " | armed=%u lease_held=%u | simulated 5000 ms clock regression: arm=%d -> locked=%u armed=%u "
             "lease_held=%u (gate lease_held=%u) | fresh event -> %s | gate transitions %" PRIu64 "->%" PRIu64,
             s0.armed, s0.lease_held, arm, s1.locked, s1.armed, s1.lease_held, g1.lease_held, m ? cn(x[0].code) : "-",
             g0.transitions, g1.transitions);
    check("E_CLOCK_REGRESSION_FAILS_CLOSED", n == 2 && r[1].code == RQ_ACC_OK && r[1].gate == RQ_APPLIED && s0.armed &&
          s0.lease_held && arm == EOK && s1.locked && !s1.armed && !s1.lease_held && !g1.lease_held && m == 1 &&
          x[0].code == RQ_REJ_LOCKED && g1.transitions == g0.transitions, d);
}

static void e_provenance_alarm(void)
{
    char d[600], path[200];
    int code;
    stop_admit(SIGTERM);
    rq_gate_status_t g0, g1; g_status(FD, &g0);
    int kexit = kill_gate(SIGKILL);
    snprintf(path, sizeof path, "/dev/shmem/rq-%s-rq_gate.wal", g_run);
    struct stat st;
    int okt = stat(path, &st) == 0 && st.st_size >= (off_t)RQ_WAL_REC &&
              truncate(path, st.st_size - (off_t)RQ_WAL_REC) == 0;         /* drop the last committed record */
    int up = start_gate();
    g_reopen();
    g_status(FD, &g1);
    uint64_t l = 0;
    g_lease(FD, DCMD_RQ_ACQUIRE, &l, 1000, &code);
    snprintf(d, sizeof d, "before: transitions=%" PRIu64 " wal_seq=%" PRIu64 " | SIGKILL exit=%d; last WAL record removed=%d "
             "(WAL %lld -> %lld bytes) | restart=%d recovery=%s unprovenanced=%u locked=%u wal_seq=%" PRIu64 " | acquire=%s",
             g0.transitions, g0.wal_seq, kexit, okt, (long long)st.st_size, (long long)st.st_size - RQ_WAL_REC, up,
             cn((int)g1.recovery_status), g1.unprovenanced, g1.locked, g1.wal_seq, cn(code));
    check("E_PROVENANCE_ALARM_LOCKS", kexit == 128 + SIGKILL && okt && up == 0 && g1.recovery_status == RQ_RECOVER_OK &&
          g1.unprovenanced == 1 && g1.locked && g1.wal_seq == g0.wal_seq - 1 && code == RQ_REJ_LOCKED, d);
}

static const char *EDGE_EXPECT =
    "\"A_APP_START\",\"E_STALE_INPUT_DISARMS\",\"E_CLOCK_REGRESSION_FAILS_CLOSED\",\"E_PROVENANCE_ALARM_LOCKS\"";

static int run_edge(void)
{
    char line[1000];
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    snprintf(g_run, sizeof g_run, "e3c-%ld-%d", (long)rt.tv_sec, (int)getpid());
    int n = snprintf(line, sizeof line,
        "RQB1 {\"v\":1,\"run\":\"%s\",\"scenario\":\"edge3c\",\"expect\":[%s],\"abl\":[],\"jdir\":\"/dev/shmem\","
        "\"persistence_scope\":\"process-restart\"}\n", g_run, EDGE_EXPECT);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    if (rq_journal_open(&J, "/dev/shmem", "rq_ctl", g_run, "", 1) != 0) {
        n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":false,\"why\":\"journal open failed\"}\n", g_run);
        (void)!write(STDOUT_FILENO, line, (size_t)n);
        return 1;
    }
    FD = -1;
    EV_SQ = 1;
    g_admit_hooks = 1;
    a_start();
    if (n_fail == 0) {
        e_stale_disarm();
        e_clock_regression();
        e_provenance_alarm();
    }
    stop_admit(SIGTERM);
    if (FD >= 0) close(FD);
    kill_gate(SIGTERM);
    rq_jrec_t r;
    rq_jrec_begin(&r, "SUMMARY");
    rq_jrec_u64(&r, "pass", (uint64_t)n_pass);
    rq_jrec_u64(&r, "fail", (uint64_t)n_fail);
    (void)rq_jrec_emit(&J, &r, NULL, 0);
    rq_journal_close(&J);
    char counts[1024];
    long total = rq_journal_dump("/dev/shmem", g_run, counts, sizeof counts);
    n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":%s,\"files\":%s,\"dump_lines\":%ld}\n",
                 g_run, total >= 0 ? "true" : "false", total >= 0 ? counts : "{}", total);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    return n_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s", argv[0]);
    snprintf(g_dir, sizeof g_dir, "%s", dirname(tmp));
    snprintf(g_gate_bin, sizeof g_gate_bin, "%s/rq_gate", g_dir);
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    if (argc >= 2 && !strcmp(argv[1], "all"))
        return run_all();
    if (argc >= 2 && !strcmp(argv[1], "app"))
        return run_app();
    if (argc >= 2 && !strcmp(argv[1], "edge"))
        return run_edge();
    if (argc >= 2 && !strcmp(argv[1], "status")) {
        int fd = open(RQ_GATE_PATH, O_RDONLY);
        rq_gate_status_t s;
        if (fd < 0 || g_status(fd, &s) != EOK) { perror("rq_ctl status"); return 1; }
        printf("state=S%u epoch=%u transitions=%" PRIu64 " wal_seq=%" PRIu64 " locked=%u lease_held=%u expires_in_ms=%" PRIu64 "\n",
               s.state, s.epoch, s.transitions, s.wal_seq, s.locked, s.lease_held, s.expires_in_ms);
        return 0;
    }
    fprintf(stderr, "usage: rq_ctl all | app | edge | status\n");
    return 2;
}
