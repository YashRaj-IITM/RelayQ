/*
 * lg_client — command-line client and self-checking test for lg_server.
 * Written for the RelayQ codelab. MIT License (see the repository LICENSE).
 * QNX 8.0 target only.
 *
 *   lg_client status
 *   lg_client hold TERM_MS DURATION_MS   acquire, then send a command every
 *                                        100 ms for DURATION_MS and print
 *                                        each outcome with its timestamp
 *   lg_client selftest [--with-stall]    run the codelab assertions; prints
 *                                        one CHECK line each and a summary;
 *                                        exit status 0 only if none failed
 *
 * The principal checks (T7) need root, because they call setuid(). When run
 * as another user they are reported as SKIP, not PASS.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "lg_policy.h"
#include "lg_proto.h"

#define UNPRIV_UID 1001
#define MSLEEP(ms) usleep((useconds_t)(ms) * 1000u)

static int n_pass, n_fail, n_skip;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Negative values are devctl errnos (-errno); others are LG_* results. */
static const char *rn(int r)
{
    static char buf[4][24];
    static int k;
    if (r >= 0)
        return lg_result_name(r);
    k = (k + 1) % 4;
    snprintf(buf[k], sizeof buf[k], "errno=%d", -r);
    return buf[k];
}

static int cl_open(void)
{
    int fd = open(LG_PATH, O_RDWR);
    if (fd == -1)
        fprintf(stderr, "lg_client: open %s: %s\n", LG_PATH, strerror(errno));
    return fd;
}

static int cl_status(int fd, lg_status_t *s)
{
    memset(s, 0, sizeof *s);
    return devctl(fd, DCMD_LG_STATUS, s, sizeof *s, NULL);
}

static int cl_acquire(int fd, uint32_t term_ms, uint64_t *id)
{
    lg_lease_req_t r;
    memset(&r, 0, sizeof r);
    r.version = LG_PROTO_VERSION;
    r.term_ms = term_ms;
    int e = devctl(fd, DCMD_LG_ACQUIRE, &r, sizeof r, NULL);
    if (e != EOK)
        return -e;
    *id = r.lease_id;
    return r.result;
}

static int cl_release(int fd, uint64_t id)
{
    lg_lease_req_t r;
    memset(&r, 0, sizeof r);
    r.version = LG_PROTO_VERSION;
    r.lease_id = id;
    int e = devctl(fd, DCMD_LG_RELEASE, &r, sizeof r, NULL);
    return e != EOK ? -e : r.result;
}

static int cl_command(int fd, uint64_t id)
{
    lg_cmd_req_t c;
    memset(&c, 0, sizeof c);
    c.version = LG_PROTO_VERSION;
    c.lease_id = id;
    int e = devctl(fd, DCMD_LG_COMMAND, &c, sizeof c, NULL);
    return e != EOK ? -e : c.result;
}

static int cl_stall(int fd, uint32_t ms)
{
    lg_stall_req_t q;
    memset(&q, 0, sizeof q);
    q.version = LG_PROTO_VERSION;
    q.ms = ms;
    int e = devctl(fd, DCMD_LG_STALL, &q, sizeof q, NULL);
    return e != EOK ? -e : 0;
}

static void check(const char *name, int pass, const char *detail)
{
    printf("CHECK %-26s %s  %s\n", name, pass ? "PASS" : "FAIL", detail);
    if (pass) n_pass++; else n_fail++;
}

static void skip(const char *name, const char *why)
{
    printf("CHECK %-26s SKIP  %s\n", name, why);
    n_skip++;
}

/* ---------------- the assertions ---------------- */

/* T1: a granted lease authorises commands on the granting connection. */
static void t1_grant_authorizes(int fd)
{
    char d[200]; uint64_t id = 0; lg_status_t s0, s1;
    cl_status(fd, &s0);
    int a = cl_acquire(fd, 2000, &id);
    int c = cl_command(fd, id);
    cl_status(fd, &s1);
    int r = cl_release(fd, id);
    snprintf(d, sizeof d, "acquire=%s id=%" PRIu64 " command=%s applied %" PRIu64 "->%" PRIu64 " release=%s",
             rn(a), id, rn(c), s0.applied, s1.applied, rn(r));
    check("T1_GRANT_AUTHORIZES", a == LG_OK && id != 0 && c == LG_OK &&
          s1.applied == s0.applied + 1 && r == LG_OK, d);
}

/* T2: without a lease, commands are suppressed and the counter does not move. */
static void t2_no_lease_suppressed(int fd)
{
    char d[200]; uint64_t id = 0; lg_status_t s0, s1;
    cl_acquire(fd, 2000, &id);
    cl_release(fd, id);                          /* id is now a retired lease */
    cl_status(fd, &s0);
    int c1 = cl_command(fd, id);
    int c2 = cl_command(fd, 0);
    cl_status(fd, &s1);
    snprintf(d, sizeof d, "retired_id=%s zero_id=%s applied %" PRIu64 "->%" PRIu64 " suppressed %" PRIu64 "->%" PRIu64,
             rn(c1), rn(c2), s0.applied, s1.applied, s0.suppressed, s1.suppressed);
    check("T2_NO_LEASE_SUPPRESSED", c1 == LG_E_NO_LEASE && c2 == LG_E_NO_LEASE &&
          s1.applied == s0.applied && s1.suppressed == s0.suppressed + 2, d);
}

/* T3: a guessed lease id is not authority. */
static void t3_wrong_lease(int fd)
{
    char d[200]; uint64_t id = 0;
    int a = cl_acquire(fd, 2000, &id);
    int c = cl_command(fd, id + 1);
    int r = cl_release(fd, id);
    snprintf(d, sizeof d, "acquire=%s command(id+1)=%s release=%s", rn(a), rn(c), rn(r));
    check("T3_GUESSED_ID_REJECTED", a == LG_OK && c == LG_E_WRONG_LEASE && r == LG_OK, d);
}

/* T4: same process, same uid, DIFFERENT open(): not the holder. */
static void t4_other_connection(int fd)
{
    char d[240]; uint64_t id = 0, id2 = 0;
    int a = cl_acquire(fd, 2000, &id);
    int fd2 = cl_open();
    int c = cl_command(fd2, id);
    int b = cl_acquire(fd2, 2000, &id2);
    int r2 = cl_release(fd2, id);
    int c_own = cl_command(fd, id);              /* the holder is unaffected */
    int r = cl_release(fd, id);
    close(fd2);
    snprintf(d, sizeof d, "acquire=%s | other conn: command=%s acquire=%s release=%s | holder: command=%s release=%s",
             rn(a), rn(c), rn(b), rn(r2), rn(c_own), rn(r));
    check("T4_OTHER_CONNECTION", a == LG_OK && fd2 >= 0 && c == LG_E_NOT_HOLDER && b == LG_E_BUSY &&
          r2 == LG_E_NOT_HOLDER && c_own == LG_OK && r == LG_OK, d);
}

/* T5: with no further requests, the timer pulse retires the lease. */
static void t5_expiry_by_pulse(int fd)
{
    char d[260]; uint64_t id = 0; lg_status_t s0, s1;
    cl_status(fd, &s0);
    int a = cl_acquire(fd, 300, &id);
    int before = cl_command(fd, id);
    MSLEEP(700);                                 /* send nothing in between */
    cl_status(fd, &s1);
    int after = cl_command(fd, id);
    snprintf(d, sizeof d, "acquire(300ms)=%s command_within=%s | after 700 ms idle: held=%u "
             "expiries_by_pulse %" PRIu32 "->%" PRIu32 " command_after=%s",
             rn(a), rn(before), s1.held, s0.expiries_by_pulse, s1.expiries_by_pulse, rn(after));
    check("T5_EXPIRY_BY_PULSE", a == LG_OK && before == LG_OK && s1.held == 0 &&
          s1.expiries_by_pulse == s0.expiries_by_pulse + 1 && after == LG_E_NO_LEASE, d);
}

/* T6: if the holder dies, closing its connection revokes the lease. */
static void t6_close_revokes(int fd)
{
    char d[300]; lg_status_t s0, s1; int pf[2]; uint64_t child_id = 0, id = 0;
    cl_status(fd, &s0);
    if (pipe(pf) != 0) { check("T6_CLOSE_REVOKES", 0, "pipe failed"); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(pf[0]);
        int f = cl_open();
        uint64_t x = 0;
        cl_acquire(f, 10000, &x);                /* 10 s: far longer than the test */
        (void)!write(pf[1], &x, sizeof x);
        for (;;) pause();                        /* hold it until killed */
    }
    close(pf[1]);
    (void)!read(pf[0], &child_id, sizeof child_id);
    close(pf[0]);
    int busy = cl_acquire(fd, 1000, &id);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    int polls = 0;
    for (; polls < 100; polls++) {               /* close is asynchronous to us */
        cl_status(fd, &s1);
        if (s1.revocations_on_close > s0.revocations_on_close) break;
        MSLEEP(10);
    }
    int a = cl_acquire(fd, 1000, &id);
    int stolen = cl_command(fd, child_id);
    cl_release(fd, id);
    snprintf(d, sizeof d, "child lease=%" PRIu64 " | while alive: acquire=%s | after SIGKILL: revocations %"
             PRIu32 "->%" PRIu32 " held=%u polls=%d | acquire=%s | dead holder's id on our conn=%s",
             child_id, rn(busy), s0.revocations_on_close, s1.revocations_on_close, s1.held, polls, rn(a), rn(stolen));
    check("T6_CLOSE_REVOKES", child_id != 0 && busy == LG_E_BUSY &&
          s1.revocations_on_close == s0.revocations_on_close + 1 && s1.held == 0 &&
          a == LG_OK && stolen == LG_E_WRONG_LEASE, d);
}

/* T7: the uid is captured at grant time; a uid outside the list is refused. */
static void t7_principal_bound(void)
{
    char d[260]; int pf[2]; int r[4] = { -99, -99, -99, -99 };
    if (geteuid() != 0) { skip("T7_PRINCIPAL_BOUND", "needs root (uses setuid)"); return; }
    if (pipe(pf) != 0) { check("T7_PRINCIPAL_BOUND", 0, "pipe failed"); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(pf[0]);
        int f = cl_open();
        uint64_t x = 0, y = 0;
        r[0] = cl_acquire(f, 5000, &x);          /* granted to uid 0 */
        r[1] = cl_command(f, x);                 /* OK */
        if (setgid(UNPRIV_UID) == 0 && setuid(UNPRIV_UID) == 0) {
            r[2] = cl_command(f, x);             /* same connection, new euid */
            int g = cl_open();                   /* new connection as uid 1001 */
            r[3] = g >= 0 ? cl_acquire(g, 1000, &y) : -errno;
        }
        (void)!write(pf[1], r, sizeof r);
        _exit(0);                                /* exit closes f: lease revoked */
    }
    close(pf[1]);
    (void)!read(pf[0], r, sizeof r);
    close(pf[0]);
    waitpid(pid, NULL, 0);
    snprintf(d, sizeof d, "as uid0: acquire=%s command=%s | after setuid(%d) on same conn: command=%s | "
             "new conn as uid %d: acquire=%s", rn(r[0]), rn(r[1]), UNPRIV_UID, rn(r[2]), UNPRIV_UID, rn(r[3]));
    check("T7_PRINCIPAL_BOUND", r[0] == LG_OK && r[1] == LG_OK && r[2] == LG_E_NOT_HOLDER &&
          r[3] == LG_E_NOT_ALLOWED, d);
}

/* T8: a command that was SENT while the lease was valid, but HANDLED after
 * the deadline, is refused. Needs lg_server --debug-stall. */
static void t8_deadline_at_handling(int fd)
{
    char d[300]; uint64_t id = 0; lg_status_t s0, s1; int pf[2]; char go;
    for (int i = 0; i < 100; i++) {              /* let earlier closes settle */
        if (cl_status(fd, &s0) == EOK && !s0.held) break;
        MSLEEP(10);
    }
    if (pipe(pf) != 0) { check("T8_DEADLINE_AT_HANDLING", 0, "pipe failed"); return; }
    int a = cl_acquire(fd, 300, &id);
    uint64_t t0 = mono_ms();
    cl_status(fd, &s0);
    pid_t pid = fork();
    if (pid == 0) {
        close(pf[0]);
        int f = cl_open();
        (void)!write(pf[1], "g", 1);
        _exit(cl_stall(f, 800) == 0 ? 0 : 1);    /* blocks the server for 800 ms */
    }
    close(pf[1]);
    (void)!read(pf[0], &go, 1);
    close(pf[0]);
    MSLEEP(50);                                  /* the stall is now in progress */
    uint64_t sent = mono_ms() - t0;
    int c = cl_command(fd, id);                  /* queued behind the stall */
    uint64_t replied = mono_ms() - t0;
    int st = -1;
    waitpid(pid, &st, 0);
    cl_status(fd, &s1);
    snprintf(d, sizeof d, "acquire(300ms)=%s | command sent at +%" PRIu64 " ms, replied at +%" PRIu64
             " ms: %s | applied %" PRIu64 "->%" PRIu64 " stall_rc=%d",
             rn(a), sent, replied, rn(c), s0.applied, s1.applied,
             WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    check("T8_DEADLINE_AT_HANDLING", a == LG_OK && sent < 300 && replied >= 300 &&
          (c == LG_E_EXPIRED || c == LG_E_NO_LEASE) && s1.applied == s0.applied &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0, d);
}

static int selftest(int with_stall)
{
    int fd = cl_open();
    if (fd == -1)
        return 2;
    lg_status_t s;
    if (cl_status(fd, &s) != EOK || s.held) {
        fprintf(stderr, "lg_client: server busy or unreachable; start a fresh lg_server\n");
        return 2;
    }
    t1_grant_authorizes(fd);
    t2_no_lease_suppressed(fd);
    t3_wrong_lease(fd);
    t4_other_connection(fd);
    t5_expiry_by_pulse(fd);
    t6_close_revokes(fd);
    t7_principal_bound();
    if (with_stall)
        t8_deadline_at_handling(fd);
    else
        skip("T8_DEADLINE_AT_HANDLING", "run lg_server --debug-stall and selftest --with-stall");
    close(fd);
    printf("LEASEGATE SELFTEST: %d passed, %d failed, %d skipped\n", n_pass, n_fail, n_skip);
    return n_fail ? 1 : 0;
}

static int hold(uint32_t term_ms, uint32_t duration_ms)
{
    int fd = cl_open();
    if (fd == -1)
        return 2;
    uint64_t id = 0, t0 = mono_ms();
    int a = cl_acquire(fd, term_ms, &id);
    printf("+%5" PRIu64 " ms  acquire(%" PRIu32 " ms) -> %s lease=%" PRIu64 "\n", mono_ms() - t0, term_ms, rn(a), id);
    while (mono_ms() - t0 <= duration_ms) {
        int c = cl_command(fd, id);
        printf("+%5" PRIu64 " ms  command -> %s\n", mono_ms() - t0, rn(c));
        MSLEEP(100);
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "status")) {
        int fd = cl_open();
        lg_status_t s;
        if (fd == -1 || cl_status(fd, &s) != EOK)
            return 2;
        printf("held=%u lease=%" PRIu64 " remaining_ms=%" PRIu64 " applied=%" PRIu64 " suppressed=%" PRIu64
               " grants=%" PRIu32 " releases=%" PRIu32 " expiries_by_pulse=%" PRIu32 " expiries_inline=%" PRIu32
               " revocations_on_close=%" PRIu32 "\n",
               s.held, s.lease_id, s.remaining_ms, s.applied, s.suppressed, s.grants, s.releases,
               s.expiries_by_pulse, s.expiries_inline, s.revocations_on_close);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "hold"))
        return hold((uint32_t)strtoul(argv[2], NULL, 10), (uint32_t)strtoul(argv[3], NULL, 10));
    if (argc >= 2 && !strcmp(argv[1], "selftest"))
        return selftest(argc >= 3 && !strcmp(argv[2], "--with-stall"));
    fprintf(stderr, "usage: lg_client status | hold TERM_MS DURATION_MS | selftest [--with-stall]\n");
    return 2;
}
