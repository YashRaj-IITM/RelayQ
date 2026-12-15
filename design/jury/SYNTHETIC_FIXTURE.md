# `illustrative_sample_v3.json`: synthetic demonstration dataset

**This dataset is synthetic. Nothing in it ran on QNX, and it is not TARGET evidence.**

## How it was made

1. The **unmodified RelayQ decision core** (`src/core/`) was compiled and run **on the host**. It made every core decision in the dataset: lease grant, renewal, release, close and expiry; gate decide and commit; WAL encoding with CRC32; WAL recovery; admission; and the A/B checkpoint.
2. Process sequencing (which process sends what, and when) was **modelled** on the services in `src/gate`, `src/admit` and `src/synth`. Event contents and timings are scripted synthetic values.
3. The resulting capture was judged by the **unmodified** `tools/rq_verify.py` and converted by the **unmodified** `tools/rq_export.py`. Afterwards the exporter's provenance block was replaced so that it states the synthetic origin. The records and the verdict were left unchanged.
4. No records were copied from recorded QNX runs.

## What it contains

- 111 records, from 5 modelled scenarios: freshness, authority expiry, commit-then-crash recovery, journal-only recovery and shutdown.
- 6 authority leases. Two of them end because their gate process exited, which leaves no ending record. The explorer labels those "ended by gate exit; exact termination time not recorded".
- **No on-target assertions** (`CHECK` records). None were authored. The Assertions lane is therefore empty.

## The embedded verdict

The embedded verdict is `PASS · 5/5` under the verifier's `app_rules` profile. That profile checks the application rules alone and does not require on-target assertions.

This verdict shows that the synthetic data is **internally consistent**. It is **not** evidence of QNX execution.

The same capture gives these results under other profiles:

| Profile | Result |
|---|---|
| `app3b2` | INCOMPLETE. All 7 verifier rules pass; the 11 required on-target assertions are absent |
| `transitions` | PASS |

The embedded `capture_sha256` is the hash of the synthetic capture. `verifier_sha256` is the hash of `tools/rq_verify.py` as shipped in this repository.

## Limitation

Neither the synthetic capture nor the scripts that generated it are included in this repository. So the dataset cannot be regenerated or re-verified from this tree. You can only compare `verifier_sha256` with `tools/rq_verify.py`.
