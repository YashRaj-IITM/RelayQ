/* RelayQ application journal. See include/relayq/rq_journal.h. */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "relayq/rq_journal.h"

uint64_t rq_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int write_all(int fd, const char *buf, size_t len)
{
    /* One write() call; a short write is treated as failure, never retried
     * piecemeal, so a record is either fully written or reported failed. */
    ssize_t n = write(fd, buf, len);
    return n == (ssize_t)len ? 0 : -1;
}

/* ---------- epoch persistence ----------
 * In-place overwrite (single writer per process name; /dev/shmem does not
 * guarantee rename). A short/garbled epoch file fails closed on next open. */
static int bump_epoch(const char *base, uint32_t *epoch, const char **stage)
{
    char path[220], buf[32];
    snprintf(path, sizeof path, "%s.epoch", base);
    uint32_t e = 0;
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0) { *stage = "epoch_read"; return -1; }
        buf[n] = '\0';
        char *end = NULL;
        errno = 0;
        unsigned long v = strtoul(buf, &end, 10);
        if (errno || end == buf || *end != '\n' || v == 0 || v >= UINT32_MAX) {
            *stage = "epoch_invalid";          /* invalid recovery state: fail closed */
            errno = EINVAL;
            return -1;
        }
        e = (uint32_t)v;
    } else if (errno != ENOENT) {
        *stage = "epoch_open";
        return -1;
    }
    e++;
    int n = snprintf(buf, sizeof buf, "%" PRIu32 "\n", e);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { *stage = "epoch_create"; return -1; }
    if (write_all(fd, buf, (size_t)n) != 0) { *stage = "epoch_write"; close(fd); return -1; }
    close(fd);
    *epoch = e;
    return 0;
}

int rq_journal_open(rq_journal_t *j, const char *dir, const char *proc,
                    const char *run, const char *abl_csv, int echo)
{
    memset(j, 0, sizeof *j);
    j->fd = -1;
    if (!dir || !proc || !run || strlen(dir) >= sizeof j->dir ||
        strlen(proc) >= sizeof j->proc || strlen(run) >= sizeof j->run)
        return -1;
    for (const char *p = proc; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_'))
            return -1;
    for (const char *p = run; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            return -1;
    strcpy(j->dir, dir);
    strcpy(j->proc, proc);
    strcpy(j->run, run);
    if (abl_csv) {
        if (strlen(abl_csv) >= sizeof j->abl) return -1;
        strcpy(j->abl, abl_csv);
    }
    snprintf(j->base, sizeof j->base, "%s/rq-%s-%s", dir, run, proc);
    if (bump_epoch(j->base, &j->epoch, &j->err_stage) != 0) {
        j->err_no = errno;
        return -1;
    }
    char path[220];
    snprintf(path, sizeof path, "%s.jsonl", j->base);
    j->fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (j->fd < 0) {
        j->err_stage = "journal_open";
        j->err_no = errno;
        return -1;
    }
    j->echo = echo;
    return 0;
}

void rq_journal_close(rq_journal_t *j)
{
    if (j->fd >= 0) close(j->fd);
    j->fd = -1;
}

/* ---------- record building ---------- */
static void dputs(rq_jrec_t *r, const char *s)
{
    size_t n = strlen(s);
    if (r->overflow || r->dlen + n >= sizeof r->d) { r->overflow = 1; return; }
    memcpy(r->d + r->dlen, s, n);
    r->dlen += n;
    r->d[r->dlen] = '\0';
}

static void esc(char *out, size_t cap, const char *in, int *overflow)
{
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        char tmp[8];
        const char *add;
        if (*p == '"') add = "\\\"";
        else if (*p == '\\') add = "\\\\";
        else if (*p < 0x20 || *p >= 0x7f) { snprintf(tmp, sizeof tmp, "\\u%04x", *p); add = tmp; }
        else { tmp[0] = (char)*p; tmp[1] = '\0'; add = tmp; }
        size_t n = strlen(add);
        if (k + n >= cap) { *overflow = 1; break; }
        memcpy(out + k, add, n);
        k += n;
    }
    out[k < cap ? k : cap - 1] = '\0';
}

static void key(rq_jrec_t *r, const char *k)
{
    char e[64];
    esc(e, sizeof e, k, &r->overflow);
    if (r->dlen) dputs(r, ",");
    dputs(r, "\"");
    dputs(r, e);
    dputs(r, "\":");
}

void rq_jrec_begin(rq_jrec_t *r, const char *type)
{
    memset(r, 0, sizeof *r);
    int of = 0;
    esc(r->type, sizeof r->type, type, &of);
    r->overflow = of;
}

void rq_jrec_str(rq_jrec_t *r, const char *k, const char *v)
{
    char e[512];
    esc(e, sizeof e, v ? v : "", &r->overflow);
    key(r, k);
    dputs(r, "\"");
    dputs(r, e);
    dputs(r, "\"");
}

void rq_jrec_u64(rq_jrec_t *r, const char *k, uint64_t v)
{
    char b[32];
    snprintf(b, sizeof b, "%" PRIu64, v);
    key(r, k);
    dputs(r, b);
}

void rq_jrec_i64(rq_jrec_t *r, const char *k, int64_t v)
{
    char b[32];
    snprintf(b, sizeof b, "%" PRId64, v);
    key(r, k);
    dputs(r, b);
}

void rq_jrec_bool(rq_jrec_t *r, const char *k, int v)
{
    key(r, k);
    dputs(r, v ? "true" : "false");
}

void rq_jrec_raw(rq_jrec_t *r, const char *k, const char *v)
{
    key(r, k);
    dputs(r, v);
}

void rq_jrec_ref(rq_jrec_t *r, const char *id)
{
    if (r->nrefs >= RQ_JREFS_MAX || strlen(id) >= sizeof r->refs[0]) { r->overflow = 1; return; }
    strcpy(r->refs[r->nrefs++], id);
}

int rq_jfmt(char *out, size_t cap, const char *run, uint64_t t_ns,
            const char *proc, long pid, uint32_t epoch, uint64_t seq,
            const char *abl_csv, const rq_jrec_t *r)
{
    if (r->overflow) return -1;
    char abl[160] = "";
    size_t al = 0;
    if (abl_csv && *abl_csv) {
        char tmp[64];
        strncpy(tmp, abl_csv, sizeof tmp - 1);
        tmp[sizeof tmp - 1] = '\0';
        for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
            int n = snprintf(abl + al, sizeof abl - al, "%s\"%s\"", al ? "," : "", tok);
            if (n < 0 || (size_t)n >= sizeof abl - al) return -1;
            al += (size_t)n;
        }
    }
    char refs[300] = "";
    size_t rl = 0;
    for (int i = 0; i < r->nrefs; i++) {
        int n = snprintf(refs + rl, sizeof refs - rl, "%s\"%s\"", i ? "," : "", r->refs[i]);
        if (n < 0 || (size_t)n >= sizeof refs - rl) return -1;
        rl += (size_t)n;
    }
    int n = snprintf(out, cap,
        "{\"v\":1,\"run\":\"%s\",\"t\":%" PRIu64 ",\"p\":\"%s\",\"pid\":%ld,\"e\":%" PRIu32
        ",\"s\":%" PRIu64 ",\"id\":\"%s:%" PRIu32 ":%" PRIu64 "\",\"type\":\"%s\",\"abl\":[%s],"
        "\"d\":{%s},\"refs\":[%s]}\n",
        run, t_ns, proc, pid, epoch, seq, proc, epoch, seq, r->type, abl, r->d, refs);
    if (n < 0 || (size_t)n >= cap || n + 5 > RQ_JLINE_MAX) return -1;
    return n;
}

int rq_jrec_emit(rq_journal_t *j, rq_jrec_t *r, char *id_out, size_t id_len)
{
    if (j->fd < 0) return -1;
    char line[RQ_JLINE_MAX + 8];
    uint64_t seq = j->seq + 1;
    int n = rq_jfmt(line + 5, sizeof line - 5, j->run, rq_now_ns(), j->proc,
                    (long)getpid(), j->epoch, seq, j->abl, r);
    if (n < 0) {
        /* never emit a malformed or truncated record: replace with an error record */
        rq_jrec_t e;
        rq_jrec_begin(&e, "JOURNAL_ERROR");
        rq_jrec_str(&e, "lost_type", r->type);
        rq_jrec_str(&e, "reason", "record_too_long");
        n = rq_jfmt(line + 5, sizeof line - 5, j->run, rq_now_ns(), j->proc,
                    (long)getpid(), j->epoch, seq, j->abl, &e);
        if (n < 0) return -1;
    }
    if (write_all(j->fd, line + 5, (size_t)n) != 0)
        return -1;                              /* file first: no file, no evidence */
    j->seq = seq;
    if (j->crash_after_file)
        _exit(98);                              /* TEST HOOK: recorded in file, never mirrored */
    if (j->echo) {
        memcpy(line, "RQJ1 ", 5);
        (void)write_all(STDOUT_FILENO, line, (size_t)n + 5);
    }
    if (id_out)
        snprintf(id_out, id_len, "%s:%" PRIu32 ":%" PRIu64, j->proc, j->epoch, seq);
    return 0;
}

/* ---------- dump ---------- */
static int cmpstr(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

long rq_journal_dump(const char *dir, const char *run, char *counts, size_t cap)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    char *names[64], pfx[80];
    int nn = 0;
    snprintf(pfx, sizeof pfx, "rq-%s-", run);
    size_t pl = strlen(pfx);
    struct dirent *de;
    while ((de = readdir(d)) != NULL && nn < 64) {
        size_t l = strlen(de->d_name);
        if (l > pl + 6 && strncmp(de->d_name, pfx, pl) == 0 && strcmp(de->d_name + l - 6, ".jsonl") == 0)
            names[nn++] = strdup(de->d_name);
    }
    closedir(d);
    qsort(names, (size_t)nn, sizeof names[0], cmpstr);
    long total = 0;
    size_t cl = 0;
    cl += (size_t)snprintf(counts + cl, cap - cl, "{");
    for (int i = 0; i < nn; i++) {
        char path[256], line[2048], out[2400];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        FILE *f = fopen(path, "r");
        long lines = 0;
        if (f) {
            while (fgets(line, sizeof line, f)) {
                lines++;
                size_t l = strlen(line);
                int complete = l > 0 && line[l - 1] == '\n';
                if (complete) line[--l] = '\0';
                /* a final line without newline is a torn write: dumped, flagged */
                int n = snprintf(out, sizeof out, "RQF1 %s %ld %s%s\n", names[i] + pl, lines,
                                 complete ? "" : "TORN ", line);
                if (n > 0) (void)write_all(STDOUT_FILENO, out, (size_t)n);
            }
            fclose(f);
        }
        total += lines;
        if (cl < cap)
            cl += (size_t)snprintf(counts + cl, cap - cl, "%s\"%s\":%ld", i ? "," : "", names[i] + pl, lines);
        free(names[i]);
    }
    if (cl < cap) snprintf(counts + cl, cap - cl, "}");
    return total;
}
