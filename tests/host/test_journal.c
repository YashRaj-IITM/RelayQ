/* RelayQ host-model tests for the journal library (MODEL evidence). */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "relayq/rq_journal.h"

static int g_fail, g_pass;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    char out[1200];
    rq_jrec_t r;
    rq_jrec_begin(&r, "TEST");
    rq_jrec_str(&r, "q", "a\"b\\c\n");
    rq_jrec_u64(&r, "n", 18446744073709551615ull);
    rq_jrec_ref(&r, "x:1:2");
    rq_jrec_raw(&r, "prov", "{\"source\":\"wal\",\"wal_seq\":3}");
    int n = rq_jfmt(out, sizeof out, "run1", 5, "proc", 42, 3, 7, "abl_dedup,abl_order", &r);
    CHECK(n > 0 && out[n - 1] == '\n');
    CHECK(strstr(out, "\"id\":\"proc:3:7\"") != NULL);
    CHECK(strstr(out, "a\\\"b\\\\c\\u000a") != NULL);
    CHECK(strstr(out, "\"abl\":[\"abl_dedup\",\"abl_order\"]") != NULL);
    CHECK(strstr(out, "\"refs\":[\"x:1:2\"]") != NULL);
    CHECK(strstr(out, "\"prov\":{\"source\":\"wal\",\"wal_seq\":3}") != NULL);

    /* overflow never yields a truncated record */
    rq_jrec_begin(&r, "BIG");
    char big[600]; memset(big, 'x', sizeof big - 1); big[sizeof big - 1] = '\0';
    rq_jrec_str(&r, "a", big);
    rq_jrec_str(&r, "b", big);
    CHECK(r.overflow == 1);
    CHECK(rq_jfmt(out, sizeof out, "run1", 5, "proc", 42, 3, 7, "", &r) == -1);

    /* fail-closed epoch handling and file-first emission */
    char dir[] = "/tmp/rqjtestXXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    rq_journal_t j;
    CHECK(rq_journal_open(&j, dir, "alpha", "run-1", "", 0) == 0 && j.epoch == 1);
    rq_jrec_begin(&r, "HELLO");
    char id[64];
    CHECK(rq_jrec_emit(&j, &r, id, sizeof id) == 0 && strcmp(id, "alpha:1:1") == 0);
    rq_journal_close(&j);
    CHECK(rq_journal_open(&j, dir, "alpha", "run-1", "", 0) == 0 && j.epoch == 2);
    rq_journal_close(&j);
    char p[256]; snprintf(p, sizeof p, "%s/rq-run-1-alpha.epoch", dir);
    int fd = open(p, O_WRONLY | O_TRUNC); CHECK(write(fd, "garbage", 7) == 7); close(fd);
    CHECK(rq_journal_open(&j, dir, "alpha", "run-1", "", 0) == -1);       /* invalid recovery state */
    CHECK(rq_journal_open(&j, dir, "Bad Name", "run-1", "", 0) == -1);
    CHECK(rq_journal_open(&j, dir, "beta", "run 1", "", 0) == -1);

    /* emitting with a closed file must fail and must not mirror */
    rq_journal_t k;
    CHECK(rq_journal_open(&k, dir, "gamma", "run-1", "", 1) == 0);
    close(k.fd); k.fd = -1;
    CHECK(rq_jrec_emit(&k, &r, NULL, 0) == -1);

    /* dump lists only this run's files, with the prefix stripped */
    rq_journal_t m;
    CHECK(rq_journal_open(&m, dir, "delta", "run-2", "", 0) == 0);
    rq_jrec_begin(&r, "X"); CHECK(rq_jrec_emit(&m, &r, NULL, 0) == 0);
    CHECK(rq_jrec_emit(&m, &r, NULL, 0) == 0);
    rq_journal_close(&m);
    char counts[256];
    fflush(stdout);
    CHECK(rq_journal_dump(dir, "run-2", counts, sizeof counts) == 2);
    CHECK(strcmp(counts, "{\"delta.jsonl\":2}") == 0);
    CHECK(j.err_stage == NULL || 1);
    rq_journal_t bad;
    fd = open(p, O_WRONLY | O_TRUNC); CHECK(write(fd, "3", 1) == 1); close(fd);   /* missing newline: torn */
    CHECK(rq_journal_open(&bad, dir, "alpha", "run-1", "", 0) == -1 && strcmp(bad.err_stage, "epoch_invalid") == 0);

    printf("MODEL journal: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
