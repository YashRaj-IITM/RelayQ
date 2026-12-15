/* RelayQ pure core: synthetic event admission (freshness, watermark,
 * requalification) and A/B checkpoint codec. */
#include <string.h>
#include "relayq/rq_core.h"

static int key_cmp(uint32_t e1, uint32_t s1, uint32_t q1,
                   uint32_t e2, uint32_t s2, uint32_t q2)
{
    if (e1 != e2) return e1 < e2 ? -1 : 1;
    if (s1 != s2) return s1 < s2 ? -1 : 1;
    if (q1 != q2) return q1 < q2 ? -1 : 1;
    return 0;
}

void rq_admit_init(rq_admit_t *a, uint32_t src_id, uint32_t k,
                   const rq_wm_t *recovered, bool locked,
                   const rq_admit_policy_t *pol)
{
    memset(a, 0, sizeof *a);
    a->src_id = src_id;
    a->k_required = k == 0 ? 1 : k;
    if (recovered)
        a->wm = *recovered;
    a->locked = locked;
    a->armed = false;                         /* every start requalifies */
    if (pol)
        a->pol = *pol;
}

int rq_admit_check(const rq_admit_t *a, const rq_evkey_t *ev, uint64_t now,
                   rq_wm_t *cand)
{
    if (a->locked)
        return RQ_REJ_LOCKED;
    if (ev->src_id != a->src_id)
        return RQ_REJ_UNKNOWN_SOURCE;
    int tc = rq_time_check(ev->gen_ns, ev->tal_ms, now, a->pol.abl_age);
    if (tc != RQ_OK)
        return tc;
    if (a->wm.valid && !a->pol.abl_watermark) {
        if (ev->src_epoch < a->wm.src_epoch)
            return RQ_REJ_OLD_EPOCH;
        if (key_cmp(ev->src_epoch, ev->st_num, ev->sq_num,
                    a->wm.src_epoch, a->wm.st_num, a->wm.sq_num) <= 0)
            return RQ_REJ_REPLAY;
    }
    /* candidate watermark is the maximum (never moves backwards) */
    *cand = a->wm;
    if (!a->wm.valid || key_cmp(ev->src_epoch, ev->st_num, ev->sq_num,
                                a->wm.src_epoch, a->wm.st_num, a->wm.sq_num) > 0) {
        cand->valid = true;
        cand->src_epoch = ev->src_epoch;
        cand->st_num = ev->st_num;
        cand->sq_num = ev->sq_num;
    }
    return RQ_OK;
}

int rq_admit_commit(rq_admit_t *a, const rq_wm_t *cand, uint64_t now, uint32_t tal_ms)
{
    a->wm = *cand;
    if (a->accepted_since_start < UINT32_MAX)
        a->accepted_since_start++;
    a->last_accept_ns = now;
    a->last_tal_ms = tal_ms;
    if (!a->armed && (a->pol.abl_requal || a->accepted_since_start >= a->k_required))
        a->armed = true;
    return a->armed ? RQ_ACC_OK : RQ_ACC_REQUALIFYING;
}

void rq_admit_persist_failed(rq_admit_t *a)
{
    a->locked = true;
    a->armed = false;
}

int rq_admit_tick(rq_admit_t *a, uint64_t now)
{
    if (!a->armed)
        return 0;
    if (now < a->last_accept_ns) {            /* clock regression: fail closed */
        rq_admit_persist_failed(a);
        return 1;
    }
    if (now - a->last_accept_ns > (uint64_t)a->last_tal_ms * RQ_NS_PER_MS) {
        a->armed = false;
        a->accepted_since_start = 0;          /* must requalify */
        return 1;
    }
    return 0;
}

/* ---------- checkpoint: 2 x 32-byte slots, newest valid generation wins ---------- */
#define RQ_CKPT_MAGIC 0x31435152u   /* "RQC1" */

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }

void rq_ckpt_encode(const rq_wm_t *wm, uint64_t gen, uint8_t o[RQ_CKPT_SLOT])
{
    memset(o, 0, RQ_CKPT_SLOT);
    put32(o + 0, RQ_CKPT_MAGIC);
    o[4] = (uint8_t)RQ_PROTO_VERSION;
    o[5] = wm->valid ? 1 : 0;
    put64(o + 8, gen);
    put32(o + 16, wm->src_epoch);
    put32(o + 20, wm->st_num);
    put32(o + 24, wm->sq_num);
    put32(o + 28, rq_crc32(o, 28));
}

static int slot_decode(const uint8_t *s, rq_wm_t *wm, uint64_t *gen)
{
    if (get32(s) != RQ_CKPT_MAGIC || s[4] != RQ_PROTO_VERSION || s[5] > 1 || s[6] || s[7])
        return -1;
    if (get32(s + 28) != rq_crc32(s, 28))
        return -1;
    *gen = get64(s + 8);
    if (*gen == 0)
        return -1;
    wm->valid = s[5] == 1;
    wm->src_epoch = get32(s + 16);
    wm->st_num = get32(s + 20);
    wm->sq_num = get32(s + 24);
    return 0;
}

int rq_ckpt_recover(const uint8_t *buf, size_t len, rq_wm_t *wm, uint64_t *gen)
{
    memset(wm, 0, sizeof *wm);
    *gen = 0;
    if (len == 0)
        return RQ_RECOVER_COLD;
    if (len != RQ_CKPT_FILE)
        return RQ_RECOVER_INVALID;
    rq_wm_t w[2]; uint64_t g[2]; int ok[2];
    for (int i = 0; i < 2; i++) {
        ok[i] = slot_decode(buf + i * RQ_CKPT_SLOT, &w[i], &g[i]) == 0;
        if (ok[i] && (g[i] % 2u) != (uint64_t)i)    /* slot must match generation parity */
            ok[i] = 0;
    }
    if (!ok[0] && !ok[1])
        return RQ_RECOVER_INVALID;
    int pick = ok[0] && ok[1] ? (g[0] > g[1] ? 0 : 1) : (ok[0] ? 0 : 1);
    *wm = w[pick];
    *gen = g[pick];
    return RQ_RECOVER_OK;
}
