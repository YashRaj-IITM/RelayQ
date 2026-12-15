/*
 * leasegate policy — the pure decision logic of the codelab example.
 *
 * Written for the RelayQ codelab "Permission Has a Boundary". MIT License
 * (see the repository LICENSE). This file uses only standard C11 headers, so
 * it builds and is unit-tested on any host; the QNX-specific code lives in
 * lg_server.c.
 *
 * Model: at most ONE lease exists at a time. A lease is a grant of authority
 * to one (connection, uid) pair until a monotonic deadline. Every identity
 * passed in here must come from the SERVER (OCB + kernel-reported
 * credentials), never from a field the client wrote.
 *
 * Teaching example only: an abstract counter is the "protected action". It has
 * no physical meaning and is not a safety mechanism.
 */
#ifndef LG_POLICY_H
#define LG_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define LG_NS_PER_MS   1000000ull
#define LG_TERM_MIN_MS 10u       /* shortest lease the server will grant */
#define LG_TERM_MAX_MS 10000u    /* longest lease the server will grant  */

/* Result codes returned in the reply's `result` field (semantic outcomes).
 * Framing problems (wrong size, wrong direction) are reported as the
 * devctl() errno instead, so the two kinds of failure never mix. */
enum {
    LG_OK             = 0,
    LG_E_NO_LEASE     = 1,  /* no lease is currently held               */
    LG_E_WRONG_LEASE  = 2,  /* a lease is held, but not this lease id    */
    LG_E_NOT_HOLDER   = 3,  /* right lease id, wrong connection or uid   */
    LG_E_EXPIRED      = 4,  /* right holder, but the deadline has passed */
    LG_E_BUSY         = 5,  /* acquire refused: someone holds a lease    */
    LG_E_BAD_TERM     = 6,  /* requested term outside the allowed range  */
    LG_E_NOT_ALLOWED  = 7,  /* uid is not on the server's grant list     */
    LG_E_BAD_REQUEST  = 8,  /* wrong version or non-zero reserved field  */
    LG_E_EXHAUSTED    = 9   /* lease ids or deadline arithmetic exhausted */
};

const char *lg_result_name(int result);

/* Who is asking, as established by the server. */
typedef struct {
    uint64_t conn;   /* server-assigned per-open token (one per OCB) */
    uint32_t uid;    /* effective uid reported by the kernel         */
} lg_who_t;

typedef struct {
    bool     held;
    uint64_t lease_id;      /* valid only while held; never reused        */
    lg_who_t holder;
    uint64_t deadline_ns;   /* CLOCK_MONOTONIC; valid iff now < deadline  */
    uint64_t last_id;       /* last lease id issued (0 = none yet)        */
} lg_lease_t;

void lg_lease_init(lg_lease_t *l);

/* Grants a new lease of term_ms to `who`. Fails with LG_E_BUSY while a lease
 * is held and not yet past its deadline. The caller should run
 * lg_expire_due() first if it wants an overdue lease retired (and counted). */
int  lg_grant(lg_lease_t *l, lg_who_t who, uint32_t term_ms, uint64_t now_ns,
              uint64_t *lease_id_out);

/* The authority check for a command. Pure: changes nothing. Checks, in order:
 * held, lease id, holder (connection AND uid), deadline. */
int  lg_authorize(const lg_lease_t *l, lg_who_t who, uint64_t lease_id,
                  uint64_t now_ns);

/* Voluntary release by the holder. */
int  lg_release(lg_lease_t *l, lg_who_t who, uint64_t lease_id);

/* Retires the lease if its deadline has passed. Returns 1 if it retired one. */
int  lg_expire_due(lg_lease_t *l, uint64_t now_ns);

/* Retires the lease if `conn` holds it. Returns 1 if it revoked one. */
int  lg_drop_connection(lg_lease_t *l, uint64_t conn);

#endif
