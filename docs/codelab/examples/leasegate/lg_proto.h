/*
 * leasegate devctl protocol (QNX target only).
 * Written for the RelayQ codelab. MIT License (see the repository LICENSE).
 *
 * Every structure is fixed-size and versioned, and its reserved fields must
 * be zero. No structure carries an identity: the server derives the caller's
 * connection from the OCB and the caller's uid from the kernel.
 */
#ifndef LG_PROTO_H
#define LG_PROTO_H

#include <devctl.h>
#include <stdint.h>

#define LG_PATH          "/dev/codelab/leasegate"
#define LG_PROTO_VERSION 1u

typedef struct {                 /* DCMD_LG_ACQUIRE and DCMD_LG_RELEASE      */
    uint16_t version;            /* in: LG_PROTO_VERSION                      */
    uint16_t rsv;                /* in: 0                                     */
    uint32_t term_ms;            /* in: ACQUIRE only (0 for RELEASE)          */
    uint64_t lease_id;           /* in: RELEASE; out: ACQUIRE (0 on failure)  */
    int32_t  result;             /* out: LG_OK or LG_E_*; must be 0 on input  */
    uint32_t rsv2;               /* in: 0                                     */
} lg_lease_req_t;

typedef struct {                 /* DCMD_LG_COMMAND                           */
    uint16_t version;            /* in: LG_PROTO_VERSION                      */
    uint16_t rsv;                /* in: 0                                     */
    uint32_t rsv1;               /* in: 0                                     */
    uint64_t lease_id;           /* in: the lease the caller claims to hold   */
    int32_t  result;             /* out; must be 0 on input                   */
    uint32_t rsv2;               /* in: 0                                     */
    uint64_t applied;            /* out: server's applied-command counter     */
} lg_cmd_req_t;

typedef struct {                 /* DCMD_LG_STATUS (out only)                 */
    uint16_t version, rsv;
    uint8_t  held, rsv1[3];
    uint64_t lease_id;           /* 0 when no lease is held                   */
    uint64_t remaining_ms;       /* 0 when no lease is held                   */
    uint64_t applied;            /* commands that passed the authority check  */
    uint64_t suppressed;         /* commands that were refused                */
    uint32_t grants;
    uint32_t releases;
    uint32_t expiries_by_pulse;  /* retired by the one-shot timer pulse       */
    uint32_t expiries_inline;    /* retired by a request that found it overdue */
    uint32_t revocations_on_close;
    uint32_t rsv2;
} lg_status_t;

typedef struct {                 /* DCMD_LG_STALL (server needs --debug-stall) */
    uint16_t version, rsv;
    uint32_t ms;                 /* 1..5000: block the dispatch loop this long */
} lg_stall_req_t;

#define DCMD_LG_STATUS   __DIOF (_DCMD_MISC, 0x41, lg_status_t)
#define DCMD_LG_ACQUIRE  __DIOTF(_DCMD_MISC, 0x42, lg_lease_req_t)
#define DCMD_LG_RELEASE  __DIOTF(_DCMD_MISC, 0x43, lg_lease_req_t)
#define DCMD_LG_COMMAND  __DIOTF(_DCMD_MISC, 0x44, lg_cmd_req_t)
#define DCMD_LG_STALL    __DIOT (_DCMD_MISC, 0x45, lg_stall_req_t)
/* 0x46 is left free for DCMD_LG_RENEW (Exercise 3). */

#endif
