/*
 * leasegate policy — implementation. Standard C11 only (no QNX headers).
 * Written for the RelayQ codelab. MIT License (see the repository LICENSE).
 */
#include "lg_policy.h"

const char *lg_result_name(int r)
{
    switch (r) {
    case LG_OK:            return "OK";
    case LG_E_NO_LEASE:    return "NO_LEASE";
    case LG_E_WRONG_LEASE: return "WRONG_LEASE";
    case LG_E_NOT_HOLDER:  return "NOT_HOLDER";
    case LG_E_EXPIRED:     return "EXPIRED";
    case LG_E_BUSY:        return "BUSY";
    case LG_E_BAD_TERM:    return "BAD_TERM";
    case LG_E_NOT_ALLOWED: return "NOT_ALLOWED";
    case LG_E_BAD_REQUEST: return "BAD_REQUEST";
    case LG_E_EXHAUSTED:   return "EXHAUSTED";
    default:               return "UNKNOWN";
    }
}

static bool same_who(lg_who_t a, lg_who_t b)
{
    return a.conn == b.conn && a.uid == b.uid;
}

void lg_lease_init(lg_lease_t *l)
{
    l->held = false;
    l->lease_id = 0;
    l->holder.conn = 0;
    l->holder.uid = 0;
    l->deadline_ns = 0;
    l->last_id = 0;
}

int lg_grant(lg_lease_t *l, lg_who_t who, uint32_t term_ms, uint64_t now_ns,
             uint64_t *lease_id_out)
{
    if (l->held && now_ns < l->deadline_ns)
        return LG_E_BUSY;
    if (term_ms < LG_TERM_MIN_MS || term_ms > LG_TERM_MAX_MS)
        return LG_E_BAD_TERM;
    uint64_t term_ns = (uint64_t)term_ms * LG_NS_PER_MS;
    if (now_ns > UINT64_MAX - term_ns || l->last_id == UINT64_MAX)
        return LG_E_EXHAUSTED;                 /* fail closed, never wrap */
    l->last_id++;
    l->held = true;
    l->lease_id = l->last_id;
    l->holder = who;
    l->deadline_ns = now_ns + term_ns;
    if (lease_id_out)
        *lease_id_out = l->lease_id;
    return LG_OK;
}

int lg_authorize(const lg_lease_t *l, lg_who_t who, uint64_t lease_id,
                 uint64_t now_ns)
{
    if (!l->held)
        return LG_E_NO_LEASE;
    if (l->lease_id != lease_id)
        return LG_E_WRONG_LEASE;
    if (!same_who(l->holder, who))
        return LG_E_NOT_HOLDER;
    if (now_ns >= l->deadline_ns)              /* the deadline itself is too late */
        return LG_E_EXPIRED;
    return LG_OK;
}

int lg_release(lg_lease_t *l, lg_who_t who, uint64_t lease_id)
{
    if (!l->held)
        return LG_E_NO_LEASE;
    if (l->lease_id != lease_id)
        return LG_E_WRONG_LEASE;
    if (!same_who(l->holder, who))
        return LG_E_NOT_HOLDER;
    l->held = false;
    return LG_OK;
}

int lg_expire_due(lg_lease_t *l, uint64_t now_ns)
{
    if (l->held && now_ns >= l->deadline_ns) {
        l->held = false;
        return 1;
    }
    return 0;
}

int lg_drop_connection(lg_lease_t *l, uint64_t conn)
{
    if (l->held && l->holder.conn == conn) {
        l->held = false;
        return 1;
    }
    return 0;
}
