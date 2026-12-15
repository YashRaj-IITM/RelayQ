/*
 * RelayQ application journal (POSIX; builds on QNX and on the Linux host).
 *
 * Ordering rule (correction 2): a record is appended to the process's own
 * journal file FIRST; only if that write fully succeeds is the identical
 * record mirrored to the console as "RQJ1 <json>". The file is the evidence
 * of record; the console stream is a mirror that may be missing records if
 * a process dies between the two writes. Runs end with a framed dump of all
 * journal files ("RQF1 ...") sealed by "RQE1 {...}" with per-file line counts.
 *
 * /dev/shmem persistence covers PROCESS restarts only. It is not durable
 * across a guest reboot (correction 7).
 */
#ifndef RQ_JOURNAL_H
#define RQ_JOURNAL_H

#include <stddef.h>
#include <stdint.h>

#define RQ_JLINE_MAX   1000   /* max bytes of one record line incl. prefix/newline */
#define RQ_JREFS_MAX   4

typedef struct {
    int      fd;
    int      echo;            /* mirror to console (stdout) */
    char     dir[96];
    char     proc[24];
    char     run[48];
    char     abl[64];         /* comma separated ablation flags, "" if none */
    char     base[200];       /* <dir>/rq-<run>-<proc> (flat: /dev/shmem has no mkdir) */
    const char *err_stage;    /* which step failed, for fail-closed diagnostics */
    int      crash_after_file; /* TEST HOOK: _exit(98) after the file write, before the console mirror */
    int      err_no;
    uint32_t epoch;
    uint64_t seq;
} rq_journal_t;

typedef struct {
    char   d[640];            /* body of the "d" object */
    size_t dlen;
    int    overflow;
    char   refs[RQ_JREFS_MAX][64];
    int    nrefs;
    char   type[32];
} rq_jrec_t;

/* Returns 0 on success, -1 on failure (fail closed: caller must not proceed
 * as if journaling works). Increments the per-process epoch persisted in
 * <dir>/<proc>.epoch; an unparsable epoch file is a failure. */
int  rq_journal_open(rq_journal_t *j, const char *dir, const char *proc,
                     const char *run, const char *abl_csv, int echo);
void rq_journal_close(rq_journal_t *j);

void rq_jrec_begin(rq_jrec_t *r, const char *type);
void rq_jrec_str(rq_jrec_t *r, const char *key, const char *val);
void rq_jrec_u64(rq_jrec_t *r, const char *key, uint64_t val);
void rq_jrec_i64(rq_jrec_t *r, const char *key, int64_t val);
void rq_jrec_bool(rq_jrec_t *r, const char *key, int val);
void rq_jrec_ref(rq_jrec_t *r, const char *id);
/* Inserts a caller-built JSON value verbatim (objects/arrays). The caller must
 * build it only from numbers and rq-escaped strings. */
void rq_jrec_raw(rq_jrec_t *r, const char *key, const char *json_value);

/* Emits the record. id_out (optional) receives "proc:epoch:seq".
 * Returns 0 on success, -1 if the file write failed (nothing mirrored). */
int  rq_jrec_emit(rq_journal_t *j, rq_jrec_t *r, char *id_out, size_t id_len);

/* Pure formatter used by emit (host-testable). Returns line length
 * (without the RQJ1 prefix, including trailing '\n') or -1 on overflow. */
int  rq_jfmt(char *out, size_t cap, const char *run, uint64_t t_ns,
             const char *proc, long pid, uint32_t epoch, uint64_t seq,
             const char *abl_csv, const rq_jrec_t *r);

/* Prints "RQF1 <proc>.jsonl <lineno> <line>" for every line of every journal
 * file of this run (<dir>/rq-<run>-<proc>.jsonl, sorted by name) and returns
 * the total lines, or -1 on error. Per-file counts go into counts_json. */
long rq_journal_dump(const char *dir, const char *run, char *counts_json, size_t cap);

uint64_t rq_now_ns(void);

#endif
