/* RelayQ pure core: closed enum names, CRC-32, time/freshness primitive. */
#include "relayq/rq_core.h"

const char *rq_code_name(int code)
{
    switch (code) {
    case RQ_OK: return "OK";
    case RQ_APPLIED: return "APPLIED";
    case RQ_NOOP_ALREADY: return "NOOP_ALREADY";
    case RQ_DUPLICATE: return "DUPLICATE";
    case RQ_REJ_BAD_SIZE: return "REJ_BAD_SIZE";
    case RQ_REJ_BAD_VERSION: return "REJ_BAD_VERSION";
    case RQ_REJ_BAD_ENUM: return "REJ_BAD_ENUM";
    case RQ_REJ_BAD_RESERVED: return "REJ_BAD_RESERVED";
    case RQ_REJ_NOT_OWNER: return "REJ_NOT_OWNER";
    case RQ_REJ_FENCED: return "REJ_FENCED";
    case RQ_REJ_OUT_OF_ORDER: return "REJ_OUT_OF_ORDER";
    case RQ_REJ_EXHAUSTED: return "REJ_EXHAUSTED";
    case RQ_REJ_ID_EXPIRED: return "REJ_ID_EXPIRED";
    case RQ_REJ_ID_CONFLICT: return "REJ_ID_CONFLICT";
    case RQ_REJ_NO_AUTHORITY: return "REJ_NO_AUTHORITY";
    case RQ_REJ_LEASE_MISMATCH: return "REJ_LEASE_MISMATCH";
    case RQ_REJ_LEASE_EXPIRED: return "REJ_LEASE_EXPIRED";
    case RQ_REJ_HELD: return "REJ_HELD";
    case RQ_REJ_PRINCIPAL: return "REJ_PRINCIPAL";
    case RQ_REJ_STALE_BASIS: return "REJ_STALE_BASIS";
    case RQ_REJ_FUTURE_TS: return "REJ_FUTURE_TS";
    case RQ_REJ_BAD_TAL: return "REJ_BAD_TAL";
    case RQ_REJ_EXPIRED: return "REJ_EXPIRED";
    case RQ_REJ_REPLAY: return "REJ_REPLAY";
    case RQ_REJ_OLD_EPOCH: return "REJ_OLD_EPOCH";
    case RQ_REJ_UNKNOWN_SOURCE: return "REJ_UNKNOWN_SOURCE";
    case RQ_REJ_LOCKED: return "REJ_LOCKED";
    case RQ_ACC_OK: return "ACC_OK";
    case RQ_ACC_REQUALIFYING: return "ACC_REQUALIFYING";
    case RQ_RECOVER_COLD: return "RECOVER_COLD";
    case RQ_RECOVER_OK: return "RECOVER_OK";
    case RQ_RECOVER_TORN_TAIL: return "RECOVER_TORN_TAIL";
    case RQ_RECOVER_INVALID: return "RECOVER_INVALID";
    case RQ_ERR_INTERNAL: return "ERR_INTERNAL";
    default: return NULL;
    }
}

uint32_t rq_crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

int rq_time_check(uint64_t gen_ns, uint32_t tal_ms, uint64_t now_ns, bool skip_age)
{
    if (tal_ms < RQ_TAL_MIN_MS || tal_ms > RQ_TAL_MAX_MS)
        return RQ_REJ_BAD_TAL;
    if (gen_ns > now_ns)                      /* one guest clock: no tolerance */
        return RQ_REJ_FUTURE_TS;
    if (skip_age)
        return RQ_OK;
    uint64_t age = now_ns - gen_ns;           /* no underflow: gen <= now */
    uint64_t lim = (uint64_t)tal_ms * RQ_NS_PER_MS;  /* <= 6e13, no overflow */
    return age > lim ? RQ_REJ_EXPIRED : RQ_OK;
}
