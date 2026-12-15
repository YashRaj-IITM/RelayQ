/* RelayQ pure core: expiring authority bound to a server-derived connection. */
#include "relayq/rq_core.h"

static bool same_conn(rq_conn_t a, rq_conn_t b)
{
    return a.conn == b.conn && a.principal == b.principal;
}

static int expiry_of(uint64_t now, uint32_t req_ms, uint64_t *out)
{
    if (req_ms < RQ_LEASE_MIN_MS || req_ms > RQ_LEASE_MAX_MS)
        return RQ_REJ_BAD_ENUM;
    uint64_t term = (uint64_t)req_ms * RQ_NS_PER_MS;
    if (now > UINT64_MAX - term)
        return RQ_REJ_EXHAUSTED;              /* overflow: fail closed */
    *out = now + term;
    return RQ_OK;
}

void rq_lease_init(rq_lease_mgr_t *m, uint32_t epoch)
{
    m->epoch = epoch;
    m->counter = 0;
    m->held = false;
    m->lease_id = 0;
    m->holder.conn = 0;
    m->holder.principal = 0;
    m->expires_ns = 0;
}

int rq_lease_poll_expiry(rq_lease_mgr_t *m, uint64_t now)
{
    if (m->held && now >= m->expires_ns) {
        m->held = false;
        return 1;
    }
    return 0;
}

int rq_lease_acquire(rq_lease_mgr_t *m, rq_conn_t c, uint32_t req_ms,
                     uint64_t now, int *expired_prev)
{
    if (expired_prev)
        *expired_prev = rq_lease_poll_expiry(m, now);
    if (m->held)
        return RQ_REJ_HELD;
    if (m->epoch == 0 || m->counter == UINT32_MAX)
        return RQ_REJ_EXHAUSTED;
    uint64_t exp;
    int rc = expiry_of(now, req_ms, &exp);
    if (rc != RQ_OK)
        return rc;
    m->counter++;
    m->lease_id = ((uint64_t)m->epoch << 32) | m->counter;
    m->holder = c;
    m->expires_ns = exp;
    m->held = true;
    return RQ_OK;
}

int rq_lease_renew(rq_lease_mgr_t *m, rq_conn_t c, uint64_t lease_id,
                   uint32_t req_ms, uint64_t now)
{
    if (!m->held || m->lease_id != lease_id)
        return RQ_REJ_LEASE_MISMATCH;        /* never revives a retired lease */
    if (!same_conn(m->holder, c))
        return RQ_REJ_NOT_OWNER;
    if (now >= m->expires_ns) {
        m->held = false;                      /* expired: retire, do not renew */
        return RQ_REJ_LEASE_EXPIRED;
    }
    uint64_t exp;
    int rc = expiry_of(now, req_ms, &exp);
    if (rc != RQ_OK)
        return rc;
    m->expires_ns = exp;
    return RQ_OK;
}

int rq_lease_release(rq_lease_mgr_t *m, rq_conn_t c, uint64_t lease_id)
{
    if (!m->held || m->lease_id != lease_id)
        return RQ_REJ_LEASE_MISMATCH;
    if (!same_conn(m->holder, c))
        return RQ_REJ_NOT_OWNER;
    m->held = false;
    return RQ_OK;
}

int rq_lease_on_close(rq_lease_mgr_t *m, rq_conn_t c)
{
    if (m->held && same_conn(m->holder, c)) {
        m->held = false;
        return 1;
    }
    return 0;
}

int rq_lease_authorize(const rq_lease_mgr_t *m, rq_conn_t c, uint64_t lease_id,
                       uint64_t now)
{
    if (!m->held)
        return RQ_REJ_NO_AUTHORITY;
    if (m->lease_id != lease_id)
        return RQ_REJ_LEASE_MISMATCH;
    if (!same_conn(m->holder, c))
        return RQ_REJ_NOT_OWNER;
    if (now >= m->expires_ns)
        return RQ_REJ_LEASE_EXPIRED;
    return RQ_OK;
}
