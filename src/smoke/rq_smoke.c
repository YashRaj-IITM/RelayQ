/*
 * RelayQ Phase 3A — generic QNX feasibility smoke test (TARGET evidence).
 *
 * Exercises only generic OS mechanisms: a name_attach message server, a
 * resource manager with devctl, kernel timeouts, timer pulses, /dev/shmem
 * persistence across process invocations and console line integrity.
 * Contains no domain logic, no electrical parameters and no device I/O.
 *
 * Usage (root, from post_start):  rq_smoke all
 * Internal modes (re-exec'd):      rq_smoke ms|rm|probe|flood <run> <dir> [arg]
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>   /* before dispatch.h so RESMGR_OCB_T is iofunc_ocb_t */
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "relayq/rq_journal.h"

#define MS_NAME   "relayq_smoke_ms"
#define RM_PATH   "/dev/relayq_smoke"
#define SMK_TYPE  0x0350u            /* above _IO_MAX: private message range */
#define SMK_VER   1u
#define UID_UNPRIV 1001

enum { OP_ECHO = 1, OP_HANG = 2, OP_SHUTDOWN = 3 };

typedef struct {
    uint16_t type, version;
    uint8_t  op, rsv0[3];
    uint32_t claimed_uid;            /* deliberately untrusted */
    uint32_t arg;
    uint64_t sent_ns;
} smk_msg_t;                          /* 24 bytes */

typedef struct {
    int32_t  status;
    uint32_t seen_pid, seen_uid, claimed_uid;
    uint64_t age_ns;                  /* computed when the server HANDLED it */
    uint64_t handled_seq;
} smk_rep_t;

typedef struct {
    uint16_t version, rsv;
    uint32_t in_val;
    uint32_t out_pid, out_uid;
} rq_dc_t;
#define DCMD_RQ_SMOKE __DIOTF(_DCMD_MISC, 0x51, rq_dc_t)

static const char *g_self;
static rq_journal_t J;
static int g_checks_fail, g_checks_pass;

/* ------------------------------------------------------------------ */
static void check(const char *name, int pass, const char *detail)
{
    rq_jrec_t r;
    rq_jrec_begin(&r, "CHECK");
    rq_jrec_str(&r, "name", name);
    rq_jrec_str(&r, "result", pass ? "PASS" : "FAIL");
    rq_jrec_str(&r, "detail", detail ? detail : "");
    if (rq_jrec_emit(&J, &r, NULL, 0) != 0)
        pass = 0;
    if (pass) g_checks_pass++; else g_checks_fail++;
}

static void info(const char *name, const char *detail)
{
    rq_jrec_t r;
    rq_jrec_begin(&r, "INFO");
    rq_jrec_str(&r, "name", name);
    rq_jrec_str(&r, "detail", detail);
    (void)rq_jrec_emit(&J, &r, NULL, 0);
}

static pid_t spawn_self(const char *mode, const char *run, const char *dir, const char *arg)
{
    pid_t p = fork();
    if (p == 0) {
        execl(g_self, g_self, mode, run, dir, arg ? arg : "", (char *)NULL);
        _exit(127);
    }
    return p;
}

static int wait_exit(pid_t p)
{
    int st = 0;
    if (waitpid(p, &st, 0) != p) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

static int wait_path(const char *path, int ms)
{
    for (int i = 0; i < ms / 20; i++) {
        if (access(path, F_OK) == 0) return 0;
        usleep(20000);
    }
    return -1;
}

/* ================= message server (name_attach) ================= */
static int ms_main(const char *delay_ms_s)
{
    long delay_ms = strtol(delay_ms_s, NULL, 10);
    name_attach_t *att = name_attach(NULL, MS_NAME, 0);
    if (!att) {
        char d[96]; snprintf(d, sizeof d, "name_attach errno=%d", errno);
        check("MS_ATTACH", 0, d);
        return 1;
    }
    check("MS_ATTACH", 1, "name_attach ok");
    if (delay_ms > 0)
        usleep((useconds_t)delay_ms * 1000u);   /* senders queue meanwhile */

    union { struct _pulse pulse; uint16_t type; smk_msg_t m; char raw[512]; } buf;
    struct _msg_info64 mi;
    uint64_t handled = 0, disconnects = 0, unblocks = 0, rejected = 0;
    rcvid_t hang = 0;
    for (;;) {
        rcvid_t rcvid = MsgReceive(att->chid, &buf, sizeof buf, &mi);
        if (rcvid == -1) {
            if (errno == EINTR) continue;
            break;
        }
        if (rcvid == 0) {
            if (buf.pulse.code == _PULSE_CODE_DISCONNECT) {
                disconnects++;
                ConnectDetach(buf.pulse.scoid);
            } else if (buf.pulse.code == _PULSE_CODE_UNBLOCK) {
                unblocks++;
                if (hang) { MsgError(hang, ETIMEDOUT); hang = 0; }
            }
            continue;
        }
        if (buf.type == _IO_CONNECT) {          /* name_open handshake */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        uint64_t now = rq_now_ns();             /* handling time (correction 5) */
        if (mi.srcmsglen != sizeof(smk_msg_t)) { rejected++; MsgError(rcvid, EBADMSG); continue; }
        if (buf.m.type != SMK_TYPE)             { rejected++; MsgError(rcvid, ENOSYS); continue; }
        if (buf.m.version != SMK_VER)           { rejected++; MsgError(rcvid, ENOTSUP); continue; }
        if (buf.m.op < OP_ECHO || buf.m.op > OP_SHUTDOWN || buf.m.rsv0[0] || buf.m.rsv0[1] || buf.m.rsv0[2]) {
            rejected++; MsgError(rcvid, EINVAL); continue;
        }
        struct _client_info *ci = NULL;
        struct _client_info cinfo;
        uint32_t uid = UINT32_MAX;
        if (ConnectClientInfo(mi.scoid, &cinfo, 0) == EOK) { ci = &cinfo; uid = (uint32_t)ci->cred.euid; }
        smk_rep_t rep;
        memset(&rep, 0, sizeof rep);
        rep.seen_pid = (uint32_t)mi.pid;
        rep.seen_uid = uid;
        rep.claimed_uid = buf.m.claimed_uid;
        rep.age_ns = now >= buf.m.sent_ns ? now - buf.m.sent_ns : 0;
        rep.handled_seq = ++handled;
        if (buf.m.op == OP_HANG) { hang = rcvid; continue; }   /* never replied by design */
        if (buf.m.op == OP_SHUTDOWN) {
            /* drain pending disconnect pulses for up to 500 ms */
            uint64_t ns = 500000000ull;
            for (;;) {
                struct sigevent ev; SIGEV_UNBLOCK_INIT(&ev);
                TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &ev, &ns, NULL);
                struct _pulse p;
                if (MsgReceivePulse(att->chid, &p, sizeof p, NULL) == -1) break;
                if (p.code == _PULSE_CODE_DISCONNECT) { disconnects++; ConnectDetach(p.scoid); }
                if (p.code == _PULSE_CODE_UNBLOCK) unblocks++;
            }
            char d[160];
            snprintf(d, sizeof d, "disconnect_pulses=%" PRIu64 " expected_min_client_processes=%u unblock_pulses=%" PRIu64
                     " rejected=%" PRIu64, disconnects, buf.m.arg, unblocks, rejected);
            check("MS_DISCONNECT_PULSES", disconnects >= buf.m.arg, d);
            MsgReply(rcvid, EOK, &rep, sizeof rep);
            break;
        }
        MsgReply(rcvid, EOK, &rep, sizeof rep);
    }
    name_detach(att, 0);
    return 0;
}

static int ms_send(int coid, uint8_t op, uint32_t claimed, uint32_t arg, smk_rep_t *rep)
{
    smk_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = SMK_TYPE; m.version = SMK_VER; m.op = op;
    m.claimed_uid = claimed; m.arg = arg; m.sent_ns = rq_now_ns();
    memset(rep, 0, sizeof *rep);
    return (int)MsgSend(coid, &m, sizeof m, rep, sizeof *rep);
}

/* A queued client: connects, sends at once, reports what the server saw. */
static void queued_client(int idx, int out_fd)
{
    int coid = -1;
    for (int i = 0; i < 100 && coid == -1; i++) { coid = name_open(MS_NAME, 0); if (coid == -1) usleep(20000); }
    smk_rep_t rep;
    int rc = coid == -1 ? -1 : ms_send(coid, OP_ECHO, 0, (uint32_t)idx, &rep);
    uint64_t age = rc == -1 ? 0 : rep.age_ns;
    (void)!write(out_fd, &age, sizeof age);
    _exit(rc == -1 ? 1 : 0);
}

static void run_message_tests(const char *run, const char *dir)
{
    char d[200];
    /* --- queued senders: server sleeps 1500 ms before its first MsgReceive --- */
    pid_t srv = spawn_self("ms", run, dir, "1500");
    if (wait_path("/dev/name/local/" MS_NAME, 5000) != 0) {
        check("MS_QUEUED_SENDERS", 0, "server name never appeared");
        return;
    }
    int pfd[2];
    if (pipe(pfd) != 0) { check("MS_QUEUED_SENDERS", 0, "pipe failed"); return; }
    pid_t cl[3];
    for (int i = 0; i < 3; i++) {
        cl[i] = fork();
        if (cl[i] == 0) { close(pfd[0]); queued_client(i, pfd[1]); }
    }
    close(pfd[1]);
    int ok = 1, got = 0;
    uint64_t min_age = UINT64_MAX;
    for (int i = 0; i < 3; i++) {
        uint64_t age;
        if (read(pfd[0], &age, sizeof age) == (ssize_t)sizeof age) {
            got++;
            if (age < min_age) min_age = age;
        }
    }
    close(pfd[0]);
    for (int i = 0; i < 3; i++) if (wait_exit(cl[i]) != 0) ok = 0;
    snprintf(d, sizeof d, "clients=%d replies=%d min_age_at_handling_ms=%" PRIu64
             " (server idle 1500 ms before first receive)", 3, got, min_age == UINT64_MAX ? 0 : min_age / 1000000u);
    check("MS_QUEUED_SENDERS", ok && got == 3 && min_age >= 1000000000ull, d);

    /* --- server-derived identity vs client claim --- */
    int fds[2];
    if (pipe(fds) != 0) return;
    pid_t c = fork();
    if (c == 0) {
        close(fds[0]);
        int coid = name_open(MS_NAME, 0);              /* connect as root ... */
        if (setgid(UID_UNPRIV) != 0 || setuid(UID_UNPRIV) != 0) _exit(2);   /* ... then drop */
        smk_rep_t rep;
        uint32_t res[4] = { 0, 0, 0, 0 };
        if (coid != -1 && ms_send(coid, OP_ECHO, 0 /* claims root */, 0, &rep) != -1) {
            res[0] = 1; res[1] = rep.seen_uid; res[2] = rep.claimed_uid; res[3] = rep.seen_pid;
        }
        int coid2 = name_open(MS_NAME, 0);             /* fresh connection as uid 1001 */
        uint32_t res2 = UINT32_MAX;
        if (coid2 != -1 && ms_send(coid2, OP_ECHO, 0, 0, &rep) != -1) res2 = rep.seen_uid;
        (void)!write(fds[1], res, sizeof res);
        (void)!write(fds[1], &res2, sizeof res2);
        _exit(0);
    }
    close(fds[1]);
    uint32_t res[4] = { 0, 0, 0, 0 }, res2 = UINT32_MAX;
    ssize_t n1 = read(fds[0], res, sizeof res);
    ssize_t n2 = read(fds[0], &res2, sizeof res2);
    close(fds[0]);
    int cst = wait_exit(c);
    snprintf(d, sizeof d, "child_exit=%d sent=%u claimed_uid=%u server_seen_euid=%u server_seen_pid_matches=%d "
             "new_conn_seen_euid=%u", cst, res[0], res[2], res[1], res[3] == (uint32_t)c, res2);
    check("MS_IDENTITY_SERVER_DERIVED",
          n1 == (ssize_t)sizeof res && n2 == (ssize_t)sizeof res2 && cst == 0 && res[0] == 1 &&
          res[3] == (uint32_t)c && res2 == UID_UNPRIV, d);
    snprintf(d, sizeof d, "euid observed on a connection opened as root and used after setuid(1001): %u", res[1]);
    info("MS_IDENTITY_AFTER_SETUID", d);

    /* --- malformed messages are rejected by size/version/enum validation --- */
    int coid = name_open(MS_NAME, 0);
    smk_msg_t m;
    memset(&m, 0, sizeof m);
    m.type = SMK_TYPE; m.version = SMK_VER; m.op = OP_ECHO;
    smk_rep_t rep;
    long r_short = MsgSend(coid, &m, sizeof m - 1, &rep, sizeof rep); int e_short = errno;
    char big[sizeof m + 8]; memset(big, 0, sizeof big); memcpy(big, &m, sizeof m);
    long r_long = MsgSend(coid, big, sizeof big, &rep, sizeof rep); int e_long = errno;
    smk_msg_t bv = m; bv.version = 9;
    long r_ver = MsgSend(coid, &bv, sizeof bv, &rep, sizeof rep); int e_ver = errno;
    smk_msg_t be = m; be.op = 77;
    long r_enum = MsgSend(coid, &be, sizeof be, &rep, sizeof rep); int e_enum = errno;
    smk_msg_t br = m; br.rsv0[1] = 1;
    long r_rsv = MsgSend(coid, &br, sizeof br, &rep, sizeof rep); int e_rsv = errno;
    snprintf(d, sizeof d, "short=%ld/%d long=%ld/%d version=%ld/%d enum=%ld/%d reserved=%ld/%d",
             r_short, e_short, r_long, e_long, r_ver, e_ver, r_enum, e_enum, r_rsv, e_rsv);
    check("MS_VALIDATION", coid != -1 && r_short == -1 && e_short == EBADMSG && r_long == -1 && e_long == EBADMSG &&
          r_ver == -1 && e_ver == ENOTSUP && r_enum == -1 && e_enum == EINVAL && r_rsv == -1 && e_rsv == EINVAL, d);

    /* --- kernel timeout on a request the server never answers --- */
    struct sigevent ev; SIGEV_UNBLOCK_INIT(&ev);
    uint64_t to = 500000000ull;
    smk_msg_t hm = m; hm.op = OP_HANG;
    uint64_t t0 = rq_now_ns();
    hm.sent_ns = t0;
    /* TimerTimeout arms the very next kernel call: nothing may sit in between */
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, &ev, &to, NULL);
    long rcl = MsgSend(coid, &hm, sizeof hm, &rep, sizeof rep);
    int e_to = errno; int rc = (int)rcl;
    uint64_t el = (rq_now_ns() - t0) / 1000000u;
    snprintf(d, sizeof d, "rc=%d errno=%d elapsed_ms=%" PRIu64 " timeout_ms=500", rc, e_to, el);
    check("MS_TIMERTIMEOUT", rc == -1 && e_to == ETIMEDOUT && el >= 400, d);

    /* --- shutdown: one disconnect pulse per exited client PROCESS (per scoid,
     * not per coid): 3 queued clients + 1 identity child holding 2 connections.
     * Run 2 expected 5 (per-coid) and FAILED with 4; expectation corrected. --- */
    int rs = ms_send(coid, OP_SHUTDOWN, 0, 4, &rep);
    ConnectDetach(coid);
    int sst = wait_exit(srv);
    snprintf(d, sizeof d, "shutdown_rc=%d server_exit=%d", rs, sst);
    check("MS_SERVER_EXIT", rs != -1 && sst == 0, d);
}

/* ================= timer pulses ================= */
static void run_timer_test(void)
{
    char d[160];
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = chid == -1 ? -1 : ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, _PULSE_CODE_MINAVAIL + 5, 0x5157);
    timer_t tid;
    int ok = coid != -1 && timer_create(CLOCK_MONOTONIC, &ev, &tid) == 0;
    struct itimerspec it = { { 0, 100000000 }, { 0, 100000000 } };
    if (ok) ok = timer_settime(tid, 0, &it, NULL) == 0;
    int got = 0, mono = 1, codes = 1;
    uint64_t prev = 0, first = 0, last = 0;
    for (int i = 0; ok && i < 5; i++) {
        struct _pulse p;
        uint64_t ns = 2000000000ull;
        struct sigevent ue; SIGEV_UNBLOCK_INIT(&ue);
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &ue, &ns, NULL);
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) break;
        uint64_t t = rq_now_ns();
        if (p.code != _PULSE_CODE_MINAVAIL + 5 || p.value.sival_int != 0x5157) codes = 0;
        if (t <= prev) mono = 0;
        if (!first) first = t;
        last = t; prev = t; got++;
    }
    if (ok) timer_delete(tid);
    snprintf(d, sizeof d, "pulses=%d codes_ok=%d monotonic=%d span_ms=%" PRIu64, got, codes, mono,
             got > 1 ? (last - first) / 1000000u : 0);
    check("TIMER_PULSES", ok && got == 5 && codes && mono, d);
    if (coid != -1) ConnectDetach(coid);
    if (chid != -1) ChannelDestroy(chid);
}

/* ================= resource manager ================= */
static unsigned rm_closes;
static int rm_last_close_pid;

static int rm_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    static char buf[96];
    int n = snprintf(buf, sizeof buf, "closes=%u last_close_pid=%d\n", rm_closes, rm_last_close_pid);
    off_t off = ocb->offset;
    size_t nb = off >= n ? 0 : (size_t)(n - off);
    if (nb > msg->i.nbytes) nb = msg->i.nbytes;
    _IO_SET_READ_NBYTES(ctp, nb);
    if (nb == 0) return _RESMGR_NPARTS(0);
    SETIOV(ctp->iov, buf + off, nb);
    ocb->offset += (off_t)nb;
    return _RESMGR_NPARTS(1);
}

static int rm_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_devctl_default(ctp, msg, ocb);
    if (st != _RESMGR_DEFAULT) return st;
    if ((unsigned)msg->i.dcmd != (unsigned)DCMD_RQ_SMOKE) return ENOSYS;
    if (msg->i.nbytes != sizeof(rq_dc_t) ||
        ctp->info.srcmsglen != sizeof(msg->i) + sizeof(rq_dc_t)) return EINVAL;
    if (!(ocb->ioflag & _IO_FLAG_WR)) return EPERM;
    rq_dc_t *dc = (rq_dc_t *)_DEVCTL_DATA(msg->i);
    if (dc->version != 1 || dc->rsv != 0) return EINVAL;
    struct _client_info ci;
    dc->out_pid = (uint32_t)ctp->info.pid;
    dc->out_uid = ConnectClientInfo(ctp->info.scoid, &ci, 0) == EOK ? (uint32_t)ci.cred.euid : UINT32_MAX;
    dc->in_val = ~dc->in_val;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = sizeof(rq_dc_t);
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(rq_dc_t));
}

static int rm_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    rm_closes++;
    rm_last_close_pid = ctp->info.pid;
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static int rm_main(void)
{
    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t iof;
    static iofunc_attr_t attr;
    resmgr_attr_t ra;
    dispatch_t *dpp = dispatch_create();
    if (!dpp) { check("RM_ATTACH", 0, "dispatch_create failed"); return 1; }
    memset(&ra, 0, sizeof ra);
    ra.nparts_max = 1;
    ra.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.read = rm_read;
    iof.devctl = rm_devctl;
    iof.close_ocb = rm_close_ocb;
    iofunc_attr_init(&attr, S_IFCHR | 0644, NULL, NULL);
    attr.uid = 0;
    attr.gid = 0;
    int id = resmgr_attach(dpp, &ra, RM_PATH, _FTYPE_ANY, 0, &cf, &iof, &attr);
    char d[96];
    snprintf(d, sizeof d, "resmgr_attach id=%d errno=%d", id, id == -1 ? errno : 0);
    check("RM_ATTACH", id != -1, d);
    if (id == -1) return 1;
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) break;
        dispatch_handler(ctp);
    }
    return 0;
}

static int rm_devctl_call(int fd, uint32_t v, rq_dc_t *out, size_t nbytes)
{
    rq_dc_t dc;
    memset(&dc, 0, sizeof dc);
    dc.version = 1; dc.in_val = v;
    int rc = devctl(fd, DCMD_RQ_SMOKE, &dc, nbytes, NULL);
    if (out) *out = dc;
    return rc;
}

static void rm_read_status(unsigned *closes, int *pid)
{
    char b[96] = "";
    int fd = open(RM_PATH, O_RDONLY);
    *closes = 0; *pid = -1;
    if (fd < 0) return;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n > 0) { b[n] = '\0'; sscanf(b, "closes=%u last_close_pid=%d", closes, pid); }
}

static void run_resmgr_tests(const char *run, const char *dir)
{
    char d[200];
    pid_t srv = spawn_self("rm", run, dir, "");
    if (wait_path(RM_PATH, 5000) != 0) {
        check("RM_PATH_PRESENT", 0, "path never appeared; message-server fallback retained");
        kill(srv, SIGKILL); wait_exit(srv);
        return;
    }
    check("RM_PATH_PRESENT", 1, RM_PATH);

    /* devctl round trip with server-derived identity */
    int fd = open(RM_PATH, O_RDWR);
    rq_dc_t o; memset(&o, 0, sizeof o);
    int rc = fd < 0 ? -1 : rm_devctl_call(fd, 0x1234u, &o, sizeof o);
    snprintf(d, sizeof d, "open_fd=%d devctl_rc=%d out_val_ok=%d server_seen_pid_ok=%d server_seen_uid=%u",
             fd, rc, o.in_val == ~0x1234u, o.out_pid == (uint32_t)getpid(), o.out_uid);
    check("RM_DEVCTL_ROUNDTRIP", fd >= 0 && rc == EOK && o.in_val == ~0x1234u &&
          o.out_pid == (uint32_t)getpid() && o.out_uid == 0, d);
    /* devctl with wrong size is rejected */
    int rc_bad = fd < 0 ? -1 : rm_devctl_call(fd, 1, NULL, sizeof o - 4);
    snprintf(d, sizeof d, "devctl(nbytes=%zu) rc=%d", sizeof o - 4, rc_bad);
    check("RM_DEVCTL_BAD_SIZE", rc_bad == EINVAL, d);
    if (fd >= 0) close(fd);

    /* permission: uid 1001 may read (0644) but not open for write; RDONLY devctl refused */
    int pf[2];
    if (pipe(pf) == 0) {
        pid_t c = fork();
        if (c == 0) {
            close(pf[0]);
            int r[4] = { -1, -1, -1, -1 };
            if (setgid(UID_UNPRIV) == 0 && setuid(UID_UNPRIV) == 0) {
                r[0] = 0;
                int w = open(RM_PATH, O_RDWR); r[1] = w < 0 ? errno : 0; if (w >= 0) close(w);
                int ro = open(RM_PATH, O_RDONLY); r[2] = ro < 0 ? errno : 0;
                if (ro >= 0) { r[3] = rm_devctl_call(ro, 1, NULL, sizeof(rq_dc_t)); close(ro); }
            }
            (void)!write(pf[1], r, sizeof r);
            _exit(0);
        }
        close(pf[1]);
        int r[4] = { -1, -1, -1, -1 };
        ssize_t n = read(pf[0], r, sizeof r);
        close(pf[0]);
        wait_exit(c);
        snprintf(d, sizeof d, "setuid=%d open_rdwr_errno=%d open_rdonly_errno=%d rdonly_devctl_rc=%d",
                 r[0], r[1], r[2], r[3]);
        check("RM_PERMISSIONS", n == (ssize_t)sizeof r && r[0] == 0 && r[1] == EACCES && r[2] == 0 && r[3] == EPERM, d);
    }

    /* a client killed while holding an fd: server sees the close */
    unsigned c0; int p0;
    rm_read_status(&c0, &p0);
    int sp[2];
    if (pipe(sp) == 0) {
        pid_t c = fork();
        if (c == 0) {
            close(sp[0]);
            int h = open(RM_PATH, O_RDWR);
            char ok = h >= 0 ? 'y' : 'n';
            (void)!write(sp[1], &ok, 1);
            for (;;) pause();
        }
        close(sp[1]);
        char ok = 'n';
        (void)!read(sp[0], &ok, 1);
        close(sp[0]);
        kill(c, SIGKILL);
        wait_exit(c);
        /* Each status read closes its own fd after reporting, so after k reads
         * our own closes contribute exactly k; anything beyond is the kill. */
        unsigned c1 = c0; int p1 = -1, k = 0, extra = 0;
        for (int i = 0; i < 50 && extra < 1; i++) {
            usleep(20000);
            rm_read_status(&c1, &p1);
            k++;
            extra = (int)c1 - (int)c0 - k;
        }
        snprintf(d, sizeof d, "held_open=%c closes_before=%u closes_after=%u own_status_reads=%d "
                 "closes_attributed_to_kill=%d last_close_pid=%d killed_pid=%d", ok, c0, c1, k, extra, p1, (int)c);
        check("RM_CLOSE_ON_CLIENT_KILL", ok == 'y' && extra == 1, d);
    }

    /* server killed while a client holds an fd: record what the client observes */
    int h = open(RM_PATH, O_RDONLY);
    kill(srv, SIGKILL);
    int sst = wait_exit(srv);
    char b[16];
    ssize_t rr = h < 0 ? -2 : read(h, b, sizeof b);
    int e = errno;
    int ro = open(RM_PATH, O_RDONLY);
    int e2 = errno;
    snprintf(d, sizeof d, "server_exit=%d read_rc=%zd errno=%d(%s) reopen_rc=%d errno=%d(%s)",
             sst, rr, e, strerror(e), ro, e2, strerror(e2));
    check("RM_SERVER_DEATH_VISIBLE", h >= 0 && rr == -1 && ro == -1, d);
    if (h >= 0) close(h);
    if (ro >= 0) close(ro);
}

/* ================= probes ================= */
static int probe_main(void)
{
    rq_jrec_t r;
    rq_jrec_begin(&r, "PROBE");
    rq_jrec_u64(&r, "epoch", J.epoch);
    return rq_jrec_emit(&J, &r, NULL, 0) == 0 ? 0 : 1;
}

static int flood_main(const char *nstr)
{
    long n = strtol(nstr, NULL, 10);
    char pad[401];
    memset(pad, 'a' + (int)(getpid() % 26), sizeof pad - 1);
    pad[sizeof pad - 1] = '\0';
    for (long i = 0; i < n; i++) {
        rq_jrec_t r;
        rq_jrec_begin(&r, "FLOOD");
        rq_jrec_u64(&r, "i", (uint64_t)i);
        rq_jrec_str(&r, "pad", pad);
        if (rq_jrec_emit(&J, &r, NULL, 0) != 0) return 1;
    }
    return 0;
}

static void run_process_tests(const char *run, const char *dir)
{
    char d[200], path[256];
    /* journal epoch persisted in /dev/shmem across two separate processes */
    int a = wait_exit(spawn_self("probe", run, dir, ""));
    int b = wait_exit(spawn_self("probe", run, dir, ""));
    snprintf(path, sizeof path, "%s/rq-%s-smoke_probe.epoch", dir, run);
    FILE *f = fopen(path, "r");
    unsigned ep = 0;
    if (f) { if (fscanf(f, "%u", &ep) != 1) ep = 0; fclose(f); }
    snprintf(d, sizeof d, "probe_exits=%d,%d persisted_epoch=%u (expect 2); scope=process-restart only, "
             "/dev/shmem is RAM-backed and NOT durable across guest reboot", a, b, ep);
    check("SHMEM_PROCESS_RESTART_PERSISTENCE", a == 0 && b == 0 && ep == 2, d);

    /* two concurrent writers: console line integrity is judged by the host verifier */
    pid_t f1 = spawn_self("flood", run, dir, "1000");
    pid_t f2 = spawn_self("flood", run, dir, "1000");
    int e1 = wait_exit(f1), e2 = wait_exit(f2);
    snprintf(d, sizeof d, "writers=2 records_each=1000 exits=%d,%d (integrity judged by verifier V_MIRROR_EQUAL)", e1, e2);
    check("CONSOLE_FLOOD_WRITERS_DONE", e1 == 0 && e2 == 0, d);
}

/* ================= orchestrator ================= */
static const char *EXPECT =
    "\"MS_ATTACH\",\"MS_QUEUED_SENDERS\",\"MS_IDENTITY_SERVER_DERIVED\",\"MS_VALIDATION\","
    "\"MS_TIMERTIMEOUT\",\"MS_DISCONNECT_PULSES\",\"MS_SERVER_EXIT\",\"TIMER_PULSES\","
    "\"RM_ATTACH\",\"RM_PATH_PRESENT\",\"RM_DEVCTL_ROUNDTRIP\",\"RM_DEVCTL_BAD_SIZE\",\"RM_PERMISSIONS\","
    "\"RM_CLOSE_ON_CLIENT_KILL\",\"RM_SERVER_DEATH_VISIBLE\",\"SHMEM_PROCESS_RESTART_PERSISTENCE\","
    "\"CONSOLE_FLOOD_WRITERS_DONE\"";

static int all_main(void)
{
    char run[48], dir[96], line[1024];
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    snprintf(run, sizeof run, "s3a-%ld-%d", (long)rt.tv_sec, (int)getpid());
    snprintf(dir, sizeof dir, "/dev/shmem");   /* flat: files are rq-<run>-<proc>.* */
    int n = snprintf(line, sizeof line,
        "RQB1 {\"v\":1,\"run\":\"%s\",\"scenario\":\"smoke3a.v2\",\"expect\":[%s],\"abl\":[],\"jdir\":\"%s\","
        "\"persistence_scope\":\"process-restart\"}\n", run, EXPECT, dir);
    (void)!write(STDOUT_FILENO, line, (size_t)n);

    if (rq_journal_open(&J, dir, "smoke_main", run, "", 1) != 0) {
        n = snprintf(line, sizeof line, "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":false,\"why\":\"journal open failed at %s errno=%d\"}\n",
                     run, J.err_stage ? J.err_stage : "args", J.err_no);
        (void)!write(STDOUT_FILENO, line, (size_t)n);
        return 1;
    }
    run_message_tests(run, dir);
    run_timer_test();
    run_resmgr_tests(run, dir);
    run_process_tests(run, dir);

    rq_jrec_t r;
    rq_jrec_begin(&r, "SUMMARY");
    rq_jrec_u64(&r, "pass", (uint64_t)g_checks_pass);
    rq_jrec_u64(&r, "fail", (uint64_t)g_checks_fail);
    (void)rq_jrec_emit(&J, &r, NULL, 0);
    rq_journal_close(&J);

    char counts[1024];
    long total = rq_journal_dump(dir, run, counts, sizeof counts);
    n = snprintf(line, sizeof line,
        "RQE1 {\"v\":1,\"run\":\"%s\",\"complete\":%s,\"files\":%s,\"dump_lines\":%ld}\n",
        run, total >= 0 ? "true" : "false", total >= 0 ? counts : "{}", total);
    (void)!write(STDOUT_FILENO, line, (size_t)n);
    return g_checks_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
    g_self = argv[0];
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && strcmp(argv[1], "all") == 0)
        return all_main();
    if (argc < 4) {
        fprintf(stderr, "usage: rq_smoke all | <ms|rm|probe|flood> run dir [arg]\n");
        return 2;
    }
    const char *mode = argv[1], *run = argv[2], *dir = argv[3], *arg = argc > 4 ? argv[4] : "";
    char proc[24];
    snprintf(proc, sizeof proc, "smoke_%s", mode);
    if (strcmp(mode, "flood") == 0)
        snprintf(proc, sizeof proc, "smoke_flood%d", (int)(getpid() % 100000));
    if (rq_journal_open(&J, dir, proc, run, "", 1) != 0)
        return 3;
    int rc = 2;
    if (strcmp(mode, "ms") == 0) rc = ms_main(arg);
    else if (strcmp(mode, "rm") == 0) rc = rm_main();
    else if (strcmp(mode, "probe") == 0) rc = probe_main();
    else if (strcmp(mode, "flood") == 0) rc = flood_main(arg);
    rq_journal_close(&J);
    return rc;
}
