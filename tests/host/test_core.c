/* RelayQ host-model tests (MODEL evidence: pure C11 core, no QNX involved). */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "relayq/rq_core.h"

static int g_fail, g_pass;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define MS(x) ((uint64_t)(x) * RQ_NS_PER_MS)

static const rq_conn_t A = { 101, 1000 }, A2 = { 102, 1000 }, B = { 201, 1001 };
static const rq_gate_policy_t P_OK = { false, false, false, false };

static rq_wire_cmd_t mk(uint64_t lease, uint64_t seq, uint8_t op, uint64_t gen)
{
    rq_wire_cmd_t c;
    memset(&c, 0, sizeof c);
    c.type = RQ_MSG_CMD; c.version = RQ_PROTO_VERSION; c.op = op;
    c.lease_id = lease; c.seq = seq; c.src_id = 1; c.src_epoch = 1;
    c.tal_ms = 3000; c.gen_ns = gen;
    return c;
}

/* deliver = decide + (WAL append) + commit; returns outcome */
static uint8_t g_wal[64 * 8192];
static size_t g_wal_len;
static int deliver(rq_gate_t *g, rq_conn_t c, rq_wire_cmd_t cmd, uint64_t now, rq_decision_t *d)
{
    rq_decision_t tmp;
    if (!d) d = &tmp;
    int o = rq_gate_decide(g, c, &cmd, now, d);
    if (o == RQ_APPLIED || o == RQ_NOOP_ALREADY) {
        rq_wal_rec_t r;
        rq_wal_from_decision(g, d, &r);
        rq_wal_encode(&r, g_wal + g_wal_len);
        g_wal_len += RQ_WAL_REC;
        rq_gate_commit(g, d);
    }
    return o;
}

static void test_validate(void)
{
    rq_wire_cmd_t c = mk(1ull << 32 | 1, 1, RQ_OP_TO_S1, 0), o;
    CHECK(rq_wire_cmd_validate(&c, sizeof c, &o) == RQ_OK);
    CHECK(rq_wire_cmd_validate(&c, sizeof c - 1, &o) == RQ_REJ_BAD_SIZE);
    CHECK(rq_wire_cmd_validate(&c, sizeof c + 1, &o) == RQ_REJ_BAD_SIZE);
    rq_wire_cmd_t x = c; x.version = 2;   CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_VERSION);
    x = c; x.type = 7;                     CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_ENUM);
    x = c; x.op = 3;                       CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_ENUM);
    x = c; x.op = 0;                       CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_ENUM);
    x = c; x.rsv2 = 1;                     CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_RESERVED);
    x = c; x.rsv4 = 1;                     CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_RESERVED);
    { uint8_t raw[64]; memcpy(raw, &c, 64); raw[12] = 0xFF;   /* byte that used to be hidden padding */
      CHECK(rq_wire_cmd_validate(raw, sizeof raw, &o) == RQ_REJ_BAD_RESERVED); }
    x = c; x.seq = 0;                      CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_ENUM);
    x = c; x.tal_ms = 0;                   CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_TAL);
    x = c; x.tal_ms = RQ_TAL_MAX_MS + 1;   CHECK(rq_wire_cmd_validate(&x, sizeof x, &o) == RQ_REJ_BAD_TAL);
    CHECK(rq_wire_cmd_validate(NULL, 0, &o) == RQ_REJ_BAD_SIZE);
    for (int i = -5; i < 120; i++) {       /* closed enum: names exist only for members */
        const char *n = rq_code_name(i);
        if (n) CHECK(strlen(n) > 0);
    }
    CHECK(rq_code_name(-1) == NULL && rq_code_name(77) == NULL);
}

static void test_time(void)
{
    CHECK(rq_time_check(100, 1, 100, false) == RQ_OK);
    CHECK(rq_time_check(101, 1, 100, false) == RQ_REJ_FUTURE_TS);
    CHECK(rq_time_check(0, 1, MS(1), false) == RQ_OK);                 /* age == tal accepted */
    CHECK(rq_time_check(0, 1, MS(1) + 1, false) == RQ_REJ_EXPIRED);     /* tal + 1 ns rejected */
    CHECK(rq_time_check(0, RQ_TAL_MAX_MS, UINT64_MAX, false) == RQ_REJ_EXPIRED); /* no overflow */
    CHECK(rq_time_check(UINT64_MAX, RQ_TAL_MAX_MS, UINT64_MAX, false) == RQ_OK);
    CHECK(rq_time_check(0, 0, 0, false) == RQ_REJ_BAD_TAL);
    CHECK(rq_time_check(0, RQ_TAL_MAX_MS + 1, 0, false) == RQ_REJ_BAD_TAL);
    CHECK(rq_time_check(0, 1, MS(5), true) == RQ_OK);                   /* skip_age keeps bounds */
    CHECK(rq_time_check(9, 1, 5, true) == RQ_REJ_FUTURE_TS);
}

static void test_lease(void)
{
    rq_lease_mgr_t m;
    rq_lease_init(&m, 7);
    int ex;
    CHECK(rq_lease_acquire(&m, A, 100, 0, &ex) == RQ_OK && ex == 0);
    uint64_t l1 = m.lease_id;
    CHECK((l1 >> 32) == 7);
    CHECK(rq_lease_acquire(&m, B, 100, 0, &ex) == RQ_REJ_HELD);
    CHECK(rq_lease_authorize(&m, A, l1, MS(99)) == RQ_OK);
    CHECK(rq_lease_authorize(&m, A, l1, MS(100)) == RQ_REJ_LEASE_EXPIRED);   /* now == expires */
    CHECK(rq_lease_authorize(&m, B, l1, MS(1)) == RQ_REJ_NOT_OWNER);
    CHECK(rq_lease_authorize(&m, A2, l1, MS(1)) == RQ_REJ_NOT_OWNER);       /* same uid, other connection */
    CHECK(rq_lease_renew(&m, B, l1, 100, MS(1)) == RQ_REJ_NOT_OWNER);
    CHECK(rq_lease_renew(&m, A, l1, 100, MS(50)) == RQ_OK);
    CHECK(rq_lease_authorize(&m, A, l1, MS(149)) == RQ_OK);
    CHECK(rq_lease_renew(&m, A, l1, 100, MS(150)) == RQ_REJ_LEASE_EXPIRED);
    CHECK(rq_lease_renew(&m, A, l1, 100, MS(151)) == RQ_REJ_LEASE_MISMATCH);  /* never revived */
    CHECK(rq_lease_authorize(&m, A, l1, MS(151)) == RQ_REJ_NO_AUTHORITY);
    CHECK(rq_lease_acquire(&m, B, 100, MS(200), &ex) == RQ_OK);
    CHECK(m.lease_id != l1);
    CHECK(rq_lease_on_close(&m, A) == 0);
    CHECK(rq_lease_on_close(&m, B) == 1);
    CHECK(rq_lease_authorize(&m, B, m.lease_id, MS(201)) == RQ_REJ_NO_AUTHORITY);
    CHECK(rq_lease_acquire(&m, A, 0, 0, &ex) == RQ_REJ_BAD_ENUM);
    CHECK(rq_lease_acquire(&m, A, RQ_LEASE_MAX_MS + 1, 0, &ex) == RQ_REJ_BAD_ENUM);
    CHECK(rq_lease_acquire(&m, A, 100, UINT64_MAX - 10, &ex) == RQ_REJ_EXHAUSTED);
    /* expiry retired on acquire */
    CHECK(rq_lease_acquire(&m, A, 1, MS(300), &ex) == RQ_OK);
    CHECK(rq_lease_acquire(&m, B, 1, MS(302), &ex) == RQ_OK && ex == 1);
    CHECK(rq_lease_poll_expiry(&m, MS(303)) == 1 && rq_lease_poll_expiry(&m, MS(304)) == 0);
    rq_lease_mgr_t z; rq_lease_init(&z, 0);
    CHECK(rq_lease_acquire(&z, A, 1, 0, &ex) == RQ_REJ_EXHAUSTED);
}

/* Correction 1: duplicate enforcement vs ordinary state-machine no-op. */
static void test_dedup_vs_noop(void)
{
    rq_gate_t g; uint64_t L; rq_decision_t d;
    rq_gate_policy_t abl_d = P_OK, abl_do = P_OK, abl_o = P_OK;
    abl_d.abl_dedup = true;
    abl_do.abl_dedup = abl_do.abl_order = true;
    abl_o.abl_order = true;

    /* (a) duplicate of the LATEST command: state already at target */
    for (int mode = 0; mode < 3; mode++) {
        const rq_gate_policy_t *p = mode == 0 ? &P_OK : mode == 1 ? &abl_d : &abl_do;
        g_wal_len = 0; rq_gate_init(&g, 1, p);
        rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
        rq_wire_cmd_t a = mk(L, 1, RQ_OP_TO_S1, 0);
        CHECK(deliver(&g, A, a, MS(1), &d) == RQ_APPLIED);
        uint64_t tid = d.tid;
        int o = deliver(&g, A, a, MS(2), &d);
        if (mode == 0) CHECK(o == RQ_DUPLICATE && d.tid == tid && d.orig_outcome == RQ_APPLIED);
        if (mode == 1) CHECK(o == RQ_REJ_OUT_OF_ORDER);        /* misclassified, not re-applied */
        if (mode == 2) CHECK(o == RQ_NOOP_ALREADY);            /* plain no-op masks it: NOT a failure */
        CHECK(g.transitions == 1);                             /* in every mode: no second transition */
    }
    /* (b) duplicate redelivered AFTER an intervening transition */
    for (int mode = 0; mode < 3; mode++) {
        const rq_gate_policy_t *p = mode == 0 ? &P_OK : mode == 1 ? &abl_d : &abl_do;
        g_wal_len = 0; rq_gate_init(&g, 1, p);
        rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
        rq_wire_cmd_t a = mk(L, 1, RQ_OP_TO_S1, 0), b = mk(L, 2, RQ_OP_TO_S0, 0);
        CHECK(deliver(&g, A, a, MS(1), NULL) == RQ_APPLIED);
        CHECK(deliver(&g, A, b, MS(2), NULL) == RQ_APPLIED);
        int o = deliver(&g, A, a, MS(3), &d);
        if (mode == 0) { CHECK(o == RQ_DUPLICATE); CHECK(g.transitions == 2 && g.state == RQ_S0); }
        if (mode == 1) { CHECK(o == RQ_REJ_OUT_OF_ORDER); CHECK(g.transitions == 2); } /* outcome misreport */
        if (mode == 2) { CHECK(o == RQ_APPLIED); CHECK(g.transitions == 3 && g.state == RQ_S1); } /* genuine 2nd transition of cmd a */
    }
    /* (c) never-delivered stale command released after newer ones */
    for (int mode = 0; mode < 2; mode++) {
        g_wal_len = 0; rq_gate_init(&g, 1, mode ? &abl_o : &P_OK);
        rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
        rq_wire_cmd_t held = mk(L, 1, RQ_OP_TO_S1, MS(1));
        CHECK(deliver(&g, A, mk(L, 2, RQ_OP_TO_S1, MS(1)), MS(2), NULL) == RQ_APPLIED);
        CHECK(deliver(&g, A, mk(L, 3, RQ_OP_TO_S0, MS(2)), MS(3), NULL) == RQ_APPLIED);
        int o = deliver(&g, A, held, MS(4), NULL);
        if (mode == 0) CHECK(o == RQ_REJ_OUT_OF_ORDER && g.state == RQ_S0);
        else           CHECK(o == RQ_APPLIED && g.state == RQ_S1);          /* stale reversal */
    }
    /* identity conflict: same id, different content */
    g_wal_len = 0; rq_gate_init(&g, 1, &P_OK);
    rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
    deliver(&g, A, mk(L, 1, RQ_OP_TO_S1, 0), MS(1), NULL);
    CHECK(deliver(&g, A, mk(L, 1, RQ_OP_TO_S0, 0), MS(2), NULL) == RQ_REJ_ID_CONFLICT);
}

/* Correction 3: authority bound to server-derived connection identity. */
static void test_binding(void)
{
    rq_gate_t g; uint64_t L;
    g_wal_len = 0; rq_gate_init(&g, 1, &P_OK);
    rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
    CHECK(deliver(&g, B, mk(L, 1, RQ_OP_TO_S1, 0), MS(1), NULL) == RQ_REJ_NOT_OWNER);
    CHECK(deliver(&g, A2, mk(L, 1, RQ_OP_TO_S1, 0), MS(1), NULL) == RQ_REJ_NOT_OWNER);
    CHECK(deliver(&g, A, mk(L, 1, RQ_OP_TO_S1, 0), MS(1), NULL) == RQ_APPLIED);
    CHECK(deliver(&g, B, mk(L, 1, RQ_OP_TO_S1, 0), MS(2), NULL) == RQ_REJ_NOT_OWNER); /* dedup hit, other principal */
    CHECK(deliver(&g, A, mk(L + 1, 1, RQ_OP_TO_S0, 0), MS(2), NULL) == RQ_REJ_NO_AUTHORITY); /* forged future session */
    CHECK(rq_lease_on_close(&g.lease, A) == 1);
    CHECK(deliver(&g, A, mk(L, 2, RQ_OP_TO_S0, MS(2)), MS(3), NULL) == RQ_REJ_NO_AUTHORITY);
    CHECK(g.transitions == 1);
    /* basis freshness checked at handling time */
    rq_gate_acquire(&g, A, 5000, MS(10), &L, NULL);
    CHECK(deliver(&g, A, mk(L, 1, RQ_OP_TO_S0, MS(10)), MS(10) + MS(3000) + 1, NULL) == RQ_REJ_STALE_BASIS);
    CHECK(deliver(&g, A, mk(L, 2, RQ_OP_TO_S0, MS(99)), MS(20), NULL) == RQ_REJ_FUTURE_TS);
}

static void test_lost_reply_and_recovery(void)
{
    rq_gate_t g, h; uint64_t L; rq_decision_t d; rq_recover_info_t info;
    for (int mode = 0; mode < 2; mode++) {
        rq_gate_policy_t p = P_OK; p.abl_dedup = mode == 1;
        g_wal_len = 0; rq_gate_init(&g, 1, &p);
        rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
        rq_wire_cmd_t a = mk(L, 1, RQ_OP_TO_S1, 0);
        /* crash after commit, before reply: WAL written, in-memory commit lost */
        CHECK(rq_gate_decide(&g, A, &a, MS(1), &d) == RQ_APPLIED);
        rq_wal_rec_t r; rq_wal_from_decision(&g, &d, &r);
        rq_wal_encode(&r, g_wal); g_wal_len = RQ_WAL_REC;
        CHECK(rq_gate_recover(&h, g_wal, g_wal_len, 2, &p, &info, NULL, NULL) == RQ_RECOVER_OK);
        CHECK(h.state == RQ_S1 && h.transitions == 1);
        uint64_t L2;
        CHECK(rq_gate_acquire(&h, A2, 5000, MS(2), &L2, NULL) == RQ_OK && (L2 >> 32) == 2);
        int o = deliver(&h, A2, a, MS(3), &d);   /* retry: same id, old session */
        if (mode == 0) CHECK(o == RQ_DUPLICATE && d.tid == 1);
        else           CHECK(o == RQ_REJ_FENCED);   /* outcome unknown, not re-applied */
        CHECK(h.transitions == 1);
    }
    /* fail-closed recovery cases */
    g_wal_len = 0; rq_gate_init(&g, 1, &P_OK);
    rq_gate_acquire(&g, A, 5000, 0, &L, NULL);
    for (uint64_t s = 1; s <= 4; s++)
        deliver(&g, A, mk(L, s, s % 2 ? RQ_OP_TO_S1 : RQ_OP_TO_S0, MS(s)), MS(s), NULL);
    CHECK(rq_gate_recover(&h, g_wal, 0, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_COLD);
    CHECK(rq_gate_recover(&h, g_wal, g_wal_len, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_OK && info.records == 4);
    CHECK(rq_gate_recover(&h, g_wal, g_wal_len - 10, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_TORN_TAIL && info.records == 3);
    uint8_t bad[64 * 4];
    memcpy(bad, g_wal, sizeof bad); bad[64 * 3 + 9] ^= 1;   /* corrupt final full record: torn tail */
    CHECK(rq_gate_recover(&h, bad, sizeof bad, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_TORN_TAIL && info.records == 3);
    memcpy(bad, g_wal, sizeof bad); bad[64 * 1 + 9] ^= 1;   /* corrupt middle record */
    CHECK(rq_gate_recover(&h, bad, sizeof bad, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_INVALID && h.locked);
    rq_wire_cmd_t any = mk(2ull << 32 | 1, 1, RQ_OP_TO_S0, 0);
    CHECK(rq_gate_decide(&h, A, &any, MS(9), &d) == RQ_REJ_LOCKED);
    CHECK(rq_gate_acquire(&h, A, 5000, MS(9), NULL, NULL) == RQ_REJ_LOCKED);
    uint8_t gap[64 * 2];
    memcpy(gap, g_wal, 64); memcpy(gap + 64, g_wal + 128, 64);   /* wal_seq 1,3 */
    CHECK(rq_gate_recover(&h, gap, sizeof gap, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_INVALID);
    CHECK(rq_gate_recover(&h, g_wal, g_wal_len, 1, &P_OK, &info, NULL, NULL) == RQ_RECOVER_INVALID); /* epoch not newer */
    CHECK(rq_gate_recover(&h, g_wal, g_wal_len, 0, &P_OK, &info, NULL, NULL) == RQ_RECOVER_INVALID);
    uint8_t one[64];
    rq_wal_rec_t r1; rq_wal_decode(g_wal, &r1); r1.transitions_after = 5; rq_wal_encode(&r1, one);
    CHECK(rq_gate_recover(&h, one, 64, 2, &P_OK, &info, NULL, NULL) == RQ_RECOVER_INVALID); /* CRC-valid but semantically inconsistent */
}

static void test_reconcile(void)
{
    uint64_t c[] = { 1, 2, 3 }, p[] = { 1, 3, 9 }, out[8]; size_t n;
    CHECK(rq_reconcile(c, 3, p, 3, out, &n) == 1 && n == 1 && out[0] == 2);
    CHECK(rq_reconcile(c, 3, c, 3, out, &n) == 0 && n == 0);
    CHECK(rq_reconcile(c, 3, NULL, 0, out, &n) == 0 && n == 3);
    uint64_t dup[] = { 2, 2 };
    CHECK(rq_reconcile(dup, 2, NULL, 0, out, &n) == 0 && n == 1);   /* never double-count */
}

static rq_evkey_t ev(uint32_t e, uint32_t st, uint32_t sq, uint64_t gen)
{
    rq_evkey_t k = { 1, e, st, sq, 3000, gen };
    return k;
}

static void test_admit_and_ckpt(void)
{
    rq_admit_t a; rq_wm_t c; rq_admit_policy_t p = { false, false, false };
    rq_admit_init(&a, 1, 2, NULL, false, &p);
    rq_evkey_t e1 = ev(1, 1, 0, MS(10));
    CHECK(rq_admit_check(&a, &e1, MS(20), &c) == RQ_OK);
    CHECK(rq_admit_commit(&a, &c, MS(20), 3000) == RQ_ACC_REQUALIFYING);
    CHECK(rq_admit_check(&a, &e1, MS(21), &c) == RQ_REJ_REPLAY);
    rq_evkey_t e2 = ev(1, 1, 1, MS(30));
    CHECK(rq_admit_check(&a, &e2, MS(31), &c) == RQ_OK);
    CHECK(rq_admit_commit(&a, &c, MS(31), 3000) == RQ_ACC_OK && a.armed);
    rq_evkey_t old = ev(0, 9, 9, MS(30));   CHECK(rq_admit_check(&a, &old, MS(32), &c) == RQ_REJ_OLD_EPOCH);
    rq_evkey_t fut = ev(1, 2, 0, MS(99));   CHECK(rq_admit_check(&a, &fut, MS(40), &c) == RQ_REJ_FUTURE_TS);
    rq_evkey_t stale = ev(1, 2, 0, MS(40)); CHECK(rq_admit_check(&a, &stale, MS(40) + MS(3000) + 1, &c) == RQ_REJ_EXPIRED);
    rq_evkey_t badtal = ev(1, 2, 0, MS(40)); badtal.tal_ms = 0; CHECK(rq_admit_check(&a, &badtal, MS(41), &c) == RQ_REJ_BAD_TAL);
    rq_evkey_t other = ev(1, 2, 0, MS(40)); other.src_id = 2; CHECK(rq_admit_check(&a, &other, MS(41), &c) == RQ_REJ_UNKNOWN_SOURCE);
    CHECK(rq_admit_tick(&a, MS(31) + MS(3000)) == 0);
    CHECK(rq_admit_tick(&a, MS(31) + MS(3000) + 1) == 1 && !a.armed);
    rq_evkey_t e3 = ev(1, 2, 0, MS(5000));
    CHECK(rq_admit_check(&a, &e3, MS(5000), &c) == RQ_OK);
    CHECK(rq_admit_commit(&a, &c, MS(5000), 3000) == RQ_ACC_REQUALIFYING);   /* requalify after stale */
    a.armed = true; CHECK(rq_admit_tick(&a, MS(1)) == 1 && a.locked);           /* clock regression */
    CHECK(rq_admit_check(&a, &e3, MS(6000), &c) == RQ_REJ_LOCKED);

    /* checkpoint A/B */
    uint8_t f[RQ_CKPT_FILE]; rq_wm_t w = { true, 1, 4, 2 }, r; uint64_t gen;
    memset(f, 0, sizeof f);
    CHECK(rq_ckpt_recover(f, 0, &r, &gen) == RQ_RECOVER_COLD);
    CHECK(rq_ckpt_recover(f, sizeof f, &r, &gen) == RQ_RECOVER_INVALID);       /* zeros: fail closed */
    rq_ckpt_encode(&w, 1, f + RQ_CKPT_SLOT);                                    /* gen 1 -> slot 1 */
    CHECK(rq_ckpt_recover(f, sizeof f, &r, &gen) == RQ_RECOVER_OK && gen == 1 && r.st_num == 4);
    rq_wm_t w2 = { true, 1, 5, 0 };
    rq_ckpt_encode(&w2, 2, f);                                                  /* gen 2 -> slot 0 */
    CHECK(rq_ckpt_recover(f, sizeof f, &r, &gen) == RQ_RECOVER_OK && gen == 2 && r.st_num == 5);
    f[3] ^= 0xFF;                                                               /* torn newest -> older */
    CHECK(rq_ckpt_recover(f, sizeof f, &r, &gen) == RQ_RECOVER_OK && gen == 1);
    f[RQ_CKPT_SLOT + 20] ^= 1;
    CHECK(rq_ckpt_recover(f, sizeof f, &r, &gen) == RQ_RECOVER_INVALID);
    CHECK(rq_ckpt_recover(f, sizeof f - 1, &r, &gen) == RQ_RECOVER_INVALID);
    uint8_t g2[RQ_CKPT_FILE]; memset(g2, 0, sizeof g2);
    rq_ckpt_encode(&w, 3, g2);                                                  /* odd gen in even slot */
    CHECK(rq_ckpt_recover(g2, sizeof g2, &r, &gen) == RQ_RECOVER_INVALID);

    /* restart + replay (P3) with and without persisted watermark */
    for (int mode = 0; mode < 2; mode++) {
        rq_admit_policy_t pp = { false, mode == 1, false };
        rq_admit_t b; rq_wm_t wm = { true, 1, 7, 3 };
        rq_admit_init(&b, 1, 2, &wm, false, &pp);
        rq_evkey_t replay = ev(1, 7, 3, MS(100));
        int o = rq_admit_check(&b, &replay, MS(200), &c);
        if (mode == 0) CHECK(o == RQ_REJ_REPLAY); else CHECK(o == RQ_OK);
        CHECK(!b.armed);                                                        /* restart always requalifies */
    }
}

/* ---------------- seeded property simulation ---------------- */
static uint64_t rs;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs % n); }

typedef struct { uint64_t inv1, inv2, inv4, inv5, inv8, inv11, steps, applied, recoveries, grants; } viol_t;

typedef struct { rq_cmdid_t id; uint64_t tid; } led_t;

static viol_t simulate(uint64_t seed, const rq_gate_policy_t *pol, int steps)
{
    viol_t v; memset(&v, 0, sizeof v);
    rs = seed * 2654435761u + 1;
    static led_t led[20000]; size_t nled = 0;
    static rq_wire_cmd_t hist[20000]; size_t nh = 0;
    static rq_wire_cmd_t held[64]; size_t nheld = 0;
    static uint64_t granted[4096]; size_t ngrant = 0;
    rq_gate_t g; uint32_t epoch = 1;
    g_wal_len = 0; rq_gate_init(&g, epoch, pol);
    uint64_t now = MS(1);
    rq_conn_t a = A; uint64_t tok = 1000;
    uint64_t lease = 0, seq = 0;
    /* independent shadow oracle of authority */
    struct { int valid; uint64_t id, exp; rq_conn_t holder; } sh = { 0, 0, 0, { 0, 0 } };
    uint64_t last_acc_seq_sess = 0, last_acc_sess = 0;

    for (int i = 0; i < steps; i++, v.steps++) {
        if (sh.valid && now >= sh.exp) sh.valid = 0;
        int act = (int)rnd(20);
        if (act >= 14) act = (act >= 18) ? 14 : 3;   /* bias toward normal traffic */
        rq_wire_cmd_t cmd; rq_conn_t who = a; int send = 0, crash_after = 0;
        switch (act) {
        case 0: now += MS(rnd(1500)); break;
        case 1: { uint64_t L; uint32_t t = 500 + rnd(3000);
                  int was_valid = sh.valid;
                  if (rq_gate_acquire(&g, a, t, now, &L, NULL) == RQ_OK) {
                      v.grants++;
                      if (was_valid) v.inv5++;                                  /* INV-5: two valid leases */
                      for (size_t k = 0; k < ngrant; k++) if (granted[k] == L) v.inv5++;   /* id reused */
                      if (ngrant < 4096) granted[ngrant++] = L;
                      lease = L; seq = 0; sh.valid = 1; sh.id = L; sh.exp = now + MS(t); sh.holder = a; } break; }
        case 2: { uint32_t t = 500 + rnd(3000);
                  if (rq_lease_renew(&g.lease, a, lease, t, now) == RQ_OK) { sh.exp = now + MS(t); } else if (sh.id == lease) sh.valid = 0; break; }
        case 3: case 4: case 5: if (!lease) break;
                { uint64_t back = MS(rnd(100)); cmd = mk(lease, ++seq, rnd(2) ? RQ_OP_TO_S1 : RQ_OP_TO_S0, now > back ? now - back : 0); }
                if (nh < 20000) hist[nh++] = cmd;
                send = 1; break;
        case 6: if (nh) { cmd = hist[rnd((uint32_t)nh)]; send = 1; } break;           /* redelivery */
        case 7: if (nh) { cmd = hist[rnd((uint32_t)nh)]; who = B; send = 1; } break;  /* foreign principal */
        case 8: if (lease && nheld < 64) { held[nheld++] = mk(lease, ++seq, rnd(2) ? RQ_OP_TO_S1 : RQ_OP_TO_S0, now); } break;
        case 9: if (nheld) { size_t k = rnd((uint32_t)nheld); cmd = held[k]; held[k] = held[--nheld];
                    if (nh < 20000) { hist[nh++] = cmd; }
                    send = 1; } break;
        case 10: if (lease) { cmd = mk(lease, ++seq, rnd(2) ? RQ_OP_TO_S1 : RQ_OP_TO_S0, now);
                     if (nh < 20000) { hist[nh++] = cmd; }
                     send = 1; crash_after = 1; } break;
        case 11: /* restart, possibly with torn tail */
        case 12: { if (act == 12 && g_wal_len + 10 < sizeof g_wal) { memset(g_wal + g_wal_len, 0xA5, 10); g_wal_len += 10; }
                   rq_recover_info_t info;
                   int st = rq_gate_recover(&g, g_wal, g_wal_len, ++epoch, pol, &info, NULL, NULL);
                   if (st == RQ_RECOVER_INVALID) { printf("FAIL unexpected invalid recovery: %s\n", info.why); g_fail++; return v; }
                   g_wal_len = info.records * RQ_WAL_REC; v.recoveries++;
                   sh.valid = 0; lease = 0; a.conn = ++tok; break; }
        case 14: if (!lease) break;                 /* new command decided on an AGED event */
                 { uint64_t back = MS(rnd(6000)); cmd = mk(lease, ++seq, rnd(2) ? RQ_OP_TO_S1 : RQ_OP_TO_S0, now > back ? now - back : 0); }
                 if (nh < 20000) { hist[nh++] = cmd; }
                 send = 1; break;
        case 13: if (rq_lease_on_close(&g.lease, a)) { /* connection closed */ }
                 if (sh.valid && sh.holder.conn == a.conn) sh.valid = 0;
                 a.conn = ++tok; lease = 0; break;
        }
        if (!send) continue;
        rq_decision_t d;
        int o = rq_gate_decide(&g, who, &cmd, now, &d);
        /* oracle: misreport (INV-11) — NOOP or OUT_OF_ORDER for an id already applied */
        int was_applied = 0; uint64_t orig_tid = 0;
        for (size_t k = 0; k < nled; k++)
            if (led[k].id.principal == d.id.principal && led[k].id.session == d.id.session && led[k].id.seq == d.id.seq) { was_applied = 1; orig_tid = led[k].tid; }
        if (was_applied && (o == RQ_NOOP_ALREADY || o == RQ_REJ_OUT_OF_ORDER)) v.inv11++;
        if (o == RQ_DUPLICATE && was_applied && d.tid != orig_tid) v.inv11++;
        if (o == RQ_APPLIED || o == RQ_NOOP_ALREADY) {
            rq_wal_rec_t r; rq_wal_from_decision(&g, &d, &r);
            rq_wal_encode(&r, g_wal + g_wal_len); g_wal_len += RQ_WAL_REC;
            if (o == RQ_APPLIED) {
                v.applied++;
                if (was_applied) v.inv1++;                                          /* INV-1 */
                if (!(sh.valid && sh.id == cmd.lease_id && sh.holder.conn == who.conn && sh.holder.principal == who.principal && now < sh.exp))
                    v.inv4++;                                                       /* INV-4 */
                if (now - cmd.gen_ns > (uint64_t)cmd.tal_ms * RQ_NS_PER_MS) v.inv8++;  /* INV-8 */
                if (nled < 20000) { led[nled].id = d.id; led[nled].tid = d.tid; nled++; }
            }
            if (cmd.lease_id == last_acc_sess && cmd.seq <= last_acc_seq_sess) v.inv2++;  /* INV-2 */
            if (cmd.lease_id != last_acc_sess || cmd.seq > last_acc_seq_sess) { last_acc_sess = cmd.lease_id; last_acc_seq_sess = cmd.seq; }
            if (crash_after) {                                                     /* lost reply */
                rq_recover_info_t info;
                if (rq_gate_recover(&g, g_wal, g_wal_len, ++epoch, pol, &info, NULL, NULL) == RQ_RECOVER_INVALID) { g_fail++; return v; }
                v.recoveries++; sh.valid = 0; lease = 0; a.conn = ++tok;
            } else {
                rq_gate_commit(&g, &d);
            }
        }
    }
    return v;
}

static void test_property(void)
{
    const int SEEDS = 20, STEPS = 10000;
    struct { const char *name; rq_gate_policy_t p; } modes[] = {
        { "relayq",          { false, false, false, false } },
        { "abl_dedup",       { true,  false, false, false } },
        { "abl_dedup+order", { true,  true,  false, false } },
        { "abl_order",       { false, true,  false, false } },
        { "abl_lease",       { false, false, true,  false } },
        { "abl_basis",       { false, false, false, true  } },
    };
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        viol_t t; memset(&t, 0, sizeof t);
        for (int s = 1; s <= SEEDS; s++) {
            viol_t v = simulate((uint64_t)s, &modes[m].p, STEPS);
            t.inv1 += v.inv1; t.inv2 += v.inv2; t.inv4 += v.inv4; t.inv5 += v.inv5; t.inv8 += v.inv8; t.inv11 += v.inv11;
            t.steps += v.steps; t.applied += v.applied; t.recoveries += v.recoveries; t.grants += v.grants;
        }
        printf("MODEL gate-property %-16s seeds=%d steps=%" PRIu64 " applied=%" PRIu64 " grants=%" PRIu64 " recoveries=%" PRIu64
               " INV1=%" PRIu64 " INV2=%" PRIu64 " INV4=%" PRIu64 " INV5=%" PRIu64 " INV8=%" PRIu64 " INV11=%" PRIu64 "\n",
               modes[m].name, SEEDS, t.steps, t.applied, t.grants, t.recoveries, t.inv1, t.inv2, t.inv4, t.inv5, t.inv8, t.inv11);
        CHECK(t.inv5 == 0);                             /* lease uniqueness holds in every mode */
        if (m == 0) CHECK(t.inv1 == 0 && t.inv2 == 0 && t.inv4 == 0 && t.inv8 == 0 && t.inv11 == 0 && t.applied > 100 && t.recoveries > 10 && t.grants > 100);
        if (m == 1) CHECK(t.inv11 > 0);                 /* dedup ablation detected as outcome misreport */
        if (m == 2) CHECK(t.inv1 > 0);                  /* + order ablation: genuine repeated transition */
        if (m == 3) CHECK(t.inv2 > 0);                  /* ordering ablation: stale command accepted */
        if (m == 4) CHECK(t.inv4 > 0);                  /* lease ablation: transition without authority */
        if (m == 5) CHECK(t.inv8 > 0);                  /* basis ablation: stale basis applied */
    }
}


/* ---------------- admission property simulation (AT-P3-08) ---------------- */
typedef struct { uint64_t inv6_order, inv6_age, inv7, accepted, restarts, torn; } aviol_t;

static int key_gt(const rq_evkey_t *a, uint32_t e, uint32_t st, uint32_t sq)
{
    if (a->src_epoch != e) return a->src_epoch > e;
    if (a->st_num != st) return a->st_num > st;
    return a->sq_num > sq;
}

static aviol_t simulate_admit(uint64_t seed, const rq_admit_policy_t *pol, int steps)
{
    aviol_t v; memset(&v, 0, sizeof v);
    rs = seed * 0x9E3779B97F4A7C15ull + 7;
    const uint32_t K = 3;
    uint8_t ck[RQ_CKPT_FILE]; size_t cklen = 0; uint64_t gen = 0;
    rq_admit_t a; rq_admit_init(&a, 1, K, NULL, false, pol);
    static rq_evkey_t hist[20000]; size_t nh = 0;
    uint32_t se = 1, st = 1, sq = 0;
    uint64_t now = MS(10);
    int have_max = 0; uint32_t me = 0, mst = 0, msq = 0;     /* max ever accepted (all restarts) */
    for (int i = 0; i < steps; i++) {
        int act = (int)rnd(12);
        rq_evkey_t ev; int send = 0;
        if (act <= 3) {                         /* fresh event from the source */
            if (rnd(20) == 0) { st++; sq = 0; } else sq++;
            if (rnd(200) == 0) { se++; st = 1; sq = 0; }
            ev.src_id = 1; ev.src_epoch = se; ev.st_num = st; ev.sq_num = sq;
            ev.tal_ms = 500 + rnd(2000); ev.gen_ns = now;
            if (nh < 20000) hist[nh++] = ev;
            send = 1;
        } else if (act <= 5 && nh) {            /* replay / reordered delivery */
            ev = hist[rnd((uint32_t)nh)]; send = 1;
        } else if (act <= 7) {                  /* time passes (sometimes past TAL) */
            now += MS(rnd(act == 7 ? 4000 : 300));
            rq_admit_tick(&a, now);
        } else if (act == 8 && nh) {            /* a delayed event generated just now but aged in queue */
            ev = hist[nh - 1]; send = 1;
        } else if (act >= 9) {                  /* process restart, recover watermark */
            rq_wm_t wm; uint64_t g2;
            int r = rq_ckpt_recover(ck, cklen, &wm, &g2);
            v.restarts++;
            if (r == RQ_RECOVER_INVALID) { printf("FAIL admit: unexpected invalid checkpoint\n"); g_fail++; return v; }
            rq_admit_init(&a, 1, K, r == RQ_RECOVER_OK ? &wm : NULL, false, pol);
            gen = g2;
        }
        if (!send) continue;
        rq_wm_t cand;
        if (rq_admit_check(&a, &ev, now, &cand) != RQ_OK) continue;
        /* persist BEFORE acknowledging; sometimes crash with a torn write */
        uint8_t slot[RQ_CKPT_SLOT];
        rq_ckpt_encode(&cand, gen + 1, slot);
        if (cklen == 0) { memset(ck, 0, sizeof ck); cklen = sizeof ck; }
        size_t off = (size_t)((gen + 1) % 2) * RQ_CKPT_SLOT;
        if (rnd(50) == 0) {                     /* torn: half the slot written, no ack, restart */
            memcpy(ck + off, slot, RQ_CKPT_SLOT / 2);
            v.torn++;
            rq_wm_t wm; uint64_t g2;
            int r = rq_ckpt_recover(ck, cklen, &wm, &g2);
            if (r == RQ_RECOVER_INVALID) {
                if (gen == 0) {                 /* first-ever slot torn: nothing valid yet; restart cold */
                    cklen = 0; rq_admit_init(&a, 1, K, NULL, false, pol); v.restarts++; continue;
                }
                printf("FAIL admit: torn write made checkpoint invalid\n"); g_fail++; return v;
            }
            rq_admit_init(&a, 1, K, &wm, false, pol); gen = g2; v.restarts++;
            continue;
        }
        memcpy(ck + off, slot, RQ_CKPT_SLOT);
        gen++;
        int ar = rq_admit_commit(&a, &cand, now, ev.tal_ms);
        v.accepted++;
        if (have_max && !key_gt(&ev, me, mst, msq)) v.inv6_order++;
        if (now - ev.gen_ns > (uint64_t)ev.tal_ms * RQ_NS_PER_MS) v.inv6_age++;
        if (ar == RQ_ACC_OK && a.accepted_since_start < K) v.inv7++;
        if (!have_max || key_gt(&ev, me, mst, msq)) { have_max = 1; me = ev.src_epoch; mst = ev.st_num; msq = ev.sq_num; }
    }
    return v;
}

static void test_admit_property(void)
{
    const int SEEDS = 20, STEPS = 10000;
    struct { const char *name; rq_admit_policy_t p; } modes[] = {
        { "relayq",        { false, false, false } },
        { "abl_age",       { true,  false, false } },
        { "abl_watermark", { false, true,  false } },
        { "abl_requal",    { false, false, true  } },
    };
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        aviol_t t; memset(&t, 0, sizeof t);
        for (int s = 1; s <= SEEDS; s++) {
            aviol_t v = simulate_admit((uint64_t)s, &modes[m].p, STEPS);
            t.inv6_order += v.inv6_order; t.inv6_age += v.inv6_age; t.inv7 += v.inv7;
            t.accepted += v.accepted; t.restarts += v.restarts; t.torn += v.torn;
        }
        printf("MODEL admit-property %-14s seeds=%d steps=%d accepted=%" PRIu64 " restarts=%" PRIu64 " torn_ckpt=%" PRIu64
               " INV6_order=%" PRIu64 " INV6_age=%" PRIu64 " INV7=%" PRIu64 "\n", modes[m].name, SEEDS, SEEDS * STEPS,
               t.accepted, t.restarts, t.torn, t.inv6_order, t.inv6_age, t.inv7);
        if (m == 0) CHECK(t.inv6_order == 0 && t.inv6_age == 0 && t.inv7 == 0 && t.accepted > 1000 && t.restarts > 100 && t.torn > 10);
        if (m == 1) CHECK(t.inv6_age > 0);
        if (m == 2) CHECK(t.inv6_order > 0);
        if (m == 3) CHECK(t.inv7 > 0);
    }
}

int main(void)
{
    test_validate();
    test_time();
    test_lease();
    test_dedup_vs_noop();
    test_binding();
    test_lost_reply_and_recovery();
    test_reconcile();
    test_admit_and_ckpt();
    test_property();
    test_admit_property();
    printf("MODEL core: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
