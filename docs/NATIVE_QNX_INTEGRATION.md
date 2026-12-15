# How RelayQ uses QNX

RelayQ is built from native QNX 8.0 mechanisms rather than a portable abstraction layer. Each claim below links to the source that implements it. This document describes the design and code. It reports no measured results.

## Process and IPC topology

```
rq_synth --MsgSend--> rq_admit --devctl--> rq_gate (/dev/relayq/gate)
                      ^ name "relayq_admit"   ^ resource manager
rq_ctl: scenario runner; uses both interfaces, forks and restarts processes, asserts outcomes
```

| Mechanism | What RelayQ does with it | Source |
|---|---|---|
| **Named channel**: `name_attach`, `MsgReceive`, `MsgReply`, `MsgError` | `rq_admit` registers `relayq_admit` and serves fixed-size, versioned event messages. Malformed or unknown messages are answered with an error (`MsgError`), never silently ignored | `src/admit/rq_admit_svc.c:448`, `:470-504` |
| **Synchronous send**: `name_open`, `MsgSend` | `rq_synth` delivers each synthetic event and blocks until admission replies | `src/synth/rq_synth.c:75`, `:88` |
| **Resource manager**: `resmgr_attach`, `dispatch_create`, `iofunc_*`, custom OCB | `rq_gate` creates `/dev/relayq/gate`. A custom OCB allocator gives every `open()` a unique, never-reused connection id | `src/gate/rq_gate_svc.c:530-572`, `:348` |
| **devctl protocol** | Six fixed-size commands (`STATUS`, `ACQUIRE`, `RENEW`, `RELEASE`, `COMMAND`, `TEST_ARM`). The handler checks the exact size and direction of each; framing errors are returned as the devctl errno | `include/relayq/rq_gate_proto.h:55-60`, `src/gate/rq_gate_svc.c:226-325` |
| **Kernel-derived identity**: `ConnectClientInfo` | The principal is the sender's effective uid, as the kernel reports it, never a field the client supplies. It is captured when a lease is granted and checked on every command | `src/gate/rq_gate_svc.c:81-82`, `src/admit/rq_admit_svc.c:289`, `src/core/rq_gate.c:80` |
| **Connection-bound authority** | A lease belongs to a (connection, principal) pair. Closing the connection, including when the holder process dies, revokes it (`LEASE_REVOKED_CLOSE`) | `src/core/rq_lease.c:6`, `src/gate/rq_gate_svc.c:329-345` |
| **Timer 1: periodic pulse** (`timer_create` + `SIGEV_PULSE_INIT`) | `rq_admit` receives a pulse every 100 ms on its own channel. On each pulse it checks whether at least one third of the lease term has passed since the last renewal and, if so, renews | `src/admit/rq_admit_svc.c:452-456`, `:385` |
| **Timer 2: one-shot deadline pulse** (`pulse_attach` + `timer_settime`) | `rq_gate` arms a one-shot timer to the current lease deadline. If no renewal arrives, the pulse expires the lease (`LEASE_EXPIRED via:pulse`). Commands also check the deadline inline, so correctness does not depend on how quickly the pulse is delivered | `src/gate/rq_gate_svc.c:92-102`, `:119`, `:549-554`, `src/core/rq_lease.c:99` |
| **Lease ids fence restarts** | `lease_id = (gate_epoch << 32) | counter`. A lease from an earlier gate epoch is rejected as `FENCED` | `src/core/rq_lease.c:54`, `src/core/rq_gate.c:104-105` |
| **RAM-backed persistence**: `/dev/shmem` | The admission watermark is written to one of two 32-byte A/B checkpoint slots (with a generation counter) **before** the event is acknowledged. A torn or invalid checkpoint locks admission (fail-closed) | `src/admit/rq_admit_svc.c:259-279`, `include/relayq/rq_core.h:239-240` |
| **Write-ahead log** | The gate commits each decision as a 64-byte record with CRC32 to a WAL in `/dev/shmem` **before** applying or publishing it. If the WAL cannot be written, the gate locks (fail-closed) | `src/core/rq_gate.c:174-196`, `src/gate/rq_gate_svc.c:160-178` |
| **Restart recovery** | On start the gate replays the WAL and rebuilds its deduplication table. Each transition that was committed but not yet published is re-emitted exactly once as `TRANSITION_RECOVERED`, with provenance (`wal_seq`, `crc`, epoch) | `src/core/rq_gate.c:247-292`, `:311`, `src/gate/rq_gate_svc.c:387-448` |
| **Duplicate retries** | A retried command (same principal, lease and sequence) returns `DUPLICATE` with the original transition id, without re-applying it. The duplicate check runs **before** the epoch fence, so a retry after a gate restart is still recognised | `src/core/rq_gate.c:90-99` (dedup), `:104` (fence) |
| **Process lifecycle**: `fork`, `waitpid`, `SIGKILL` | `rq_ctl` starts, kills and restarts `rq_gate` and `rq_admit` to exercise restart behaviour. Test hooks (`--test-hooks` only) can end the gate immediately after a WAL commit, or after a journal write that was not mirrored to the console | `src/ctl/rq_ctl.c:121-132`, `:554-578`, `src/gate/rq_gate_svc.c:176`, `:198` |
| **Monotonic time** | All freshness and lease checks use `CLOCK_MONOTONIC`, read at the time a message is handled | `src/common/rq_journal.c:17`, `src/gate/rq_gate_svc.c:156` |

## Admission (`rq_admit`)

Every event carries a source, a source epoch, a state number, a sequence number, a time-allowed-to-live and a generation timestamp. Admission rejects the following:

- expired, future-dated or replayed events;
- events from an old epoch or an unknown source;
- events from a sender whose kernel-reported principal is not permitted;
- malformed, wrong-version or wrong-size messages, and messages with non-zero reserved fields.

After a restart, the watermark is restored from the A/B checkpoint. Admission still requires **k = 3** fresh, in-order events (`--k`) before it may command the gate again.

## Scope and persistence boundary

`/dev/shmem` is RAM-backed. State therefore survives **process restarts** within a running guest. A **guest reboot** erases it, and RelayQ does not claim reboot durability.

## Evidence pipeline

| Stage | Component |
|---|---|
| On the target | Each process writes an append-only JSON-lines journal and mirrors each record to the serial console. `rq_ctl` dumps the authoritative journal files at the end of a run |
| On the host | `tools/rq_verify.py` (standard-library Python) checks the capture: mirror against dump, decision basis, watermark monotonicity, requalification before command, retry resolution and the required on-target assertions. It reports PASS, FAIL or INCOMPLETE |
| Export | `tools/rq_export.py` produces `relayq.frontend.v1` JSON and refuses to export host paths or credentials |
| In the browser | The static explorer replays exported JSON. It never connects to QNX |
