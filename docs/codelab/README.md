# Permission Has a Boundary

**Building expiring, connection-bound authority with QNX 8.0 resource managers**

A hands-on codelab. You will build `leasegate`, a small native QNX resource manager that grants *leases*: authority that belongs to one connection, ends at a deadline and disappears when its holder goes away. Then you will test it, break it on purpose and compare it with the production-style implementation in RelayQ.

| | |
|---|---|
| **Level** | Intermediate C; no prior resource-manager experience needed |
| **Time** | About 2–3 hours, plus 30–60 minutes per advanced exercise |
| **You build** | `lg_server` (resource manager), `lg_client` (client and self-test), a host unit test and a QEMU image |
| **Platform** | QNX SDP 8.0, x86_64 guest under QEMU. The policy unit test runs on any host |
| **Code** | [`examples/leasegate/`](examples/leasegate/) and [`examples/image/`](examples/image/), MIT License |

> **Scope.** `leasegate` is a teaching example. The protected action is an abstract counter with no physical meaning. Nothing in this codelab is a safety mechanism. All timings are functional test parameters under emulation, not real-time guarantees or performance measurements.

## Contents

1. [Why bounded authority?](#1-why-bounded-authority)
2. [Prerequisites and setup](#2-prerequisites-and-setup)
3. [Resource-manager fundamentals](#3-resource-manager-fundamentals)
4. [Connection-scoped state in the OCB](#4-connection-scoped-state-in-the-ocb)
5. [Client identity from the kernel](#5-client-identity-from-the-kernel)
6. [Granting bounded authority](#6-granting-bounded-authority)
7. [Expiry with a one-shot timer pulse](#7-expiry-with-a-one-shot-timer-pulse)
8. [Enforcing the deadline synchronously](#8-enforcing-the-deadline-synchronously)
9. [Suppressing commands without valid authority](#9-suppressing-commands-without-valid-authority)
10. [Cleaning up when a connection closes](#10-cleaning-up-when-a-connection-closes)
11. [Building and running on QNX 8.0 under QEMU](#11-building-and-running-on-qnx-80-under-qemu)
12. [Exercises](#12-exercises)
13. [Expected behaviour and checkable assertions](#13-expected-behaviour-and-checkable-assertions)
14. [Troubleshooting](#14-troubleshooting)
15. [Source references, limitations and further learning](#15-source-references-limitations-and-further-learning)

---

## 1. Why bounded authority?

Many systems separate *deciding* who may act from *acting*. A client asks for permission once, then sends commands under it. The hard part is not granting the permission. It is making sure the permission **ends**:

- **The holder crashes.** If authority is stored as "client 7 may act", a dead client keeps it until someone notices.
- **The holder hangs.** A process that stops renewing should lose authority on a deadline, without anyone else having to ask.
- **A command arrives late.** A command can be sent while permission is valid, wait in a queue and be handled after the deadline. Should it run?
- **Someone else presents the token.** If the permission is a number, can another client copy it? Can the same client change user and keep it?

A QNX resource manager is a good place to answer these questions, because the OS already gives it the right building blocks:

| Question | QNX building block |
|---|---|
| *Which connection is this?* | An **OCB** (open control block) per `open()`, which the server can extend with its own fields |
| *Who is on the other end?* | **`ConnectClientInfo()`**: credentials reported by the kernel, not by the client |
| *When does authority end, even if nobody asks?* | A **timer** that delivers a **pulse** into the server's own dispatch loop |
| *What happens when the holder goes away?* | The **`io_close_ocb`** callback, which runs when the last descriptor for an OCB is closed, including when the process dies |

### What you will be able to do

By the end you will be able to:

1. write a native QNX resource manager with a custom OCB and a versioned `devctl()` protocol;
2. bind authority to a server-assigned connection token and a kernel-reported uid, and explain why neither should come from the client;
3. end authority with a one-shot `CLOCK_MONOTONIC` timer pulse, **and** explain why that pulse alone is not enough;
4. refuse commands without valid authority, and make every refusal observable;
5. revoke authority when a connection closes, and predict when "closes" actually happens;
6. build an image with `mkqnximage`, boot it under QEMU and check the behaviour with assertions that anyone can rerun.

---

## 2. Prerequisites and setup

### What you need

| Need | Used for |
|---|---|
| C (pointers, structs, `fork()`, file descriptors) | Everything |
| A C11 compiler on any host (`cc`, `gcc` or `clang`) | The policy unit test (§2.3). No QNX needed |
| **QNX SDP 8.0**, under your own licence from QNX | `qcc` and `mkqnximage` (§11) |
| A Linux x86_64 host for the SDP (a native host, a VM or a container) | Running the SDP tools |
| `qemu-system-x86_64` | Booting the image |

**Nothing from the QNX SDP is included in this repository**, and this codelab does not show you how to obtain it other than through QNX. Do not commit SDP files, built binaries or images. The repository's `.gitignore` already excludes the usual outputs.

### 2.1 Set up the SDP environment

Install SDP 8.0 with the QNX Software Center, then load its environment in every shell you build from. The install path below is the default; adjust it if yours differs.

```sh
source ~/qnx800/qnxsdp-env.sh
qcc -V 2>&1 | head -3        # should list gcc_ntox86_64 among the targets
which mkqnximage             # should resolve inside the SDP host tools
```

> RelayQ's own scripts run the SDP inside a Docker container named `qnx-sdp8-builder` (see [`tools/rq_env.sh`](../../tools/rq_env.sh) and [`BUILDING.md`](../../BUILDING.md)). If you already use that setup, run the commands in §11 inside the container with `docker exec`, under `/home/qnxdev/relayq-build/`.

### 2.2 Get to know the files

```text
docs/codelab/
├── README.md                     this codelab
├── diagrams/                     SVG figures used below
└── examples/
    ├── leasegate/
    │   ├── lg_policy.h, lg_policy.c   pure C11 decision logic (no QNX headers)
    │   ├── test_policy.c              host unit test for the policy
    │   ├── lg_proto.h                 devctl protocol shared by server and client
    │   ├── lg_server.c                the resource manager
    │   └── lg_client.c                command-line client and self-test
    └── image/
        ├── system_files.custom        mkqnximage snippet: adds the binaries
        └── post_start.custom          mkqnximage snippet: runs the self-test at boot
```

Comments such as `/* Step 7 */` in the sources refer to the section of this codelab with the same number.

The split is deliberate and copies RelayQ's design. **All decisions live in `lg_policy.c`**, which has no QNX calls and can be unit-tested anywhere. `lg_server.c` only translates between QNX messages and policy calls. Keep that boundary in mind; most bugs in this kind of code happen when it gets blurred.

### 2.3 First check: the policy on your host

From the repository root:

```sh
cd docs/codelab/examples/leasegate
cc -std=c11 -Wall -Wextra -Werror -pedantic -o /tmp/test_policy test_policy.c lg_policy.c
/tmp/test_policy
```

Expected output:

```text
leasegate policy: 38 checks passed, 0 failed
```

If this fails, stop and fix it before going further: everything that follows assumes the policy is correct.

---

## 3. Resource-manager fundamentals

![Architecture of leasegate: clients open the path, each open gets an OCB, devctl messages and the timer pulse arrive at one dispatch loop, the handler asks the pure policy, and close_ocb revokes on last close.](diagrams/architecture.svg)

On QNX, a *resource manager* is an ordinary process that takes ownership of part of the pathname space. When a client calls `open("/dev/codelab/leasegate", O_RDWR)`, the process manager resolves the path to the server that registered it, and the C library sends that server a *connect* message. Every later call on the descriptor (`read()`, `devctl()`, `close()`) becomes an *I/O* message to the same server, delivered with QNX's synchronous message passing. The client blocks until the server replies.

The resource-manager library does the routine work. You fill in tables of handler functions, start from the POSIX defaults (`iofunc_func_init()`) and override only what you need. Here that is two I/O handlers:

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
io_funcs.devctl = lg_devctl;
io_funcs.close_ocb = lg_close_ocb;
```
<sub>[`lg_server.c` L333–L335](examples/leasegate/lg_server.c#L333-L335)</sub>

Then you attach the path and run a dispatch loop:

```c
if (resmgr_attach(dpp, &rattr, LG_PATH, _FTYPE_ANY, 0,
                  &connect_funcs, &io_funcs, &attr) == -1) { ... }
...
for (;;) {
    if ((ctp = dispatch_block(ctp)) == NULL) { ... }
    dispatch_handler(ctp);
}
```
<sub>[`lg_server.c` L353–L366](examples/leasegate/lg_server.c#L353-L366)</sub>

`dispatch_block()` waits for the next message or pulse; `dispatch_handler()` calls the matching handler. Because `lg_server` uses **one thread and one loop**, handlers never run concurrently. Every handler sees a consistent lease, without locks. Keep this in mind for §8 and Exercise 7.

### The devctl protocol

`leasegate` speaks through `devctl()`, the QNX equivalent of `ioctl()`. Each command code says which way data flows:

```c
#define DCMD_LG_STATUS   __DIOF (_DCMD_MISC, 0x41, lg_status_t)     /* from device    */
#define DCMD_LG_ACQUIRE  __DIOTF(_DCMD_MISC, 0x42, lg_lease_req_t)  /* to and from    */
#define DCMD_LG_RELEASE  __DIOTF(_DCMD_MISC, 0x43, lg_lease_req_t)
#define DCMD_LG_COMMAND  __DIOTF(_DCMD_MISC, 0x44, lg_cmd_req_t)
#define DCMD_LG_STALL    __DIOT (_DCMD_MISC, 0x45, lg_stall_req_t)  /* to device only */
```
<sub>[`lg_proto.h` L57–L61](examples/leasegate/lg_proto.h#L57-L61)</sub>

Every request structure is fixed-size and versioned, and its reserved fields must be zero. The handler first lets the library handle the standard codes, then checks the **framing** before it looks at the content:

```c
int st = iofunc_devctl_default(ctp, msg, &ocb->hdr);
if (st != _RESMGR_DEFAULT)
    return st;
...
if (msg->i.nbytes != want)
    return EINVAL;
if (inbound && (ctp->info.srcmsglen < 0 ||
                (size_t)ctp->info.srcmsglen != sizeof(msg->i) + want))
    return EINVAL;
if (inbound && !(ocb->hdr.ioflag & _IO_FLAG_WR))
    return EBADF;
```
<sub>[`lg_server.c` L221–L242](examples/leasegate/lg_server.c#L221-L242)</sub>

This gives two separate failure channels, which you will see throughout:

| Channel | Meaning | Example |
|---|---|---|
| `devctl()` **return value** (an errno) | The message was malformed; the server never considered it | `EINVAL` for a wrong size, `ENOSYS` for an unknown code |
| **`result`** field in the reply | The request was well-formed and the policy decided | `LG_E_NOT_HOLDER`, `LG_E_EXPIRED` |

Keeping them apart means a client can never mistake "my struct was wrong" for "I was refused", and the reverse.

The reply goes back in place, through the same buffer:

```c
memset(&msg->o, 0, sizeof msg->o);
msg->o.nbytes = (uint32_t)reply;
return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + reply);
```
<sub>[`lg_server.c` L282–L284](examples/leasegate/lg_server.c#L282-L284)</sub>

> **In RelayQ:** the gate's protocol is in [`include/relayq/rq_gate_proto.h`](../../include/relayq/rq_gate_proto.h#L55-L60) and its handler, with the same framing checks, in [`src/gate/rq_gate_svc.c` L226–L244](../../src/gate/rq_gate_svc.c#L226-L244).

---

## 4. Connection-scoped state in the OCB

The library creates one **OCB** for each successful `open()`. It holds per-open state such as the file offset and the open mode. To bind authority to a connection, you need a field of your own in it, so you extend the OCB:

```c
struct lg_ocb;
#define IOFUNC_OCB_T struct lg_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
...
struct lg_ocb {
    iofunc_ocb_t hdr;      /* must be first: the iofunc layer uses it       */
    uint64_t     conn_id;  /* one per open(); never reused by this process  */
};
```
<sub>[`lg_server.c` L31–L42](examples/leasegate/lg_server.c#L31-L42)</sub>

Two rules matter here:

1. **`IOFUNC_OCB_T` must be defined before `<sys/iofunc.h>`** is included. Otherwise the library's prototypes use the plain `iofunc_ocb_t`, and your handlers either fail to compile or silently get the wrong type.
2. **`hdr` must be the first member**, so that the library can treat a pointer to your OCB as a pointer to its own.

Then you take over allocation, so that every new OCB gets a fresh token:

```c
static IOFUNC_OCB_T *lg_ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    (void)ctp; (void)attr;
    struct lg_ocb *o = calloc(1, sizeof *o);
    if (o)
        o->conn_id = ++g_last_conn;
    return o;
}
```
<sub>[`lg_server.c` L60–L67](examples/leasegate/lg_server.c#L60-L67)</sub>

The library finds this function through the mount structure:

```c
static iofunc_funcs_t ocb_funcs = {
    .nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = lg_ocb_calloc, .ocb_free = lg_ocb_free
};
...
mount.funcs = &ocb_funcs;
iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
attr.mount = &mount;
```
<sub>[`lg_server.c` L327–L338](examples/leasegate/lg_server.c#L327-L338)</sub>

### Why a counter, not a pid or a channel id?

Process ids and server connection ids (`scoid`) are reused after their owners go away. A counter that only increases, held in the server, cannot be reused while the server runs. That is the property authority needs: a lease bound to connection 4 can never pass to a later, unrelated connection that happens to receive the same pid or `scoid`.

### What exactly is "a connection"?

The OCB represents an **open**, not a process. A descriptor made with `dup()`, or inherited by a child across `fork()`, refers to the same OCB. Both therefore carry the same `conn_id` and the same authority. Exercise 5 lets you see this for yourself, and asks whether it is what you want.

> **In RelayQ:** [`struct gate_ocb`](../../src/gate/rq_gate_svc.c#L46-L49) and [`gate_ocb_calloc()`](../../src/gate/rq_gate_svc.c#L348-L354) use the same pattern.

---

## 5. Client identity from the kernel

The second half of "who is asking" is the user. The rule is simple: **no identity ever comes from the request payload.** None of the structures in `lg_proto.h` has a uid field. The server asks the kernel instead:

```c
static int who_of(resmgr_context_t *ctp, const struct lg_ocb *ocb, lg_who_t *who)
{
    struct _client_info ci;
    if (ConnectClientInfo(ctp->info.scoid, &ci, 0) == -1)
        return errno ? errno : EACCES;           /* unknown caller: refuse */
    who->conn = ocb->conn_id;
    who->uid = (uint32_t)ci.cred.euid;
    return EOK;
}
```
<sub>[`lg_server.c` L75–L83](examples/leasegate/lg_server.c#L75-L83)</sub>

`ctp->info.scoid` identifies the sender's connection for the message being handled. `ConnectClientInfo()` fills in that client's credentials; `cred.euid` is its effective uid **at the time of this request**.

Three design decisions follow from this:

- **Identity is resolved on every request**, not cached in the OCB at open time. A client that calls `setuid()` after acquiring a lease shows up with its new uid on its next request.
- **Authority is bound to the pair `{conn, uid}`** captured at grant time. A request matches only if both are equal. Check T7 shows that the holder loses authority on its own connection when it changes uid.
- **Failure to identify is a refusal.** If `ConnectClientInfo()` fails, the request is rejected with an errno. It does not run as "unknown".

> **In RelayQ:** [`conn_of()`](../../src/gate/rq_gate_svc.c#L77-L84) does the same, but on failure it uses the principal `UINT32_MAX`, which no grant list contains, so the request is refused by the policy instead. The pure core never takes the principal from the client: [`src/core/rq_gate.c` L80](../../src/core/rq_gate.c#L80).

---

## 6. Granting bounded authority

![Lease lifecycle: ACQUIRE moves from NO LEASE to HELD; RELEASE, the timer pulse, an inline expiry check and close_ocb all lead back. Only a command from the holder before the deadline is applied.](diagrams/lease-lifecycle.svg)

A grant is bounded in four ways: by **who** may receive it, by **how long** it lasts, by **how many** exist at once and by **which connection** holds it.

```c
int lg_grant(lg_lease_t *l, lg_who_t who, uint32_t term_ms, uint64_t now_ns,
             uint64_t *lease_id_out)
{
    if (l->held && now_ns < l->deadline_ns)
        return LG_E_BUSY;
    if (term_ms < LG_TERM_MIN_MS || term_ms > LG_TERM_MAX_MS)
        return LG_E_BAD_TERM;
    uint64_t term_ns = (uint64_t)term_ms * LG_NS_PER_MS;
    if (now_ns > UINT64_MAX - term_ns || l->last_id == UINT64_MAX)
        return LG_E_EXHAUSTED;                 /* fail closed, never wrap */
    l->last_id++;
    l->held = true;
    l->lease_id = l->last_id;
    l->holder = who;
    l->deadline_ns = now_ns + term_ns;
    ...
```
<sub>[`lg_policy.c` L39–L57](examples/leasegate/lg_policy.c#L39-L57)</sub>

The server adds the remaining bound, the grant list, before it calls the policy:

```c
if (res == LG_OK && !uid_allowed(who.uid))
    res = LG_E_NOT_ALLOWED;
```
<sub>[`lg_server.c` L136–L137](examples/leasegate/lg_server.c#L136-L137)</sub>

Points worth noticing:

- **The deadline is absolute and monotonic.** `deadline_ns` comes from `CLOCK_MONOTONIC`, which never jumps when someone sets the wall-clock time. A lease cannot be stretched or cut short by a `date` command.
- **Lease ids are never reused** while the server runs. A client holding a stale id gets `WRONG_LEASE` or `NO_LEASE`, never someone else's authority.
- **The lease id is not a secret.** Check T4 shows that another connection presenting the correct id still gets `NOT_HOLDER`. The id says *which* grant a command refers to; the connection and uid say *who* may use it.
- **Arithmetic overflow refuses.** It never wraps a deadline into the past or an id back to 1.

> **In RelayQ:** [`rq_lease_acquire()`](../../src/core/rq_lease.c#L40-L59) also puts the server's epoch in the high 32 bits of each lease id, so ids issued before a restart are rejected as `FENCED` after it ([`src/core/rq_gate.c` L104–L108](../../src/core/rq_gate.c#L104-L108)). Exercise 6 asks you to add this.

---

## 7. Expiry with a one-shot timer pulse

A lease must end at its deadline **even if no client ever sends another message**. Otherwise a crashed or hung holder keeps it forever, and a status query reports a lease that should not exist. A timer does this, and on QNX it can deliver a **pulse**, a small non-blocking message, straight into the server's own dispatch loop. The expiry then runs on the same thread as every other handler, so it needs no locking.

The setup happens once, **before** the path is attached, so the server never serves a request without expiry in place:

```c
int pcode = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_expiry_pulse, NULL);
int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
...
struct sigevent ev;
SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, pcode, 0);
if (timer_create(CLOCK_MONOTONIC, &ev, &g_timer) == -1) { ... }
```
<sub>[`lg_server.c` L342–L347](examples/leasegate/lg_server.c#L342-L347)</sub>

| Call | What it does |
|---|---|
| `pulse_attach(..., MSG_FLAG_ALLOC_PULSE, ...)` | Allocates an unused pulse code and routes pulses with that code to `on_expiry_pulse()` |
| `message_connect(dpp, MSG_FLAG_SIDE_CHANNEL)` | Opens a connection from the server to its own channel; a side channel so it is never confused with a file descriptor |
| `SIGEV_PULSE_INIT(...)` | Describes the event: "send pulse `pcode` on `coid`" |
| `timer_create(CLOCK_MONOTONIC, ...)` | Creates a timer on the same clock the policy uses |

Arming uses the lease's own deadline as an **absolute** time, so the timer and the policy compare against the very same number:

```c
static void arm_expiry_timer(void)
{
    struct itimerspec its;
    memset(&its, 0, sizeof its);                 /* all zero = disarm */
    if (g_lease.held) {
        its.it_value.tv_sec = (time_t)(g_lease.deadline_ns / 1000000000ull);
        its.it_value.tv_nsec = (long)(g_lease.deadline_ns % 1000000000ull);
    }
    if (timer_settime(g_timer, TIMER_ABSTIME, &its, NULL) == -1) ...
}
```
<sub>[`lg_server.c` L94–L106](examples/leasegate/lg_server.c#L94-L106)</sub>

It is *one-shot*: `it_interval` stays zero. The server re-arms it on every grant and disarms it on every release or revocation. The pulse handler re-checks the deadline instead of trusting the pulse:

```c
static int on_expiry_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    ...
    if (lg_expire_due(&g_lease, now_ns())) {
        g_stats.expiries_by_pulse++;
        printf("leasegate: EXPIRED lease=%" PRIu64 " via=pulse\n", id);
    } else if (g_lease.held) {
        arm_expiry_timer();     /* stale pulse from an earlier arming: re-arm */
    }
    return 0;
}
```
<sub>[`lg_server.c` L108–L119](examples/leasegate/lg_server.c#L108-L119)</sub>

Why re-check? A pulse can already be queued when the timer is re-armed, for example when one lease is released and a new one granted just as the old deadline passes. Such a *stale* pulse must not end the new lease. Since the pulse carries no lease id, the deadline comparison decides.

> **In RelayQ:** the same pattern, with a relative timer: [`arm_timer()`](../../src/gate/rq_gate_svc.c#L92-L103), [`expiry_pulse()`](../../src/gate/rq_gate_svc.c#L119-L132) and setup at [L549–L554](../../src/gate/rq_gate_svc.c#L549-L554). RelayQ refuses to serve if the timer cannot be created ([L568](../../src/gate/rq_gate_svc.c#L568)).

---

## 8. Enforcing the deadline synchronously

The pulse is the *clean-up* mechanism. It is **not** the authority check. Here is why.

![Timeline: a command is sent at about 50 ms while the lease is valid, waits behind an 800 ms stall, and is handled after the 300 ms deadline. With the synchronous check it is refused whichever message is received first; with the pulse only, it is applied if received before the pulse.](diagrams/deadline-race.svg)

`lg_server` handles one message at a time. If a handler is busy, everything else waits in the receive queue: client requests **and** the timer pulse. When the loop resumes, the server might receive a command that was *sent* while the lease was valid but is being *handled* after the deadline, before the pulse has been processed. If the only thing that ends a lease is the pulse, the server still believes the lease is held and applies the command.

The fix is one line: read the clock when the request is **handled** and compare it with the deadline, every time.

```c
static void do_command(lg_who_t who, lg_cmd_req_t *c)
{
    uint64_t now = now_ns();                     /* read when HANDLED, not when sent */
    ...
        res = lg_authorize(&g_lease, who, c->lease_id, now);
```
<sub>[`lg_server.c` L173–L187](examples/leasegate/lg_server.c#L173-L187)</sub>

```c
int lg_authorize(const lg_lease_t *l, lg_who_t who, uint64_t lease_id,
                 uint64_t now_ns)
{
    if (!l->held)
        return LG_E_NO_LEASE;
    if (l->lease_id != lease_id)
        return LG_E_WRONG_LEASE;
    if (!same_who(l->holder, who))
        return LG_E_NOT_HOLDER;
    if (now_ns >= l->deadline_ns)              /* the deadline itself is too late */
        return LG_E_EXPIRED;
    return LG_OK;
}
```
<sub>[`lg_policy.c` L59–L71](examples/leasegate/lg_policy.c#L59-L71)</sub>

Now correctness does not depend on how quickly the pulse is delivered or in which order queued messages are received. The pulse only keeps the bookkeeping tidy when nobody is asking.

`lg_server --debug-stall` lets you create this situation on purpose. `DCMD_LG_STALL` blocks the dispatch loop for up to 5 s. Check T8 uses it: a child stalls the loop for 800 ms, the holder of a 300 ms lease sends a command about 50 ms later, and the command is handled after the deadline. The check passes only if the command is refused and the counter does not move. In Exercise 4 you remove the synchronous check and watch T8 fail.

Two related rules in the same spirit:

- `do_status()` reports `held` as `held && now < deadline`, so a status query never shows a lease that has expired but not yet been retired ([`lg_server.c` L208–L216](examples/leasegate/lg_server.c#L208-L216)).
- `do_acquire()` retires an overdue lease before it grants a new one, so a late pulse never blocks a legitimate grant ([`lg_server.c` L138–L143](examples/leasegate/lg_server.c#L138-L143)).

> **In RelayQ:** `do_command()` reads the time at handling ([`rq_gate_svc.c` L156](../../src/gate/rq_gate_svc.c#L156)) and the decision core calls [`rq_lease_authorize()`](../../src/core/rq_lease.c#L99-L111), which checks the deadline inline ([`rq_gate.c` L116–L120](../../src/core/rq_gate.c#L116-L120)).

---

## 9. Suppressing commands without valid authority

A command that fails any check is **suppressed**: it has no effect, the client is told exactly why, and the server records it.

The checks run in a fixed order, and the first failure decides the result:

| Order | Check | Result if it fails |
|---|---|---|
| 0 | Framing: size, direction, write access | errno: `EINVAL`, `ENOSYS`, `EBADF` |
| 1 | Version is 1, reserved and output fields are zero | `BAD_REQUEST` |
| 2 | A lease is held | `NO_LEASE` |
| 3 | The claimed lease id is the current one | `WRONG_LEASE` |
| 4 | Same connection **and** same uid as at grant | `NOT_HOLDER` |
| 5 | Handled before the deadline | `EXPIRED` |
| — | All passed | `OK`: the counter increments |

The action happens only on the success path, after every check, and in one step:

```c
if (res == LG_OK) {
    g_stats.applied++;                       /* the abstract protected action */
    ...
} else {
    g_stats.suppressed++;
    printf("leasegate: SUPPRESSED claimed_lease=%" PRIu64 " conn=%" PRIu64 " uid=%" PRIu32 " result=%s\n", ...);
}
```
<sub>[`lg_server.c` L195–L203](examples/leasegate/lg_server.c#L195-L203)</sub>

Design rules worth adopting:

- **One way in.** The action sits in a single branch, reached only when the policy returned `OK`. Any other result, including result codes you add later, lands in the suppression branch. Nothing is applied "because nothing objected".
- **Never act partially.** The decision is complete before anything changes.
- **Make refusals observable.** A suppressed command increments `suppressed`, writes a log line and returns a specific reason. You can then count and reconcile the outcomes (see §13).
- **The reply never contains authority.** It reports the outcome and a counter. It never returns a lease id to a non-holder.

> **In RelayQ:** every command, accepted or rejected, produces an `OUTCOME` journal record ([`rq_gate_svc.c` L204–L215](../../src/gate/rq_gate_svc.c#L204-L215)), and the core adds deduplication, ordering and freshness checks around the lease check ([`rq_gate_decide()`](../../src/core/rq_gate.c#L76)).

---

## 10. Cleaning up when a connection closes

When a holder crashes, nobody sends `RELEASE`. The kernel does close the crashed process's connections, though, and the library calls `io_close_ocb` when the **last** descriptor referring to an OCB is gone. That is where connection-bound authority ends:

```c
static int lg_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    uint64_t id = g_lease.lease_id;
    if (g_lease.held && g_lease.holder.conn == ocb->conn_id) {
        if (lg_expire_due(&g_lease, now_ns())) {
            g_stats.expiries_inline++;
            ...
        } else if (lg_drop_connection(&g_lease, ocb->conn_id)) {
            g_stats.revocations_on_close++;
            printf("leasegate: REVOKED lease=%" PRIu64 " conn=%" PRIu64 " via=close\n", id, ocb->conn_id);
        }
        arm_expiry_timer();
    }
    return iofunc_close_ocb_default(ctp, reserved, &ocb->hdr);
}
```
<sub>[`lg_server.c` L288–L302](examples/leasegate/lg_server.c#L288-L302)</sub>

Details that matter:

- **Always finish with `iofunc_close_ocb_default()`.** It releases the library's state and, through your `ocb_free`, the OCB itself. Returning early leaks the OCB.
- **Disarm the timer**: `arm_expiry_timer()` with no lease held zeroes it.
- **Distinguish "revoked" from "expired".** If the deadline had already passed, the lease *expired*; the close only noticed it. Counting the two separately keeps the statistics honest.
- **"Last close" means last.** If the holder `dup()`ed the descriptor or forked a child that inherited it, the lease survives until every copy is closed. See Exercise 5.

Check T6 shows the behaviour: a child acquires a 10 s lease and is killed with `SIGKILL`. The lease is revoked straight away, long before its deadline, and another connection can then acquire one.

> **In RelayQ:** [`gate_close_ocb()`](../../src/gate/rq_gate_svc.c#L329-L346), tested by `t_disconnect()` in [`src/ctl/rq_ctl.c` L327–L361](../../src/ctl/rq_ctl.c#L327-L361).

---

## 11. Building and running on QNX 8.0 under QEMU

All commands assume an SDP 8.0 environment loaded as in §2.1, and that you start in the repository root. Replace `$WORK` with any empty directory of yours.

### 11.1 Cross-compile

```sh
export WORK=$HOME/leasegate-work          # any empty directory
mkdir -p "$WORK/out"
cd docs/codelab/examples/leasegate

CW="-std=gnu11 -Wall -Wextra -Werror -O2"
qcc -Vgcc_ntox86_64 $CW -o "$WORK/out/lg_server" lg_server.c lg_policy.c
qcc -Vgcc_ntox86_64 $CW -o "$WORK/out/lg_client" lg_client.c lg_policy.c

# Exercise 4 only: the deliberately weakened server
qcc -Vgcc_ntox86_64 $CW -DLG_EXPERIMENT_PULSE_ONLY \
    -o "$WORK/out/lg_server_pulse_only" lg_server.c lg_policy.c
```

The policy itself is strict C11 and should also compile with `qcc -Vgcc_ntox86_64 -std=c11 -pedantic -Wall -Wextra -Werror -c lg_policy.c`. Use `-Vgcc_ntoaarch64le` instead for an AArch64 target; this codelab was only tried on x86_64.

### 11.2 Build a QEMU image

`mkqnximage` builds a bootable QEMU image and accepts *snippets* that add files and boot-time commands. The two snippets in [`examples/image/`](examples/image/) add the binaries and run the self-test at the end of boot:

```sh
mkdir -p "$WORK/vm/local/snippets"
cp ../image/post_start.custom "$WORK/vm/local/snippets/"
sed "s#@LG_OUT@#$WORK/out#g" ../image/system_files.custom \
    > "$WORK/vm/local/snippets/system_files.custom"
grep -q '@LG_OUT@' "$WORK/vm/local/snippets/system_files.custom" && echo "placeholder not replaced"

cd "$WORK/vm"
mkqnximage --type=qemu --arch=x86_64 --hostname=leasegate --ssh-ident=none --noprompt --force
ls -l output/ifs.bin output/disk-qemu.vmdk output/disk-qemu
```

`post_start.custom` contains:

```sh
/system/bin/lg_server --debug-stall &
LG_PID=$!
waitfor /dev/codelab/leasegate 5
/system/bin/lg_client selftest --with-stall
echo "LG_SELFTEST_RC=$?"
/system/bin/lg_client hold 300 600
/system/bin/lg_client status
kill $LG_PID
```

If you change a snippet or rebuild a binary later, add `--clean`. Without it `mkqnximage` may report `Nothing to do` and keep the old image.

### 11.3 Boot under QEMU

The image needs all three output files. Run QEMU from a directory that contains them (copy them out of the container first if you built inside one). With networking off and the serial console written to a file:

```sh
cd "$WORK/vm/output"
qemu-system-x86_64 -display none -monitor none -no-reboot \
  -serial file:leasegate-serial.txt -m 1G -smp 2 -cpu max -nic none \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -drive file=disk-qemu.vmdk,if=ide,id=drv0 -kernel ifs.bin &
QPID=$!
until grep -aq LG_DONE leasegate-serial.txt 2>/dev/null; do sleep 2; done
kill $QPID
grep -a 'CHECK\|SELFTEST\|LG_SELFTEST_RC' leasegate-serial.txt
```

Add a timeout to the `until` loop if you script this; RelayQ's [`tools/run_qemu.sh`](../../tools/run_qemu.sh) shows one way. To watch the console live instead, replace `-serial file:...` with `-serial mon:stdio` and leave out `-display none -monitor none`. Type `Ctrl-a x` to quit QEMU. On a Linux host, `mkqnximage --run` can also start the VM for you (see `mkqnximage --help`).

### 11.4 Working interactively

The self-test is all you need for the assertions. To experiment by hand (for example for Exercises 1 and 2), boot with `-serial mon:stdio`, get a shell on the console and run:

```sh
lg_server --debug-stall &
lg_client status
lg_client hold 300 600
lg_client selftest --with-stall
```

How you log in depends on your `mkqnximage` options (`--users`, `--ssh-ident`); see `mkqnximage --help`. This codelab only tested the automatic `post_start` route.

---

## 12. Exercises

The exercises get progressively harder. Each one ends with something you can check.

### Exercise 1 — Watch a lease run out (warm-up)

Run `lg_client hold 300 600`. It acquires a 300 ms lease, then sends a command every 100 ms for 600 ms.

1. **Predict first:** after roughly how many commands does the result change, and to which code, `EXPIRED` or `NO_LEASE`?
2. Run it, and compare each `+N ms` line with the server's `leasegate:` log lines around it.
3. Run `lg_client hold 5 100` and `lg_client hold 20000 100`.

**Check:** with an idle server, the pulse retires the lease near 300 ms, so later commands report `NO_LEASE` (not `EXPIRED`), and `lg_client status` shows `expiries_by_pulse` increased by 1. The terms 5 and 20000 are refused with `BAD_TERM`, because the limits are 10–10000 ms (`LG_TERM_MIN_MS`, `LG_TERM_MAX_MS` in [`lg_policy.h`](examples/leasegate/lg_policy.h)).

### Exercise 2 — Break the framing

Add a subcommand to `lg_client` that sends malformed requests and prints the `devctl()` return value and `result`:

- a `DCMD_LG_COMMAND` with `version = 2`;
- a `DCMD_LG_COMMAND` with `rsv1 = 1`;
- a `DCMD_LG_ACQUIRE` sent with `sizeof(lg_lease_req_t) - 4` bytes;
- a `DCMD_LG_COMMAND` on a descriptor opened with `O_RDONLY`;
- an unknown code, for example `__DIOTF(_DCMD_MISC, 0x4f, lg_cmd_req_t)`.

**Check:** the first two return `EOK` with `result = BAD_REQUEST`. The other three return the errnos `EINVAL`, `EBADF` and `ENOSYS` respectively, and leave `result` untouched. `applied` never changes. Explain which of the two channels from §3 each case uses, and why.

### Exercise 3 — Implement RENEW

Holders of long-running work need to extend a lease without giving it up. Add `DCMD_LG_RENEW` (code `0x46` is reserved for it in [`lg_proto.h`](examples/leasegate/lg_proto.h#L62)).

1. In `lg_policy.c`, add `int lg_renew(lg_lease_t *l, lg_who_t who, uint64_t lease_id, uint32_t term_ms, uint64_t now_ns);`. Decide the rules yourself, then compare with these:
   - only the holder (`{conn, uid}`) may renew;
   - a lease at or past its deadline is **not** revived: retire it and return `EXPIRED`;
   - the new deadline is `now + term`, with the same term limits and overflow rule as `lg_grant()`;
   - the lease id does not change.
2. Add at least eight cases to `test_policy.c`, including renewing at exactly `deadline - 1` and exactly `deadline`.
3. Wire it into `lg_devctl()` and re-arm the timer after a successful renew.
4. Add a check T9 to `lg_client`: renew a 300 ms lease every 100 ms for 1 s, then stop.

**Check:** T9 commands succeed throughout the renewal period. After renewal stops, the lease expires by pulse within one term. A renew from another connection returns `NOT_HOLDER`, and a renew after expiry returns `EXPIRED` or `NO_LEASE`, never `OK`. Compare your result with RelayQ's [`rq_lease_renew()`](../../src/core/rq_lease.c#L61-L78).

### Exercise 4 — Remove the synchronous check

Build `lg_server_pulse_only` (§11.1), add it to the image with a third line in `system_files.custom`, and run the self-test against it instead of `lg_server`.

1. **Predict first:** which checks will fail, and why?
2. Run it, and record T8's result code and the `applied` counter before and after.
3. Read [`lg_server.c` L180–L187](examples/leasegate/lg_server.c#L180-L187) and explain the failure in terms of the receive queue.

**Check:** T1–T7 still pass; only T8 is sensitive. If the command is received before the pulse, T8 fails with `OK` and `applied` increases. That is a command applied after its deadline. If the pulse happens to come first, T8 passes, but only by luck. Either way, the pulse alone does not give you a guarantee. Restore the default build afterwards.

### Exercise 5 — What does "connection" mean?

Write a small client that:

1. opens the device and acquires a 5 s lease;
2. `dup()`s the descriptor, sends a command on the copy, then closes the copy;
3. forks a child that sends a command on the **inherited** descriptor and exits;
4. checks `status` after each step, then closes the original descriptor and checks `status` from a second descriptor.

**Predict first** which commands succeed and when `revocations_on_close` increases.

**Expected:** both the `dup()`ed and the inherited descriptor share the holder's OCB, so their commands succeed, and the lease survives both closes. It is revoked only when the original, the last reference, is closed.

Then discuss: is this what you want? What would change if you also bound the lease to the client's pid (available as `ci.pid` from `ConnectClientInfo()`)? What would that break? Does `O_CLOEXEC` help against `fork()`?

### Exercise 6 — Survive a server restart (advanced)

Kill `lg_server` while a client holds a lease, start a new `lg_server` and observe:

1. What does the old client's next `devctl()` on its old descriptor return?
2. The new server starts issuing lease ids from 1 again. Construct a case where a client that opens a **new** descriptor could present an id from before the restart and be confused with a current lease.
3. Fix it the RelayQ way: give the server an *epoch* that increases on every start (for example, persisted in `/dev/shmem`), put it in the top 32 bits of every lease id, and reject any id with an older epoch with a new result `FENCED`.

**Check:** add host tests for the fence. Then compare with RelayQ: [`rq_lease_acquire()`](../../src/core/rq_lease.c#L54) and the fence in [`rq_gate_decide()`](../../src/core/rq_gate.c#L104-L108). Note that `/dev/shmem` is RAM-backed: it survives a process restart, not a guest reboot.

### Exercise 7 — Use a thread pool (advanced)

Convert `lg_server` to a resource-manager thread pool (`thread_pool_create()` with `resmgr_context_alloc`/`resmgr_block`/`resmgr_handler`, or the `dispatch_*` equivalents).

1. List every piece of shared state (`g_lease`, `g_stats`, `g_last_conn`, the timer) and the handlers that touch it.
2. Protect it with one mutex held across each *decision and its effect*. Locking each field separately is not enough: explain why using `do_command()`.
3. Rerun T1–T8 many times in a loop.

**Check:** all checks pass on every run, and you can say why T8 still holds with several threads. Hint: the time is read inside the critical section. Optional: read about `iofunc_attr_lock()` and decide whether it helps here.

---

## 13. Expected behaviour and checkable assertions

### 13.1 The self-test

`lg_client selftest --with-stall`, run as root against a freshly started `lg_server --debug-stall`, prints one `CHECK` line per assertion and exits with status 0 only if none failed. Every assertion compares specific result codes and counter changes; none depends on log text.

| Check | Scenario | Expected |
|---|---|---|
| T1 `GRANT_AUTHORIZES` | Acquire 2 s, command, release | `OK`, `OK` (`applied` +1), `OK` |
| T2 `NO_LEASE_SUPPRESSED` | Command with a released id, and with id 0 | `NO_LEASE` twice; `applied` unchanged; `suppressed` +2 |
| T3 `GUESSED_ID_REJECTED` | Command with `id + 1` | `WRONG_LEASE` |
| T4 `OTHER_CONNECTION` | Second `open()` by the same process and uid uses the holder's id | command `NOT_HOLDER`, acquire `BUSY`, release `NOT_HOLDER`; the holder's own command still `OK` |
| T5 `EXPIRY_BY_PULSE` | 300 ms lease, then 700 ms with no requests | `held = 0`, `expiries_by_pulse` +1, next command `NO_LEASE` |
| T6 `CLOSE_REVOKES` | Child holds a 10 s lease and is killed with `SIGKILL` | Acquire while alive `BUSY`; then `revocations_on_close` +1, `held = 0`, acquire `OK`; the dead holder's id gives `WRONG_LEASE` |
| T7 `PRINCIPAL_BOUND` | As uid 0: acquire, command, `setuid(1001)`, command; new `open()` as 1001 acquires | `OK`, `OK`, `NOT_HOLDER`, `NOT_ALLOWED` |
| T8 `DEADLINE_AT_HANDLING` | 300 ms lease; command sent at under 300 ms but held behind an 800 ms stall | Reply at 300 ms or later with `EXPIRED` or `NO_LEASE`; `applied` unchanged |

T7 is reported as `SKIP` (not `PASS`) when the client is not root, and T8 as `SKIP` without `--with-stall`. The summary line is:

```text
LEASEGATE SELFTEST: 8 passed, 0 failed, 0 skipped
```

The `CHECK` lines carry the values behind each verdict, such as `command sent at +NN ms, replied at +NNN ms`. Exact times vary from run to run and between hosts; only the conditions in the table are asserted.

### 13.2 Invariants you can check independently

You don't have to trust the self-test's verdicts. The server writes one log line per decision, so you can check these against the serial log and the final `lg_client status` line, using nothing but `grep -c`:

| Invariant | How to check |
|---|---|
| `applied` = number of `APPLIED` lines | `grep -c 'leasegate: APPLIED'` |
| `suppressed` = number of `SUPPRESSED` lines | `grep -c 'leasegate: SUPPRESSED'` |
| `grants` = number of `GRANTED` lines | `grep -c 'leasegate: GRANTED'` |
| `expiries_by_pulse` = number of `EXPIRED ... via=pulse` lines | `grep -c 'via=pulse'` |
| `revocations_on_close` = number of `REVOKED` lines | `grep -c 'leasegate: REVOKED'` |
| Every lease ends exactly once | For each `GRANTED lease=N` there is at most one `RELEASED`, `EXPIRED` or `REVOKED` line for `lease=N` |
| No action without authority | No `APPLIED lease=N` line appears after the line that ended lease `N` |

Counters are per server process, so compare a log with the `status` line from the same server run.

### 13.3 Verification status

This table separates what the authors checked on the host from what the codelab only describes as expected.

| Item | Status |
|---|---|
| `test_policy` on macOS (Apple clang 17) and on Linux (gcc 11.4), with `-Werror -pedantic`, AddressSanitizer and UBSan | **Tested on the host:** 38 checks passed, 0 failed, on both |
| `lg_server`, `lg_client` and `lg_server_pulse_only` cross-compiled with `qcc -Vgcc_ntox86_64 -std=gnu11 -Wall -Wextra -Werror -O2`; `lg_policy.c` with `-std=c11 -pedantic` | **Built on the host:** all compiled without warnings |
| Self-test T1–T8, Exercises 1–7, the QEMU image and boot steps (§11), interactive use (§11.4), AArch64 | **Expected behaviour.** Derived from the code and from QNX's documented behaviour. Run the assertions in §13.1 and the checks in §13.2 to confirm it on your own setup |

This codelab publishes no target execution results, serial captures or timing observations. Nothing here is a timing measurement or a real-time claim.

---

## 14. Troubleshooting

| Symptom | Likely cause | What to do |
|---|---|---|
| `qcc: command not found` or no `gcc_ntox86_64` target | SDP environment not loaded in this shell | `source ~/qnx800/qnxsdp-env.sh` (or your install path) |
| Compile errors in `lg_devctl()`/`lg_close_ocb()` about `iofunc_ocb_t`, or `ocb->conn_id` not found | `IOFUNC_OCB_T` defined after `<sys/iofunc.h>` was included, maybe indirectly | Define it before **any** header that includes `<sys/iofunc.h>` (§4) |
| `conflicting types for ...` when you add code | A helper in the client has the same name as a policy function | The client uses `cl_*` names for this reason; keep the namespaces apart |
| `resmgr_attach: Operation not permitted` | Not root, or a security policy without the path-space ability | Run `lg_server` as root in this codelab's image (`id` is printed at boot) |
| `lg_client: open /dev/codelab/leasegate: No such file or directory` | Server not running yet, or it exited | Use `waitfor /dev/codelab/leasegate 5`; check the server's output |
| `devctl` returns `EINVAL` | Size mismatch: client and server built from different `lg_proto.h` versions | Rebuild both from the same sources |
| `devctl` returns `ENOSYS` | Unknown command code, or the wrong `__DIO*` direction macro | Compare with `lg_proto.h`; `__DIOTF` for request and reply, `__DIOF` for reply only |
| `devctl` returns `EBADF` for ACQUIRE/COMMAND | Descriptor opened `O_RDONLY` | Open with `O_RDWR` |
| `devctl` returns `EPERM` for STALL; T8 fails with `stall_rc=1` | Server started without `--debug-stall` | Restart with `--debug-stall`, or run `selftest` without `--with-stall` |
| `lg_client: server busy or unreachable` | A lease is still held from an earlier run | Start a fresh server, or wait for the lease to expire |
| T7 shows `SKIP` | Client not running as root | Expected; run as root to exercise `setuid()` |
| T5 or T8 fails on timing (`sent` ≥ 300 or `held=1`) | The host is heavily loaded, and emulation stretched the 50 ms or 700 ms sleeps | Rerun on an idle host. The check conditions are functional, not performance limits; don't loosen the security conditions to make them pass |
| Lease not revoked when the holder closes its descriptor | Another descriptor still refers to the same OCB (`dup()`, or a forked child) | Expected (§10, Exercise 5); close every copy |
| `mkqnximage` prints `Nothing to do` after you changed a snippet or binary | It did not detect the change | Rerun with `--clean` |
| The image boots but nothing from `leasegate` appears | `@LG_OUT@` not replaced, or wrong paths in `system_files.custom` | Check the `grep -q '@LG_OUT@'` step in §11.2 and the `ls -l` of your binaries |
| The serial file stays empty | Wrong `-kernel`/`-drive` paths, or one of the three image files is missing | Run QEMU from `output/`, which must contain `ifs.bin`, `disk-qemu.vmdk` and `disk-qemu` |

---

## 15. Source references, limitations and further learning

### 15.1 Concept map

| Concept | Codelab example | RelayQ |
|---|---|---|
| devctl protocol | [`lg_proto.h` L18–L62](examples/leasegate/lg_proto.h#L18-L62) | [`rq_gate_proto.h` L19–L60](../../include/relayq/rq_gate_proto.h#L19-L60) |
| Framing checks | [`lg_server.c` L219–L242](examples/leasegate/lg_server.c#L219-L242) | [`rq_gate_svc.c` L226–L244](../../src/gate/rq_gate_svc.c#L226-L244) |
| Custom OCB and allocator | [`lg_server.c` L31–L72](examples/leasegate/lg_server.c#L31-L72) | [`rq_gate_svc.c` L37–L49](../../src/gate/rq_gate_svc.c#L37-L49), [L348–L354](../../src/gate/rq_gate_svc.c#L348-L354) |
| Kernel-reported identity | [`lg_server.c` L75–L83](examples/leasegate/lg_server.c#L75-L83) | [`rq_gate_svc.c` L77–L84](../../src/gate/rq_gate_svc.c#L77-L84) |
| Grant | [`lg_policy.c` L39–L57](examples/leasegate/lg_policy.c#L39-L57), [`lg_server.c` L132–L157](examples/leasegate/lg_server.c#L132-L157) | [`rq_lease.c` L40–L59](../../src/core/rq_lease.c#L40-L59) |
| One-shot timer pulse | [`lg_server.c` L94–L119](examples/leasegate/lg_server.c#L94-L119), [L340–L347](examples/leasegate/lg_server.c#L340-L347) | [`rq_gate_svc.c` L92–L132](../../src/gate/rq_gate_svc.c#L92-L132), [L549–L554](../../src/gate/rq_gate_svc.c#L549-L554) |
| Synchronous deadline check | [`lg_policy.c` L59–L71](examples/leasegate/lg_policy.c#L59-L71), [`lg_server.c` L173–L206](examples/leasegate/lg_server.c#L173-L206) | [`rq_lease.c` L99–L111](../../src/core/rq_lease.c#L99-L111), [`rq_gate.c` L116–L120](../../src/core/rq_gate.c#L116-L120) |
| Close cleanup | [`lg_server.c` L288–L302](examples/leasegate/lg_server.c#L288-L302) | [`rq_gate_svc.c` L329–L346](../../src/gate/rq_gate_svc.c#L329-L346) |
| On-target assertions | [`lg_client.c` T1–T8](examples/leasegate/lg_client.c#L127) | [`rq_ctl.c` `t_identity`, `t_expiry`, `t_disconnect`](../../src/ctl/rq_ctl.c#L226-L361) |

For the wider picture of how RelayQ uses QNX, including named channels, a write-ahead log and restart recovery, see [`docs/NATIVE_QNX_INTEGRATION.md`](../NATIVE_QNX_INTEGRATION.md).

### 15.2 Limitations of `leasegate`

`leasegate` is deliberately small. Know what it does **not** do:

- **One lease at a time** for the whole server. Real designs may need several leases, one per resource.
- **No renewal**, until you add it in Exercise 3.
- **No restart fencing or persistence.** All state is in memory and lease ids restart at 1 (Exercise 6).
- **Single-threaded.** That is what makes it simple to reason about. A blocking handler blocks everyone, which the `--debug-stall` hook makes visible on purpose (Exercise 7).
- **Uid is the only principal.** Groups, abilities, security policies (`secpol`) and per-path permissions beyond the `0666` mode are not used. Any local process can open the device and ask; only uids on the grant list receive a lease.
- **Authority is bound to the OCB**, so it follows `dup()` and inheritance across `fork()` (Exercise 5).
- **The `DCMD_LG_STALL` hook** exists only for teaching. Never enable `--debug-stall` outside an experiment.
- **No timing guarantees.** The terms and sleeps are functional parameters. Behaviour under QEMU emulation says nothing about latency on real hardware, and nothing here has been measured or certified.
- **Not a safety mechanism.** The protected action is an abstract counter.

### 15.3 Further learning

QNX's own documentation for SDP 8.0 is at <https://www.qnx.com/developers/docs/8.0/>. The topics most relevant to this codelab:

- *Writing a Resource Manager*: OCBs, the `iofunc` layer, handling `devctl()`, and the connect and I/O message flow;
- *Getting Started with the QNX OS*: message passing, pulses, and clocks and timers;
- the C Library Reference entries for `resmgr_attach()`, `iofunc_func_init()`, `iofunc_devctl_default()`, `iofunc_close_ocb_default()`, `ConnectClientInfo()`, `pulse_attach()`, `message_connect()`, `timer_create()`, `timer_settime()` and `SIGEV_PULSE_INIT()`;
- `mkqnximage --help` for image options, including users, security policies and snippets.

Within this repository, [`BUILDING.md`](../../BUILDING.md) shows how to build and run the complete RelayQ demonstrator, which uses the same mechanisms together with admission control, a write-ahead log and an independent verifier.

---

<sub>Codelab text, diagrams and example code: MIT License, see [`LICENSE`](../../LICENSE) and [`NOTICE`](../../NOTICE). QNX is a trademark of its owner; it is named here for description only. No QNX SDK files are included.</sub>
