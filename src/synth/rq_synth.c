/*
 * rq_synth — RelayQ scripted synthetic event source (Phase 3B-2, I6).
 *
 * ABSTRACT, NON-DEPLOYABLE SOFTWARE STATE-MACHINE EXERCISE. Emits only the
 * scripted synthetic events given on its command line: no inputs, no devices,
 * no physical meaning. Each event is a sequence key plus an abstract value
 * (0 -> S0, 1 -> S1) and a bounded lifetime, sent to rq_admit by native
 * QNX message passing (name_open + MsgSend).
 *
 * Usage: rq_synth --run RUN --script LABEL --epoch E --st ST --sq FIRST
 *                 --count N --values PATTERN [--period-ms P] [--tal-ms T]
 *                 [--backdate-ms B] [--src-id ID] [--result-fd FD]
 *   PATTERN  string of '0'/'1', used cyclically for consecutive events
 *   B        age given to each event at generation (negative: future-dated)
 *   FD       if given, one line per event "<admit_code> <gate_code> <tid>"
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <unistd.h>
#include "relayq/rq_admit_proto.h"
#include "relayq/rq_core.h"
#include "relayq/rq_journal.h"

int main(int argc, char **argv)
{
    const char *run = NULL, *script = "unnamed", *values = "1";
    uint32_t epoch = 1, st = 1, sq = 1, count = 1, period = 50, tal = 3000, src = 7;
    long backdate = 0;
    int rfd = -1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!v) { fprintf(stderr, "rq_synth: missing value for %s\n", a); return 2; }
        i++;
        if (!strcmp(a, "--run")) run = v;
        else if (!strcmp(a, "--script")) script = v;
        else if (!strcmp(a, "--values")) values = v;
        else if (!strcmp(a, "--epoch")) epoch = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--st")) st = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--sq")) sq = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--count")) count = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--period-ms")) period = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--tal-ms")) tal = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--src-id")) src = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--backdate-ms")) backdate = strtol(v, NULL, 10);
        else if (!strcmp(a, "--result-fd")) rfd = (int)strtol(v, NULL, 10);
        else { fprintf(stderr, "rq_synth: bad argument %s\n", a); return 2; }
    }
    size_t np = strlen(values);
    if (!run || np == 0 || strspn(values, "01") != np || count == 0 || count > 1000) {
        fprintf(stderr, "usage: rq_synth --run RUN --script L --values [01]+ --count 1..1000 ...\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    rq_journal_t J;
    if (rq_journal_open(&J, "/dev/shmem", "rq_synth", run, "", 1) != 0) return 3;
    rq_jrec_t r;
    rq_jrec_begin(&r, "SYNTH_START");
    rq_jrec_str(&r, "script", script);
    rq_jrec_u64(&r, "src", src);
    rq_jrec_u64(&r, "src_epoch", epoch);
    rq_jrec_u64(&r, "st", st);
    rq_jrec_u64(&r, "first_sq", sq);
    rq_jrec_u64(&r, "count", count);
    rq_jrec_str(&r, "values", values);
    rq_jrec_u64(&r, "tal_ms", tal);
    rq_jrec_i64(&r, "backdate_ms", backdate);
    rq_jrec_str(&r, "model", "scripted synthetic events only; no physical meaning");
    if (rq_jrec_emit(&J, &r, NULL, 0) != 0) return 3;

    int coid = name_open(RQ_ADMIT_NAME, 0);
    uint32_t sent = 0, failed = 0;
    for (uint32_t k = 0; k < count; k++) {
        rq_event_msg_t m;
        memset(&m, 0, sizeof m);
        m.type = RQ_MSG_EVENT; m.version = 1;
        m.value = (uint8_t)(values[k % np] - '0');
        m.src_id = src; m.src_epoch = epoch; m.st_num = st; m.sq_num = sq + k;
        m.tal_ms = tal;
        int64_t now = (int64_t)rq_now_ns();
        m.gen_ns = (uint64_t)(now - (int64_t)backdate * (int64_t)RQ_NS_PER_MS);
        rq_event_reply_t rep;
        memset(&rep, 0, sizeof rep);
        int e = coid == -1 ? errno : (MsgSend(coid, &m, sizeof m, &rep, sizeof rep) == -1 ? errno : EOK);
        rq_jrec_begin(&r, "EVENT_SENT");
        rq_jrec_str(&r, "script", script);
        rq_jrec_u64(&r, "src", src);
        rq_jrec_u64(&r, "src_epoch", epoch);
        rq_jrec_u64(&r, "st", st);
        rq_jrec_u64(&r, "sq", m.sq_num);
        rq_jrec_u64(&r, "value", m.value);
        rq_jrec_u64(&r, "tal_ms", tal);
        rq_jrec_i64(&r, "backdate_ms", backdate);
        if (e != EOK) {
            rq_jrec_str(&r, "admit_result", "SEND_FAILED");
            rq_jrec_i64(&r, "errno", e);
            failed++;
        } else {
            const char *an = rq_code_name(rep.code), *gn = rep.gate_code > 0 ? rq_code_name(rep.gate_code) : NULL;
            rq_jrec_str(&r, "admit_result", an ? an : "?");
            rq_jrec_str(&r, "gate_result", gn ? gn : rep.gate_code == 0 ? "NONE" : "UNKNOWN");
            if (rep.tid) rq_jrec_u64(&r, "tid", rep.tid);
            sent++;
        }
        (void)rq_jrec_emit(&J, &r, NULL, 0);
        if (rfd >= 0) {
            char line[64];
            int n = snprintf(line, sizeof line, "%d %d %" PRIu64 "\n", e == EOK ? rep.code : -1000 - e,
                             e == EOK ? rep.gate_code : 0, rep.tid);
            (void)!write(rfd, line, (size_t)n);
        }
        if (k + 1 < count && period) usleep(period * 1000u);
    }
    rq_jrec_begin(&r, "SYNTH_END");
    rq_jrec_str(&r, "script", script);
    rq_jrec_u64(&r, "sent", sent);
    rq_jrec_u64(&r, "send_failed", failed);
    (void)rq_jrec_emit(&J, &r, NULL, 0);
    if (coid != -1) name_close(coid);
    rq_journal_close(&J);
    return failed ? 1 : 0;
}
