# RelayQ

**When permission expires, commands stop.**

RelayQ is a research demonstrator built natively for QNX 8.0. It is an **abstract software state machine**: a virtual gate holds the state `S0` or `S1`. The gate changes state only when all three of these hold:

1. The command comes from the holder of an **expiring, connection-bound authority lease**.
2. The command is justified by a **fresh, scripted synthetic event**.
3. That event has passed **admission**, and admission keeps its freshness watermark across process restarts.

Every decision is journaled. An independent host-side verifier checks the journal afterwards.

> RelayQ is **not** a protection, safety or control device. It has no physical interfaces, no electrical or plant settings and no operational logic. All events are synthetic. Timings are functional test parameters under emulation, not performance claims. Persistence covers **process restarts** within a running guest, not guest reboots.

## Components

| Component | Where it runs | Role |
|---|---|---|
| `rq_synth` | QNX target | Sends scripted synthetic events to `rq_admit` (`name_open` + `MsgSend`) |
| `rq_admit` | QNX target | Admission: validation, freshness and replay checks; A/B watermark checkpoint in `/dev/shmem`; k-event requalification after a restart; fail-closed lock. Holds and renews the gate lease on a 100 ms periodic timer pulse |
| `rq_gate` | QNX target | Resource manager at `/dev/relayq/gate` (devctl). Connection-bound leases with one-shot timer-pulse expiry, command deduplication, a 64-byte CRC32 write-ahead log in `/dev/shmem`, and restart recovery with provenance |
| `rq_ctl` | QNX target | Scenario runner and on-target assertions |
| `rq_smoke` | QNX target | Regression test of the generic OS mechanisms RelayQ relies on |
| `tools/rq_verify.py` | Host | Verifier. Exit codes: 0 PASS / 1 FAIL / 2 INCOMPLETE. Never reports PASS for incomplete evidence |
| `tools/rq_export.py` | Host | Converts a capture into `relayq.frontend.v1` JSON; 64-bit values are written as strings |
| `design/prototypes/concept_c/` | Browser | Static evidence explorer (no connection to QNX) |

The pure C11 decision core is in `src/core/`, with headers in `include/relayq/`. It contains no QNX calls, so it is also tested on the host.

See `docs/NATIVE_QNX_INTEGRATION.md` for how each QNX mechanism is used, with source references.

## Codelab

**[Permission Has a Boundary](docs/codelab/README.md)** is a hands-on tutorial. You build a small QNX 8.0 resource manager that grants expiring, connection-bound authority: a custom OCB, kernel-reported client identity, one-shot timer-pulse expiry, a synchronous deadline check and revocation on close. You then run it under QEMU and compare it with RelayQ's gate.

## Quick start (no QNX needed)

```sh
# Evidence explorer with the bundled SYNTHETIC demonstration dataset
python3 -m http.server 8000      # run from the repository root
# then open http://localhost:8000/design/prototypes/concept_c/
```

The bundled dataset, `design/jury/illustrative_sample_v3.json`, is **synthetic**: it did not run on QNX (see `design/jury/SYNTHETIC_FIXTURE.md`). Recorded QNX datasets are not distributed, and the public explorer offers only the synthetic dataset.

Host tests of the core and verifier are in `BUILDING.md` §2.

## Building for QNX

See `BUILDING.md`. A QNX SDP 8.0 installation, which you obtain under your own QNX licence, is required to cross-compile and build the image. **No QNX SDK files, headers, binaries or images are included in this repository.**

## Licence

Released under the MIT License (see LICENSE). See NOTICE for third-party exclusions.
