/* RelayQ pure core: validated commands, identity/dedup, ordering, abstract
 * state machine, WAL codec, fail-closed recovery and journal reconciliation. */
#include <string.h>
#include "relayq/rq_core.h"

/* ---------- little-endian helpers ---------- */
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }

/* ---------- wire validation (correction 3) ---------- */
int rq_wire_cmd_validate(const void *buf, size_t len, rq_wire_cmd_t *out)
{
    if (buf == NULL || len != sizeof(rq_wire_cmd_t))
        return RQ_REJ_BAD_SIZE;
    rq_wire_cmd_t c;
    memcpy(&c, buf, sizeof c);
    if (c.type != RQ_MSG_CMD)
        return RQ_REJ_BAD_ENUM;
    if (c.version != RQ_PROTO_VERSION)
        return RQ_REJ_BAD_VERSION;
    if (c.op != RQ_OP_TO_S0 && c.op != RQ_OP_TO_S1)
        return RQ_REJ_BAD_ENUM;
    if (c.rsv0 || c.rsv1 || c.rsv2 || c.rsv3 || c.rsv4)
        return RQ_REJ_BAD_RESERVED;
    if (c.seq == 0 || c.lease_id == 0)
        return RQ_REJ_BAD_ENUM;
    if (c.tal_ms < RQ_TAL_MIN_MS || c.tal_ms > RQ_TAL_MAX_MS)
        return RQ_REJ_BAD_TAL;
    *out = c;
    return RQ_OK;
}

/* ---------- gate ---------- */
void rq_gate_init(rq_gate_t *g, uint32_t epoch, const rq_gate_policy_t *pol)
{
    memset(g, 0, sizeof *g);
    g->state = RQ_S0;
    g->epoch = epoch;
    rq_lease_init(&g->lease, epoch);
    if (pol)
        g->pol = *pol;
    if (epoch == 0)
        g->locked = true;                 /* epoch 0 is never valid */
}

int rq_gate_acquire(rq_gate_t *g, rq_conn_t c, uint32_t req_ms, uint64_t now,
                    uint64_t *lease_id, int *expired_prev)
{
    if (g->locked)
        return RQ_REJ_LOCKED;
    int rc = rq_lease_acquire(&g->lease, c, req_ms, now, expired_prev);
    if (rc == RQ_OK) {
        g->cur_session = g->lease.lease_id;   /* new session: fresh ordering */
        g->last_seq = 0;
        g->evicted_upto = 0;
        if (lease_id)
            *lease_id = g->lease.lease_id;
    }
    return rc;
}

static const rq_dedup_ent_t *dedup_find(const rq_gate_t *g, uint64_t session, uint64_t seq)
{
    for (uint32_t i = 0; i < RQ_DEDUP_SLOTS; i++) {
        const rq_dedup_ent_t *e = &g->dedup[i];
        if (e->used && e->id.session == session && e->id.seq == seq)
            return e;
    }
    return NULL;
}

int rq_gate_decide(const rq_gate_t *g, rq_conn_t c, const rq_wire_cmd_t *cmd,
                   uint64_t now, rq_decision_t *out)
{
    memset(out, 0, sizeof *out);
    out->id.principal = c.principal;        /* identity from the connection, never the client */
    out->id.session = cmd->lease_id;
    out->id.seq = cmd->seq;
    out->op = cmd->op;
    out->from = out->to = g->state;

    if (g->locked)
        return out->outcome = RQ_REJ_LOCKED;

    /* 1. duplicate identity: return the ORIGINAL outcome, never re-execute */
    if (!g->pol.abl_dedup) {
        const rq_dedup_ent_t *e = dedup_find(g, cmd->lease_id, cmd->seq);
        if (e) {
            if (e->id.principal != c.principal)
                return out->outcome = RQ_REJ_NOT_OWNER;
            if (e->op != cmd->op)             /* same id, different content */
                return out->outcome = RQ_REJ_ID_CONFLICT;
            out->tid = e->tid;
            out->orig_outcome = e->outcome;
            return out->outcome = RQ_DUPLICATE;
        }
    }

    /* 2. session fence + ordering within the current session */
    if (!g->pol.abl_order) {
        if ((uint32_t)(cmd->lease_id >> 32) < g->epoch || cmd->lease_id < g->cur_session)
            return out->outcome = RQ_REJ_FENCED;         /* older server epoch or older session */
        if (g->cur_session == 0 || cmd->lease_id > g->cur_session)
            return out->outcome = RQ_REJ_NO_AUTHORITY;   /* no session / unknown future session */
        if (cmd->seq <= g->evicted_upto)
            return out->outcome = RQ_REJ_ID_EXPIRED;     /* outcome not retained */
        if (cmd->seq <= g->last_seq)
            return out->outcome = RQ_REJ_OUT_OF_ORDER;   /* never accepted, now stale */
    }

    /* 3. authority bound to the connection that was granted the lease */
    if (!g->pol.abl_lease) {
        int rc = rq_lease_authorize(&g->lease, c, cmd->lease_id, now);
        if (rc != RQ_OK)
            return out->outcome = rc;
    }

    /* 4. decision-basis freshness, evaluated at handling time */
    int tc = rq_time_check(cmd->gen_ns, cmd->tal_ms, now, g->pol.abl_basis);
    if (tc == RQ_REJ_EXPIRED)
        return out->outcome = RQ_REJ_STALE_BASIS;
    if (tc != RQ_OK)
        return out->outcome = tc;

    /* 5. abstract state machine */
    if (g->wal_seq == UINT64_MAX || g->transitions == UINT64_MAX)
        return out->outcome = RQ_REJ_EXHAUSTED;
    rq_state_t target = cmd->op == RQ_OP_TO_S1 ? RQ_S1 : RQ_S0;
    out->wal_seq = g->wal_seq + 1;
    out->to = target;
    if (target == g->state) {
        out->tid = 0;
        return out->outcome = RQ_NOOP_ALREADY;
    }
    out->tid = out->wal_seq;                 /* stable transition identity */
    return out->outcome = RQ_APPLIED;
}

static void dedup_insert(rq_gate_t *g, const rq_cmdid_t *id, uint8_t op,
                         uint8_t outcome, uint64_t tid)
{
    rq_dedup_ent_t *e = &g->dedup[g->dedup_next];
    if (e->used && e->id.session == g->cur_session && e->id.seq > g->evicted_upto)
        g->evicted_upto = e->id.seq;
    e->used = true;
    e->id = *id;
    e->op = op;
    e->outcome = outcome;
    e->tid = tid;
    g->dedup_next = (g->dedup_next + 1u) % RQ_DEDUP_SLOTS;
}

void rq_gate_commit(rq_gate_t *g, const rq_decision_t *d)
{
    if (d->outcome != RQ_APPLIED && d->outcome != RQ_NOOP_ALREADY)
        return;
    g->wal_seq = d->wal_seq;
    if (d->outcome == RQ_APPLIED) {
        g->state = d->to;
        g->transitions++;
    }
    if (d->id.session == g->cur_session && d->id.seq > g->last_seq)
        g->last_seq = d->id.seq;
    dedup_insert(g, &d->id, d->op, (uint8_t)d->outcome, d->tid);
}

/* ---------- WAL codec ---------- */
#define RQ_WAL_MAGIC 0x31575152u   /* "RQW1" */

void rq_wal_encode(const rq_wal_rec_t *r, uint8_t o[RQ_WAL_REC])
{
    memset(o, 0, RQ_WAL_REC);
    put32(o + 0, RQ_WAL_MAGIC);
    put16(o + 4, RQ_PROTO_VERSION);
    o[6] = r->op;
    o[7] = r->outcome;
    put64(o + 8, r->wal_seq);
    put32(o + 16, r->epoch);
    put32(o + 20, r->id.principal);
    put64(o + 24, r->id.session);
    put64(o + 32, r->id.seq);
    o[40] = r->from;
    o[41] = r->to;
    put64(o + 48, r->transitions_after);
    put32(o + 60, rq_crc32(o, 60));
}

int rq_wal_decode(const uint8_t in[RQ_WAL_REC], rq_wal_rec_t *r)
{
    if (get32(in + 0) != RQ_WAL_MAGIC || get16(in + 4) != RQ_PROTO_VERSION)
        return RQ_RECOVER_INVALID;
    if (get32(in + 60) != rq_crc32(in, 60))
        return RQ_RECOVER_INVALID;
    for (int i = 42; i < 48; i++) if (in[i]) return RQ_RECOVER_INVALID;
    for (int i = 56; i < 60; i++) if (in[i]) return RQ_RECOVER_INVALID;
    r->op = in[6];
    r->outcome = in[7];
    r->wal_seq = get64(in + 8);
    r->epoch = get32(in + 16);
    r->id.principal = get32(in + 20);
    r->id.session = get64(in + 24);
    r->id.seq = get64(in + 32);
    r->from = in[40];
    r->to = in[41];
    r->transitions_after = get64(in + 48);
    if (r->op != RQ_OP_TO_S0 && r->op != RQ_OP_TO_S1) return RQ_RECOVER_INVALID;
    if (r->outcome != RQ_APPLIED && r->outcome != RQ_NOOP_ALREADY) return RQ_RECOVER_INVALID;
    if (r->from > RQ_S1 || r->to > RQ_S1) return RQ_RECOVER_INVALID;
    return RQ_OK;
}

void rq_wal_from_decision(const rq_gate_t *g, const rq_decision_t *d, rq_wal_rec_t *r)
{
    memset(r, 0, sizeof *r);
    r->wal_seq = d->wal_seq;
    r->epoch = g->epoch;
    r->op = d->op;
    r->outcome = (uint8_t)d->outcome;
    r->from = (uint8_t)d->from;
    r->to = (uint8_t)d->to;
    r->id = d->id;
    r->transitions_after = g->transitions + (d->outcome == RQ_APPLIED ? 1u : 0u);
}

static void fail(rq_gate_t *g, rq_recover_info_t *info, const char *why)
{
    g->locked = true;
    info->status = RQ_RECOVER_INVALID;
    strncpy(info->why, why, sizeof info->why - 1);
    info->why[sizeof info->why - 1] = '\0';
}

int rq_gate_recover(rq_gate_t *g, const uint8_t *wal, size_t len,
                    uint32_t new_epoch, const rq_gate_policy_t *pol,
                    rq_recover_info_t *info, rq_wal_visit_fn visit, void *ctx)
{
    memset(info, 0, sizeof *info);
    rq_gate_init(g, new_epoch, pol);
    if (new_epoch == 0) {
        fail(g, info, "epoch zero");
        return info->status;
    }
    size_t n = len / RQ_WAL_REC, tail = len % RQ_WAL_REC;
    size_t usable = n;
    info->status = len == 0 ? RQ_RECOVER_COLD : RQ_RECOVER_OK;

    /* Pass 1: validate everything before mutating state (fail closed). */
    rq_wal_rec_t r, prev;
    memset(&prev, 0, sizeof prev);
    for (size_t i = 0; i < n; i++) {
        if (rq_wal_decode(wal + i * RQ_WAL_REC, &r) != RQ_OK) {
            if (i == n - 1 && tail == 0) {          /* torn final record */
                usable = n - 1;
                info->discarded_bytes = RQ_WAL_REC;
                info->status = RQ_RECOVER_TORN_TAIL;
                break;
            }
            fail(g, info, "corrupt record before tail");
            return info->status;
        }
        if (r.wal_seq != prev.wal_seq + 1) { fail(g, info, "wal_seq gap"); return info->status; }
        if (r.epoch == 0 || r.epoch < prev.epoch) { fail(g, info, "epoch regression"); return info->status; }
        uint8_t st = i == 0 ? RQ_S0 : prev.to;
        if (r.from != st) { fail(g, info, "state chain broken"); return info->status; }
        if (r.outcome == RQ_APPLIED && r.to == r.from) { fail(g, info, "applied without change"); return info->status; }
        if (r.outcome == RQ_NOOP_ALREADY && r.to != r.from) { fail(g, info, "noop with change"); return info->status; }
        uint64_t expect = (i == 0 ? 0 : prev.transitions_after) + (r.outcome == RQ_APPLIED);
        if (r.transitions_after != expect) { fail(g, info, "transition count mismatch"); return info->status; }
        if (r.epoch > info->max_epoch) info->max_epoch = r.epoch;
        prev = r;
    }
    if (tail) {
        info->discarded_bytes = tail;
        info->status = RQ_RECOVER_TORN_TAIL;
    }
    if (usable > 0 && new_epoch <= info->max_epoch) {
        fail(g, info, "new epoch not greater than WAL epoch");
        return info->status;
    }

    /* Pass 2: fold. Recovered state has no current session (all fenced). */
    for (size_t i = 0; i < usable; i++) {
        rq_wal_decode(wal + i * RQ_WAL_REC, &r);
        g->wal_seq = r.wal_seq;
        g->state = (rq_state_t)r.to;
        g->transitions = r.transitions_after;
        rq_cmdid_t id = r.id;
        dedup_insert(g, &id, r.op, r.outcome, r.outcome == RQ_APPLIED ? r.wal_seq : 0);
        if (visit)
            visit(ctx, &r);
    }
    g->cur_session = 0;
    g->last_seq = 0;
    g->evicted_upto = 0;
    info->records = usable;
    info->last_wal_seq = g->wal_seq;
    return info->status;
}

/* ---------- reconciliation (correction 2) ---------- */
static bool contains(const uint64_t *a, size_t n, uint64_t v)
{
    for (size_t i = 0; i < n; i++) if (a[i] == v) return true;
    return false;
}

size_t rq_reconcile(const uint64_t *committed, size_t nc,
                    const uint64_t *published, size_t np,
                    uint64_t *out, size_t *nout)
{
    size_t k = 0, orphans = 0;
    for (size_t i = 0; i < nc; i++)
        if (!contains(published, np, committed[i]) && !contains(out, k, committed[i]))
            out[k++] = committed[i];
    for (size_t i = 0; i < np; i++)
        if (!contains(committed, nc, published[i]))
            orphans++;
    *nout = k;
    return orphans;
}
