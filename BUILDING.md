# Building and reproducing RelayQ

There are three levels of reproduction. Each needs more of the environment than the one before.

| Level | Needs | Produces | Evidence label |
|---|---|---|---|
| 1. Explorer | `python3` and a browser | Static explorer of the synthetic dataset | none (presentation only) |
| 2. Host tests | A C11 compiler and `python3` (standard library only) | Core, journal, verifier and exporter self-tests | MODEL |
| 3. QNX target | QNX SDP 8.0 (your own licence), Docker, `qemu-system-x86_64` | Five QNX binaries, a QEMU image, a serial capture and verifier verdicts | TARGET and HOST-VERIFY |

## 1. Evidence explorer

```sh
python3 -m http.server 8000
# open http://localhost:8000/design/prototypes/concept_c/
```

You must serve the files over HTTP, because the page loads its dataset with `fetch()`, which browsers block for `file://` URLs. The page has no external network dependencies: no CDN, no fonts and no analytics.

## 2. Host tests (MODEL)

The decision core (`src/core/`) and the journal writer (`src/common/rq_journal.c`) use only standard C, so they build without QNX.

```sh
CF="-std=c11 -Wall -Wextra -Werror -pedantic -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude"
# on macOS also add -D_DARWIN_C_SOURCE (the journal test uses POSIX mkdtemp)
cc $CF -o /tmp/test_core    tests/host/test_core.c src/core/*.c
cc $CF -o /tmp/test_journal tests/host/test_journal.c src/common/rq_journal.c
/tmp/test_core && /tmp/test_journal
python3 -I tests/verifier/test_verifier.py   # verifier self-test, including negative controls
python3 -I tests/verifier/test_export.py     # exporter: lossless 64-bit values, leak refusal, INCOMPLETE handling
```

Expected summary lines:

```
MODEL core: 193 checks passed, 0 failed
MODEL journal: 26 checks passed, 0 failed
MODEL verifier self-test: 45/45 cases as expected (6 PASS-expected, 39 must-not-PASS)
MODEL export test: 9 passed, 0 failed
```

The core test includes seeded property tests with **ablations**. Each ablation deliberately disables one protection (deduplication, ordering, lease, decision basis, event age, watermark, requalification) and must cause invariant violations. This shows that the protections, not luck, keep the violation count at zero.

`test_verifier.py` writes its generated captures to `tests/verifier/fixtures/`, which is git-ignored.

## 3. QNX target build and run

### Prerequisites

The scripts in `tools/` assume the following environment. Adjust `tools/rq_env.sh` if yours differs.

- A running Docker container named `qnx-sdp8-builder`, with a user `qnxdev` and QNX SDP 8.0 installed at `~/qnx800` inside it. The SDK is only read: the scripts source `qnxsdp-env.sh` and call `qcc` and `mkqnximage`.
- An isolated build directory in the container. `RQ_CDIR` defaults to `/home/qnxdev/relayq-build`, and the scripts refuse any other location.
- `qemu-system-x86_64` on the host (x86_64 TCG emulation).
- `python3` on the host.

### Steps

```sh
export RQ_PHASE=myrun                              # outputs go to evidence/myrun/ (local only)
export RQ_CDIR=/home/qnxdev/relayq-build/myrun     # optional; must stay under /home/qnxdev/relayq-build
tools/host_test.sh      # MODEL: the §2 tests, run with the container's Linux gcc
tools/build.sh          # TARGET build: qcc -Vgcc_ntox86_64 -Werror, five binaries -> build/target/
tools/mkimage.sh        # new QEMU image in $RQ_CDIR/vm -> build/image/{ifs.bin,disk-qemu.vmdk,disk-qemu}
tools/run_qemu.sh 600   # boots with networking off (-nic none); serial capture -> evidence/$RQ_PHASE/captures/
C=$(ls -t evidence/$RQ_PHASE/captures/*.log | head -1)
for s in smoke3a.v2 gate3b1 app3b2 edge3c; do python3 -I tools/rq_verify.py "$C" --scenario $s; done
python3 -I tools/rq_export.py --scenario app3b2 "$C" --out /tmp/app3b2.json   # explorer JSON
```

One boot runs four things in order: `rq_smoke all`, `rq_ctl all` (gate scenarios), `rq_ctl app` (application scenarios) and `rq_ctl edge` (edge cases). It ends with the sentinel `RQ_ALL_DONE`. Every script exits non-zero on failure. `run_qemu.sh` exits 3 if the sentinel never appears.

**The outputs of this step are yours:** the binaries, the image, captures and evidence. They are git-ignored and must not be committed: `build/`, `*.bin`, `disk-qemu*`, `evidence/**/captures/` and `*.log`. Your QNX licence may restrict publishing them. Check it before you share anything this step produces.

### Hygiene check

```sh
git init && git add . && tools/release_check.sh   # fails on binaries, images, captures, SDK/licence files, keys, host paths, e-mail
```
