/*
 * RelayQ pure core (C11, no OS headers).
 *
 * ABSTRACT SOFTWARE STATE-MACHINE EXERCISE. The states S0/S1 and operations
 * TO_S0/TO_S1 have no electrical or physical meaning. Nothing here is a
 * protection function, a device interface or a deployable configuration.
 *
 * Every identity used for authority (rq_conn_t) is supplied by the SERVER from
 * kernel-provided connection information; client-supplied fields are only
 * references that are validated against it.
 */
#ifndef RQ_CORE_H
#define RQ_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RQ_PROTO_VERSION   1u
#define RQ_NS_PER_MS       1000000ull
#define RQ_TAL_MIN_MS      1u        /* bounded synthetic event lifetime */
#define RQ_TAL_MAX_MS      60000u
#define RQ_LEASE_MIN_MS    1u
#define RQ_LEASE_MAX_MS    10000u
#define RQ_DEDUP_SLOTS     64u
#define RQ_MSG_CMD         0x0301u   /* wire type for gate commands */

/* ---------------- closed result enum ---------------- */
typedef enum {
    RQ_OK = 0,
    RQ_APPLIED = 1, RQ_NOOP_ALREADY = 2, RQ_DUPLICATE = 3,
    RQ_REJ_BAD_SIZE = 10, RQ_REJ_BAD_VERSION = 11, RQ_REJ_BAD_ENUM = 12,
    RQ_REJ_BAD_RESERVED = 13, RQ_REJ_NOT_OWNER = 14, RQ_REJ_FENCED = 15,
    RQ_REJ_OUT_OF_ORDER = 16, RQ_REJ_EXHAUSTED = 17, RQ_REJ_ID_EXPIRED = 18,
    RQ_REJ_ID_CONFLICT = 19,
    RQ_REJ_NO_AUTHORITY = 20, RQ_REJ_LEASE_MISMATCH = 21,
    RQ_REJ_LEASE_EXPIRED = 22, RQ_REJ_HELD = 23, RQ_REJ_PRINCIPAL = 24,
    RQ_REJ_STALE_BASIS = 30, RQ_REJ_FUTURE_TS = 31, RQ_REJ_BAD_TAL = 32,
    RQ_REJ_EXPIRED = 33, RQ_REJ_REPLAY = 34, RQ_REJ_OLD_EPOCH = 35,
    RQ_REJ_UNKNOWN_SOURCE = 36, RQ_REJ_LOCKED = 37,
    RQ_ACC_OK = 40, RQ_ACC_REQUALIFYING = 41,
    RQ_RECOVER_COLD = 50, RQ_RECOVER_OK = 51, RQ_RECOVER_TORN_TAIL = 52,
    RQ_RECOVER_INVALID = 53,
    RQ_ERR_INTERNAL = 99
} rq_code_t;

/* Returns the stable name, or NULL if `code` is not in the closed enum. */
const char *rq_code_name(int code);

/* ---------------- abstract state machine ---------------- */
typedef enum { RQ_S0 = 0, RQ_S1 = 1 } rq_state_t;
typedef enum { RQ_OP_TO_S0 = 1, RQ_OP_TO_S1 = 2 } rq_op_t;

/* ---------------- CRC ---------------- */
uint32_t rq_crc32(const void *data, size_t len);

/* ---------------- time / freshness primitive ---------------- */
/* Validates a synthetic timestamp + lifetime against `now` (single monotonic
 * clock). Returns RQ_OK, RQ_REJ_BAD_TAL, RQ_REJ_FUTURE_TS or RQ_REJ_EXPIRED.
 * Overflow-safe: tal is bounded so tal*1e6 fits; age computed only if gen<=now.
 * age == tal is accepted; age > tal is expired. If skip_age, only the bounds
 * and future checks are applied. */
int rq_time_check(uint64_t gen_ns, uint32_t tal_ms, uint64_t now_ns, bool skip_age);

/* ---------------- connection identity (server-derived) ---------------- */
typedef struct {
    uint64_t conn;       /* server-side connection token (e.g. OCB / scoid) */
    uint32_t principal;  /* kernel-verified effective uid of the client      */
} rq_conn_t;

/* ---------------- expiring authority (lease) ---------------- */
typedef struct {
    uint32_t  epoch;       /* server epoch; lease ids from older epochs are fenced */
    uint32_t  counter;     /* last issued counter in this epoch */
    bool      held;
    uint64_t  lease_id;    /* (epoch << 32) | counter, never reused */
    rq_conn_t holder;
    uint64_t  expires_ns;  /* valid iff now < expires_ns */
} rq_lease_mgr_t;

void rq_lease_init(rq_lease_mgr_t *m, uint32_t epoch);
/* *expired_prev set to 1 if an expired lease was retired by this call. */
int  rq_lease_acquire(rq_lease_mgr_t *m, rq_conn_t c, uint32_t req_ms,
                      uint64_t now, int *expired_prev);
int  rq_lease_renew(rq_lease_mgr_t *m, rq_conn_t c, uint64_t lease_id,
                    uint32_t req_ms, uint64_t now);
int  rq_lease_release(rq_lease_mgr_t *m, rq_conn_t c, uint64_t lease_id);
int  rq_lease_on_close(rq_lease_mgr_t *m, rq_conn_t c);        /* 1 if revoked */
int  rq_lease_poll_expiry(rq_lease_mgr_t *m, uint64_t now);    /* 1 if expired now */
int  rq_lease_authorize(const rq_lease_mgr_t *m, rq_conn_t c, uint64_t lease_id,
                        uint64_t now);

/* ---------------- command wire format (fixed size, LE) ---------------- */
typedef struct {
    uint16_t type;        /* RQ_MSG_CMD */
    uint16_t version;     /* RQ_PROTO_VERSION */
    uint8_t  op;          /* rq_op_t */
    uint8_t  rsv0;
    uint16_t rsv1;
    uint32_t rsv2;
    uint32_t rsv4;        /* explicit: formerly implicit padding, must be 0 */
    uint64_t lease_id;    /* session reference: lease under which issued */
    uint64_t seq;         /* client sequence within that session, >= 1 */
    uint32_t src_id, src_epoch, st_num, sq_num; /* basis event reference */
    uint32_t tal_ms, rsv3;
    uint64_t gen_ns;
} rq_wire_cmd_t;
_Static_assert(sizeof(rq_wire_cmd_t) == 64, "wire command must be 64 bytes, no implicit padding");

/* Exact-size, version, enum, reserved-zero and TAL-bound validation. */
int rq_wire_cmd_validate(const void *buf, size_t len, rq_wire_cmd_t *out);

/* ---------------- command identity, dedup and gate ---------------- */
typedef struct { uint32_t principal; uint64_t session; uint64_t seq; } rq_cmdid_t;

typedef struct {
    bool       used;
    rq_cmdid_t id;
    uint8_t    op;
    uint8_t    outcome;   /* RQ_APPLIED or RQ_NOOP_ALREADY */
    uint64_t   tid;       /* transition id (= wal_seq) or 0 */
} rq_dedup_ent_t;

typedef struct {
    bool abl_dedup;   /* ablation: skip duplicate-identity lookup        */
    bool abl_order;   /* ablation: skip session fence + seq ordering     */
    bool abl_lease;   /* ablation: skip authority check                  */
    bool abl_basis;   /* ablation: skip basis age check (future still enforced) */
} rq_gate_policy_t;

typedef struct {
    bool             locked;        /* fail-closed after invalid recovery */
    rq_state_t       state;
    uint64_t         transitions;   /* number of APPLIED records */
    uint32_t         epoch;
    uint64_t         wal_seq;       /* last committed WAL sequence */
    rq_lease_mgr_t   lease;
    uint64_t         cur_session;   /* lease id of the most recent grant */
    uint64_t         last_seq;      /* highest accepted seq in cur_session */
    uint64_t         evicted_upto;  /* highest cur_session seq evicted from dedup */
    rq_dedup_ent_t   dedup[RQ_DEDUP_SLOTS];
    uint32_t         dedup_next;
    rq_gate_policy_t pol;
} rq_gate_t;

typedef struct {
    int        outcome;      /* rq_code_t */
    rq_cmdid_t id;
    uint8_t    op;
    rq_state_t from, to;
    uint64_t   tid;          /* APPLIED: new tid; DUPLICATE: original tid */
    uint64_t   wal_seq;      /* to be committed (APPLIED/NOOP only) */
    uint8_t    orig_outcome; /* DUPLICATE: original outcome */
} rq_decision_t;

void rq_gate_init(rq_gate_t *g, uint32_t epoch, const rq_gate_policy_t *pol);
/* Lease operations through the gate keep cur_session in step. */
int  rq_gate_acquire(rq_gate_t *g, rq_conn_t c, uint32_t req_ms, uint64_t now,
                     uint64_t *lease_id, int *expired_prev);
/* Pure decision. Does not mutate. Caller persists APPLIED/NOOP decisions
 * (WAL) and only then calls rq_gate_commit. */
int  rq_gate_decide(const rq_gate_t *g, rq_conn_t c, const rq_wire_cmd_t *cmd,
                    uint64_t now, rq_decision_t *out);
void rq_gate_commit(rq_gate_t *g, const rq_decision_t *d);

/* ---------------- WAL (fixed 64-byte records, CRC) ---------------- */
#define RQ_WAL_REC 64u
typedef struct {
    uint64_t wal_seq;
    uint32_t epoch;
    uint8_t  op, outcome, from, to;
    rq_cmdid_t id;
    uint64_t transitions_after;
} rq_wal_rec_t;

void rq_wal_encode(const rq_wal_rec_t *r, uint8_t out[RQ_WAL_REC]);
int  rq_wal_decode(const uint8_t in[RQ_WAL_REC], rq_wal_rec_t *r); /* RQ_OK or RQ_RECOVER_INVALID */
void rq_wal_from_decision(const rq_gate_t *g, const rq_decision_t *d, rq_wal_rec_t *r);

typedef struct {
    int      status;          /* RQ_RECOVER_* */
    size_t   records;         /* valid records folded */
    size_t   discarded_bytes; /* torn tail */
    uint64_t last_wal_seq;
    uint32_t max_epoch;
    char     why[80];
} rq_recover_info_t;

typedef void (*rq_wal_visit_fn)(void *ctx, const rq_wal_rec_t *r);

/* Rebuilds state from the WAL into a fresh gate with `new_epoch`. Fails
 * closed (g->locked = true, status RQ_RECOVER_INVALID) on any corruption
 * other than a torn final record, on sequence gaps, epoch regression, or
 * new_epoch <= any epoch in the WAL. */
int rq_gate_recover(rq_gate_t *g, const uint8_t *wal, size_t len,
                    uint32_t new_epoch, const rq_gate_policy_t *pol,
                    rq_recover_info_t *info, rq_wal_visit_fn visit, void *ctx);

/* ---------------- journal reconciliation (correction 2) ---------------- */
/* committed: tids of APPLIED WAL records; published: tids already present in
 * the process's own journal. Writes committed-but-unpublished tids to `out`
 * (to be journaled as TRANSITION_RECOVERED with WAL provenance). Returns the
 * number of published tids that have NO committed WAL record (evidence
 * without provenance: must be reported, never silently accepted). */
size_t rq_reconcile(const uint64_t *committed, size_t nc,
                    const uint64_t *published, size_t np,
                    uint64_t *out, size_t *nout);

/* ---------------- synthetic event admission (freshness) ---------------- */
typedef struct { bool valid; uint32_t src_epoch, st_num, sq_num; } rq_wm_t;
typedef struct { uint32_t src_id, src_epoch, st_num, sq_num, tal_ms; uint64_t gen_ns; } rq_evkey_t;
typedef struct { bool abl_age, abl_watermark, abl_requal; } rq_admit_policy_t;

typedef struct {
    uint32_t          src_id;
    rq_wm_t           wm;
    uint32_t          k_required;
    uint32_t          accepted_since_start;
    bool              armed;
    bool              locked;
    uint64_t          last_accept_ns;
    uint32_t          last_tal_ms;
    rq_admit_policy_t pol;
} rq_admit_t;

void rq_admit_init(rq_admit_t *a, uint32_t src_id, uint32_t k,
                   const rq_wm_t *recovered, bool locked,
                   const rq_admit_policy_t *pol);
/* Checked at HANDLING time with `now` read when the message is processed. */
int  rq_admit_check(const rq_admit_t *a, const rq_evkey_t *ev, uint64_t now,
                    rq_wm_t *candidate);
/* Call only after the candidate watermark has been durably persisted. */
int  rq_admit_commit(rq_admit_t *a, const rq_wm_t *candidate, uint64_t now,
                     uint32_t tal_ms);
void rq_admit_persist_failed(rq_admit_t *a);           /* fail closed */
int  rq_admit_tick(rq_admit_t *a, uint64_t now);       /* 1 if disarmed (stale input) */

/* ---------------- watermark checkpoint (A/B slots, CRC) ---------------- */
#define RQ_CKPT_SLOT 32u
#define RQ_CKPT_FILE (2u * RQ_CKPT_SLOT)
void rq_ckpt_encode(const rq_wm_t *wm, uint64_t gen, uint8_t out[RQ_CKPT_SLOT]);
/* len==0 -> RQ_RECOVER_COLD; valid -> RQ_RECOVER_OK; anything else ->
 * RQ_RECOVER_INVALID (caller must fail closed). */
int  rq_ckpt_recover(const uint8_t *buf, size_t len, rq_wm_t *wm, uint64_t *gen);

#endif
