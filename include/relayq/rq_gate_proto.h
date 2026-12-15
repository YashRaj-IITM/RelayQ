/*
 * RelayQ gate devctl protocol (QNX target only). Abstract state machine:
 * states S0/S1, operations TO_S0/TO_S1 — no physical meaning.
 *
 * Path: /dev/relayq/gate. Every request structure is fixed-size, versioned and
 * has reserved fields that must be zero. Identity is NEVER taken from these
 * structures: the gate derives (connection, principal) from the kernel.
 * Framing errors are returned as the devctl() errno (EINVAL, EPERM, ENOSYS);
 * semantic outcomes are returned in the reply `code` (rq_code_t).
 */
#ifndef RQ_GATE_PROTO_H
#define RQ_GATE_PROTO_H
#include <devctl.h>
#include <stdint.h>
#include "relayq/rq_core.h"

#define RQ_GATE_PATH "/dev/relayq/gate"

typedef struct {               /* DCMD_RQ_STATUS (out only) */
    uint16_t version, rsv;
    uint8_t  state, locked, lease_held, rsv1;
    uint32_t epoch;
    uint64_t wal_seq, transitions, lease_id;
    uint64_t expires_in_ms;    /* 0 if no lease */
    uint32_t expiries_by_pulse, revocations_on_close;
    uint32_t recovered_unpublished, unprovenanced;
    uint32_t recovery_status, rsv2;
} rq_gate_status_t;

typedef struct {               /* DCMD_RQ_ACQUIRE / RENEW / RELEASE */
    uint16_t version, rsv;
    uint32_t req_ms;           /* ACQUIRE/RENEW */
    uint64_t lease_id;         /* RENEW/RELEASE (in), ACQUIRE (out) */
    int32_t  code;             /* out: rq_code_t */
    uint32_t rsv2;
    uint64_t expires_in_ms;    /* out */
} rq_gate_lease_t;

typedef struct {               /* DCMD_RQ_COMMAND */
    rq_wire_cmd_t in;
    struct {
        int32_t  code;         /* rq_code_t */
        uint8_t  orig_outcome, state, rsv0, rsv1;
        uint64_t tid;
        uint64_t transitions;
    } out;                     /* must be zero on input */
} rq_gate_cmd_t;

enum { RQ_HOOK_NONE = 0, RQ_HOOK_CRASH_AFTER_COMMIT = 1, RQ_HOOK_CRASH_AFTER_JOURNAL_FILE = 2 };
typedef struct {               /* DCMD_RQ_TEST_ARM (only with --test-hooks) */
    uint16_t version, rsv;
    uint32_t hook;
} rq_gate_hook_t;

#define DCMD_RQ_STATUS   __DIOF(_DCMD_MISC, 0x61, rq_gate_status_t)
#define DCMD_RQ_ACQUIRE  __DIOTF(_DCMD_MISC, 0x62, rq_gate_lease_t)
#define DCMD_RQ_RENEW    __DIOTF(_DCMD_MISC, 0x63, rq_gate_lease_t)
#define DCMD_RQ_RELEASE  __DIOTF(_DCMD_MISC, 0x64, rq_gate_lease_t)
#define DCMD_RQ_COMMAND  __DIOTF(_DCMD_MISC, 0x65, rq_gate_cmd_t)
#define DCMD_RQ_TEST_ARM __DIOT(_DCMD_MISC, 0x66, rq_gate_hook_t)

#endif
