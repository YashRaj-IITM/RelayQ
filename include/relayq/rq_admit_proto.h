/*
 * RelayQ admission protocol (QNX native message passing; target only).
 * rq_synth --MsgSend--> rq_admit (name "relayq_admit") --devctl--> rq_gate.
 *
 * Synthetic events are abstract: (src_id, src_epoch, st_num, sq_num) is a
 * sequence key, `value` (0/1) is the abstract S0/S1 the event asks for, and
 * (gen_ns, tal_ms) bound its lifetime. No physical meaning.
 * Identity of the sender is derived by rq_admit from the kernel; it is never
 * read from the message.
 */
#ifndef RQ_ADMIT_PROTO_H
#define RQ_ADMIT_PROTO_H
#include <stdint.h>

#define RQ_ADMIT_NAME       "relayq_admit"
#define RQ_MSG_EVENT        0x0401u
#define RQ_MSG_ADMIT_STATUS 0x0402u
#define RQ_MSG_TEST_CLOCK   0x0403u   /* TEST ONLY (rq_admit --test-hooks): simulate clock regression */

typedef struct {
    uint16_t type, version;     /* RQ_MSG_EVENT, 1 */
    uint8_t  value, rsv0;       /* value: 0 -> S0, 1 -> S1 */
    uint16_t rsv1;
    uint32_t src_id, src_epoch, st_num, sq_num;
    uint32_t tal_ms, rsv2;
    uint64_t gen_ns;            /* CLOCK_MONOTONIC at generation */
} rq_event_msg_t;
_Static_assert(sizeof(rq_event_msg_t) == 40, "event message must be 40 bytes");

typedef struct {
    int32_t  code;              /* admission result: ACC_OK, ACC_REQUALIFYING or REJ_* */
    int32_t  gate_code;         /* gate result of an issued command, 0 if none, -1 unknown */
    uint8_t  armed, locked, rsv[2];
    uint32_t accepted_since_start;
    uint64_t tid;               /* gate transition id if applied/duplicate */
} rq_event_reply_t;

typedef struct {
    uint16_t type, version;     /* RQ_MSG_ADMIT_STATUS, 1 */
    uint32_t rsv;
} rq_admit_status_req_t;

typedef struct {
    uint8_t  armed, locked, lease_held, wm_valid;
    uint32_t epoch, accepted_since_start, k_required;
    uint32_t wm_epoch, wm_st, wm_sq, ckpt_status;
    uint64_t lease_id;
    uint64_t admitted, rejected, commands, authority_losses;
    int32_t  last_retry_code, rsv2;
    uint64_t last_retry_tid;
} rq_admit_status_t;

typedef struct {
    uint16_t type, version;     /* RQ_MSG_TEST_CLOCK, 1 */
    uint32_t regress_ms;        /* subtract from rq_admit's clock from now on */
} rq_admit_test_clock_t;

#endif
