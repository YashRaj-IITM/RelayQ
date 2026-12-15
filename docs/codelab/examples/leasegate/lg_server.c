/*
 * lg_server — the codelab's resource manager: expiring, connection-bound
 * authority at /dev/codelab/leasegate.
 *
 * Written for the RelayQ codelab "Permission Has a Boundary". MIT License
 * (see the repository LICENSE). QNX 8.0 target only.
 *
 * Teaching example: the "protected action" is an abstract counter. Nothing
 * here is a safety mechanism, and no timing figure is a guarantee.
 *
 * Usage: lg_server [--allow-uid N]... [--debug-stall]
 *   --allow-uid N   uid that may be granted a lease (repeatable; default: 0)
 *   --debug-stall   enable DCMD_LG_STALL, which blocks the single dispatch
 *                   loop on purpose (used by the deadline experiment)
 *
 * Build with -DLG_EXPERIMENT_PULSE_ONLY to remove the synchronous deadline
 * check (Exercise 4). Never do this outside the experiment.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Step 4 — a custom OCB. IOFUNC_OCB_T must be defined BEFORE <sys/iofunc.h>
 * so that every iofunc/resmgr prototype uses our extended type. */
struct lg_ocb;
#define IOFUNC_OCB_T struct lg_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include "lg_policy.h"
#include "lg_proto.h"

struct lg_ocb {
    iofunc_ocb_t hdr;      /* must be first: the iofunc layer uses it       */
    uint64_t     conn_id;  /* one per open(); never reused by this process  */
};

static lg_lease_t g_lease;
static uint64_t   g_last_conn;
static timer_t    g_timer;
static uint32_t   g_allow[8];
static int        g_nallow;
static int        g_debug_stall;
static lg_status_t g_stats;          /* counters only; filled in on STATUS */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---------- Step 4: one OCB per open() ---------- */
static IOFUNC_OCB_T *lg_ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    (void)ctp; (void)attr;
    struct lg_ocb *o = calloc(1, sizeof *o);
    if (o)
        o->conn_id = ++g_last_conn;
    return o;
}

static void lg_ocb_free(IOFUNC_OCB_T *o)
{
    free(o);
}

/* ---------- Step 5: identity from the OCB and the kernel ---------- */
static int who_of(resmgr_context_t *ctp, const struct lg_ocb *ocb, lg_who_t *who)
{
    struct _client_info ci;
    if (ConnectClientInfo(ctp->info.scoid, &ci, 0) == -1)
        return errno ? errno : EACCES;           /* unknown caller: refuse */
    who->conn = ocb->conn_id;
    who->uid = (uint32_t)ci.cred.euid;
    return EOK;
}

static int uid_allowed(uint32_t uid)
{
    for (int i = 0; i < g_nallow; i++)
        if (g_allow[i] == uid)
            return 1;
    return 0;
}

/* ---------- Step 7: one-shot expiry timer ---------- */
static void arm_expiry_timer(void)
{
    struct itimerspec its;
    memset(&its, 0, sizeof its);                 /* all zero = disarm */
    if (g_lease.held) {
        its.it_value.tv_sec = (time_t)(g_lease.deadline_ns / 1000000000ull);
        its.it_value.tv_nsec = (long)(g_lease.deadline_ns % 1000000000ull);
    }
    /* Absolute CLOCK_MONOTONIC time: the same clock and the same number the
     * policy compares against. A deadline already in the past fires at once. */
    if (timer_settime(g_timer, TIMER_ABSTIME, &its, NULL) == -1)
        printf("leasegate: timer_settime failed errno=%d\n", errno);
}

static int on_expiry_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    uint64_t id = g_lease.lease_id;
    if (lg_expire_due(&g_lease, now_ns())) {
        g_stats.expiries_by_pulse++;
        printf("leasegate: EXPIRED lease=%" PRIu64 " via=pulse\n", id);
    } else if (g_lease.held) {
        arm_expiry_timer();     /* stale pulse from an earlier arming: re-arm */
    }
    return 0;
}

/* ---------- request handlers (called from io_devctl) ---------- */
static int check_lease_req(const lg_lease_req_t *r, int is_acquire)
{
    if (r->version != LG_PROTO_VERSION || r->rsv || r->rsv2 || r->result)
        return LG_E_BAD_REQUEST;
    if (is_acquire ? r->lease_id != 0 : r->term_ms != 0)
        return LG_E_BAD_REQUEST;
    return LG_OK;
}

/* Step 6 — granting bounded authority */
static void do_acquire(lg_who_t who, lg_lease_req_t *r)
{
    uint64_t now = now_ns();
    int res = check_lease_req(r, 1);
    if (res == LG_OK && !uid_allowed(who.uid))
        res = LG_E_NOT_ALLOWED;
    if (res == LG_OK) {
        uint64_t old = g_lease.lease_id;
        if (lg_expire_due(&g_lease, now)) {      /* overdue, pulse not yet handled */
            g_stats.expiries_inline++;
            printf("leasegate: EXPIRED lease=%" PRIu64 " via=acquire\n", old);
        }
        res = lg_grant(&g_lease, who, r->term_ms, now, &r->lease_id);
    }
    if (res == LG_OK) {
        g_stats.grants++;
        arm_expiry_timer();
        printf("leasegate: GRANTED lease=%" PRIu64 " conn=%" PRIu64 " uid=%" PRIu32 " term_ms=%" PRIu32 "\n",
               r->lease_id, who.conn, who.uid, r->term_ms);
    } else {
        r->lease_id = 0;
        printf("leasegate: GRANT_REFUSED conn=%" PRIu64 " uid=%" PRIu32 " result=%s\n",
               who.conn, who.uid, lg_result_name(res));
    }
    r->result = res;
}

static void do_release(lg_who_t who, lg_lease_req_t *r)
{
    int res = check_lease_req(r, 0);
    if (res == LG_OK)
        res = lg_release(&g_lease, who, r->lease_id);
    if (res == LG_OK) {
        g_stats.releases++;
        arm_expiry_timer();                      /* no lease held: disarms */
        printf("leasegate: RELEASED lease=%" PRIu64 " conn=%" PRIu64 "\n", r->lease_id, who.conn);
    }
    r->result = res;
}

/* Steps 8 and 9 — synchronous deadline check; suppress without authority */
static void do_command(lg_who_t who, lg_cmd_req_t *c)
{
    uint64_t now = now_ns();                     /* read when HANDLED, not when sent */
    int res = LG_OK;
    if (c->version != LG_PROTO_VERSION || c->rsv || c->rsv1 || c->rsv2 || c->result || c->applied)
        res = LG_E_BAD_REQUEST;
    if (res == LG_OK) {
#ifdef LG_EXPERIMENT_PULSE_ONLY
        /* EXPERIMENT ONLY: pretend time stands still, so only the pulse can
         * end authority. This reintroduces the bug Step 8 removes. */
        res = lg_authorize(&g_lease, who, c->lease_id, 0);
#else
        res = lg_authorize(&g_lease, who, c->lease_id, now);
#endif
    }
    if (res == LG_E_EXPIRED) {
        uint64_t id = g_lease.lease_id;
        lg_expire_due(&g_lease, now);            /* retire it now, consistently */
        g_stats.expiries_inline++;
        arm_expiry_timer();
        printf("leasegate: EXPIRED lease=%" PRIu64 " via=command\n", id);
    }
    if (res == LG_OK) {
        g_stats.applied++;                       /* the abstract protected action */
        printf("leasegate: APPLIED lease=%" PRIu64 " conn=%" PRIu64 " applied=%" PRIu64 "\n",
               c->lease_id, who.conn, g_stats.applied);
    } else {
        g_stats.suppressed++;
        printf("leasegate: SUPPRESSED claimed_lease=%" PRIu64 " conn=%" PRIu64 " uid=%" PRIu32 " result=%s\n",
               c->lease_id, who.conn, who.uid, lg_result_name(res));
    }
    c->result = res;
    c->applied = g_stats.applied;
}

static void do_status(lg_status_t *s)
{
    uint64_t now = now_ns();
    *s = g_stats;
    s->version = LG_PROTO_VERSION;
    s->held = g_lease.held && now < g_lease.deadline_ns;   /* report truth, not bookkeeping */
    s->lease_id = s->held ? g_lease.lease_id : 0;
    s->remaining_ms = s->held ? (g_lease.deadline_ns - now) / LG_NS_PER_MS : 0;
}

/* ---------- Step 3: the io_devctl handler ---------- */
static int lg_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    if (st != _RESMGR_DEFAULT)
        return st;

    size_t want;
    int inbound = 1;
    switch ((unsigned)msg->i.dcmd) {
    case (unsigned)DCMD_LG_STATUS:  want = sizeof(lg_status_t); inbound = 0; break;
    case (unsigned)DCMD_LG_ACQUIRE:
    case (unsigned)DCMD_LG_RELEASE: want = sizeof(lg_lease_req_t); break;
    case (unsigned)DCMD_LG_COMMAND: want = sizeof(lg_cmd_req_t); break;
    case (unsigned)DCMD_LG_STALL:   want = sizeof(lg_stall_req_t); break;
    default: return ENOSYS;
    }
    /* Framing: exact size, and for inbound data the whole message arrived. */
    if (msg->i.nbytes != want)
        return EINVAL;
    if (inbound && (ctp->info.srcmsglen < 0 ||
                    (size_t)ctp->info.srcmsglen != sizeof(msg->i) + want))
        return EINVAL;
    if (inbound && !(ocb->hdr.ioflag & _IO_FLAG_WR))
        return EBADF;                            /* changes need an O_WRONLY/O_RDWR open */

    void *data = _DEVCTL_DATA(msg->i);
    size_t reply = want;

    if ((unsigned)msg->i.dcmd == (unsigned)DCMD_LG_STATUS) {
        lg_status_t s;
        do_status(&s);
        memcpy(data, &s, sizeof s);
    } else if ((unsigned)msg->i.dcmd == (unsigned)DCMD_LG_STALL) {
        lg_stall_req_t q;
        memcpy(&q, data, sizeof q);
        if (!g_debug_stall)
            return EPERM;
        if (q.version != LG_PROTO_VERSION || q.rsv || q.ms == 0 || q.ms > 5000)
            return EINVAL;
        printf("leasegate: STALL %" PRIu32 " ms (dispatch loop blocked on purpose)\n", q.ms);
        struct timespec d = { (time_t)(q.ms / 1000u), (long)(q.ms % 1000u) * 1000000L };
        while (nanosleep(&d, &d) == -1 && errno == EINTR) { }
        reply = 0;                               /* __DIOT: nothing to send back */
    } else {
        lg_who_t who;
        int e = who_of(ctp, ocb, &who);
        if (e != EOK)
            return e;
        if ((unsigned)msg->i.dcmd == (unsigned)DCMD_LG_COMMAND) {
            lg_cmd_req_t c;
            memcpy(&c, data, sizeof c);
            do_command(who, &c);
            memcpy(data, &c, sizeof c);
        } else {
            lg_lease_req_t r;
            memcpy(&r, data, sizeof r);
            if ((unsigned)msg->i.dcmd == (unsigned)DCMD_LG_ACQUIRE)
                do_acquire(who, &r);
            else
                do_release(who, &r);
            memcpy(data, &r, sizeof r);
        }
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = (uint32_t)reply;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + reply);
}

/* ---------- Step 10: connection-close cleanup ---------- */
static int lg_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    uint64_t id = g_lease.lease_id;
    if (g_lease.held && g_lease.holder.conn == ocb->conn_id) {
        if (lg_expire_due(&g_lease, now_ns())) {
            g_stats.expiries_inline++;
            printf("leasegate: EXPIRED lease=%" PRIu64 " via=close\n", id);
        } else if (lg_drop_connection(&g_lease, ocb->conn_id)) {
            g_stats.revocations_on_close++;
            printf("leasegate: REVOKED lease=%" PRIu64 " conn=%" PRIu64 " via=close\n", id, ocb->conn_id);
        }
        arm_expiry_timer();
    }
    return iofunc_close_ocb_default(ctp, reserved, &ocb->hdr);
}

/* ---------- Step 3: setup and the dispatch loop ---------- */
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--allow-uid") && i + 1 < argc && g_nallow < 8)
            g_allow[g_nallow++] = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--debug-stall"))
            g_debug_stall = 1;
        else {
            fprintf(stderr, "usage: lg_server [--allow-uid N]... [--debug-stall]\n");
            return 2;
        }
    }
    if (g_nallow == 0)
        g_allow[g_nallow++] = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    lg_lease_init(&g_lease);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) { perror("dispatch_create"); return 1; }

    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t      io_funcs;
    static iofunc_funcs_t ocb_funcs = {
        .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = lg_ocb_calloc, .ocb_free = lg_ocb_free
    };
    static iofunc_mount_t mount;
    static iofunc_attr_t  attr;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.devctl = lg_devctl;
    io_funcs.close_ocb = lg_close_ocb;
    mount.funcs = &ocb_funcs;                    /* routes OCB allocation to us */
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mount;

    /* Step 7: timer -> pulse -> this dispatch loop. Set up BEFORE attaching
     * the path, so the server never serves without expiry delivery. */
    int pcode = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_expiry_pulse, NULL);
    int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (pcode == -1 || coid == -1) { perror("pulse_attach/message_connect"); return 1; }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, pcode, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &g_timer) == -1) { perror("timer_create"); return 1; }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, LG_PATH, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach");
        return 1;
    }
    printf("leasegate: ready path=%s debug_stall=%d allow_uid[0]=%" PRIu32 "\n",
           LG_PATH, g_debug_stall, g_allow[0]);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) { perror("dispatch_context_alloc"); return 1; }
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
}
