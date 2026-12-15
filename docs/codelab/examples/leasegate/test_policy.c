/*
 * Host unit test for lg_policy.c (no QNX needed).
 * Written for the RelayQ codelab. MIT License (see the repository LICENSE).
 *
 *   cc -std=c11 -Wall -Wextra -Werror -pedantic -o test_policy test_policy.c lg_policy.c
 *   ./test_policy
 */
#include <stdint.h>
#include <stdio.h>
#include "lg_policy.h"

static int pass, fail;
#define EXPECT(cond) do { if (cond) pass++; else { fail++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define MS(x) ((uint64_t)(x) * LG_NS_PER_MS)

int main(void)
{
    const lg_who_t A = { 1, 0 }, B = { 2, 0 }, A_OTHER_UID = { 1, 1001 };
    lg_lease_t l;
    uint64_t id = 0, id2 = 0;
    const uint64_t t0 = MS(1000);

    /* nothing held */
    lg_lease_init(&l);
    EXPECT(lg_authorize(&l, A, 1, t0) == LG_E_NO_LEASE);
    EXPECT(lg_authorize(&l, A, 0, t0) == LG_E_NO_LEASE);
    EXPECT(lg_release(&l, A, 1) == LG_E_NO_LEASE);

    /* bounded terms */
    EXPECT(lg_grant(&l, A, 0, t0, &id) == LG_E_BAD_TERM);
    EXPECT(lg_grant(&l, A, LG_TERM_MIN_MS - 1, t0, &id) == LG_E_BAD_TERM);
    EXPECT(lg_grant(&l, A, LG_TERM_MAX_MS + 1, t0, &id) == LG_E_BAD_TERM);
    EXPECT(!l.held);

    /* grant and authorise */
    EXPECT(lg_grant(&l, A, 300, t0, &id) == LG_OK);
    EXPECT(id == 1 && l.held && l.deadline_ns == t0 + MS(300));
    EXPECT(lg_authorize(&l, A, id, t0) == LG_OK);
    EXPECT(lg_authorize(&l, A, id, t0 + MS(300) - 1) == LG_OK);      /* last valid ns */

    /* the deadline is exclusive */
    EXPECT(lg_authorize(&l, A, id, t0 + MS(300)) == LG_E_EXPIRED);
    EXPECT(lg_authorize(&l, A, id, t0 + MS(5000)) == LG_E_EXPIRED);
    EXPECT(l.held);                                                   /* authorize is pure */

    /* identity: wrong id, other connection, same connection with another uid */
    EXPECT(lg_authorize(&l, A, id + 1, t0) == LG_E_WRONG_LEASE);
    EXPECT(lg_authorize(&l, B, id, t0) == LG_E_NOT_HOLDER);
    EXPECT(lg_authorize(&l, A_OTHER_UID, id, t0) == LG_E_NOT_HOLDER);
    EXPECT(lg_release(&l, B, id) == LG_E_NOT_HOLDER);

    /* one lease at a time */
    EXPECT(lg_grant(&l, B, 300, t0 + MS(10), &id2) == LG_E_BUSY);

    /* expiry */
    EXPECT(lg_expire_due(&l, t0 + MS(300) - 1) == 0 && l.held);
    EXPECT(lg_expire_due(&l, t0 + MS(300)) == 1 && !l.held);
    EXPECT(lg_expire_due(&l, t0 + MS(301)) == 0);                     /* idempotent */
    EXPECT(lg_authorize(&l, A, id, t0 + MS(301)) == LG_E_NO_LEASE);

    /* an overdue lease does not block a new grant; ids are never reused */
    lg_lease_init(&l);
    EXPECT(lg_grant(&l, A, 100, t0, &id) == LG_OK);
    EXPECT(lg_grant(&l, B, 100, t0 + MS(100), &id2) == LG_OK);
    EXPECT(id2 == id + 1);
    EXPECT(lg_authorize(&l, A, id, t0 + MS(150)) == LG_E_WRONG_LEASE);
    EXPECT(lg_authorize(&l, B, id2, t0 + MS(150)) == LG_OK);

    /* release by the holder; old id stays dead */
    EXPECT(lg_release(&l, B, id2) == LG_OK && !l.held);
    EXPECT(lg_authorize(&l, B, id2, t0 + MS(150)) == LG_E_NO_LEASE);
    EXPECT(lg_grant(&l, B, 100, t0 + MS(150), &id) == LG_OK && id == id2 + 1);

    /* connection close */
    EXPECT(lg_drop_connection(&l, A.conn) == 0 && l.held);            /* not the holder */
    EXPECT(lg_drop_connection(&l, B.conn) == 1 && !l.held);
    EXPECT(lg_drop_connection(&l, B.conn) == 0);

    /* overflow fails closed */
    lg_lease_init(&l);
    EXPECT(lg_grant(&l, A, 100, UINT64_MAX - 5, &id) == LG_E_EXHAUSTED && !l.held);
    l.last_id = UINT64_MAX;
    EXPECT(lg_grant(&l, A, 100, t0, &id) == LG_E_EXHAUSTED && !l.held);

    /* names */
    EXPECT(lg_result_name(LG_E_EXPIRED)[0] == 'E');
    EXPECT(lg_result_name(12345)[0] == 'U');

    printf("leasegate policy: %d checks passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
