# Constant-time crypto

The std code that handles secrets is written so that no branch and no memory
address depends on a secret: masks select values, loops run a fixed number of
times, and there are no lookup tables indexed by secret bytes. Writing it that
way is not enough on its own, since a compiler can turn a mask back into a
branch. `tests/crypto-ct.py` therefore checks the code the Dyn compiler emits,
in two ways.

## Instruction traces

`tests/ct-trace.c` is a QEMU plugin. Between two marker system calls it hashes
the address of every instruction executed and the address, size and direction
of every memory access. `tests/crypto-ct` runs each primitive on six secrets
(a fixed pattern, all zero bits, all one bits and three random values) with
the public inputs fixed. Equalities and failed opens also get operands that
differ at different positions. A primitive passes when all six runs give the
same trace: the same instructions in the same order, touching the same
addresses. The check is exact, so it finds a leak that timing on one machine
would hide, such as a branch the predictor gets right or a table that stays in
cache.

The traces run in release and debug builds on x86_64, aarch64 and riscv64
under qemu-user. A control primitive, an equality that returns at the first
difference, must give different traces, which shows that the tracer sees
branches.

## Timing (dudect)

The same program also takes dudect samples, natively on x86_64 Linux. Each
sample picks a class at random: class 0 uses a fixed secret, and equal
operands where the primitive compares; class 1 uses a random secret, with
operands that differ at the first byte. The sample records the time of one
batch of calls. The test then runs Welch's t-test between the classes, on all
samples and on samples cropped at the 99th, 90th, 75th and 50th percentiles,
and keeps the largest |t|. dudect calls |t| above 4.5 suspicious and above 10
a leak; the test fails when three measurements in a row are above 10, since
one can be pushed over by a busy machine (runs on a loaded machine have
scored up to 7.9 for primitives whose traces are identical). The early-exit
control scores above 1000.

## Results

Measured on 2026-11-30 with release builds on x86_64 Linux. Traces: six
secrets per primitive, all identical on x86_64, aarch64 and riscv64, in
debug and release; AES-GCM on both of its paths (below). Time is per call,
the median.

| Primitive | Traced instructions | Time | dudect \|t\| |
| --- | --- | --- | --- |
| `core.equal_constant_time`, 32 bytes | 264 | 8 ns | 3.1 |
| `poly1305.equal` | 153 | 5 ns | 1.0 |
| `chacha20.xor`, 64 bytes | 5,869 | 188 ns | 2.2 |
| `poly1305.authenticate`, 100 bytes | 5,154 | 174 ns | 1.7 |
| `hmac.sha256`, 100 bytes | 4,266 | 212 ns | 1.3 |
| `chacha20poly1305.seal`, 64 bytes | 15,824 | 520 ns | 1.0 |
| `chacha20poly1305.open`, bad tag | 9,916 | 334 ns | 1.5 |
| `aesgcm.seal`, 32 bytes (AES-NI, PCLMULQDQ) | 2,012 | 230 ns | 1.4 |
| `aesgcm.open`, bad tag (AES-NI, PCLMULQDQ) | 1,796 | 200 ns | 0.5 |
| `aesgcm.seal`, 32 bytes (portable) | 36,986 | 1.4 µs | 2.2 |
| `aesgcm.open`, bad tag (portable) | 26,391 | 1.0 µs | 1.1 |
| `x25519.shared` | 1,027,520 | 30 µs | 1.3 |
| `x25519.public_key` | 1,027,534 | 30 µs | 0.7 |
| `ed25519.sign`, 48 bytes | 2,755,487 | 83 µs | 1.9 |
| `ed25519.public_key` | 1,330,871 | 39 µs | 2.8 |
| `p256.sign_hash` | 2,793,221 | 116 µs | 1.3 |
| `base64.encode_to`, 48 bytes | 2,676 | 82 ns | 1.5 |
| `base64.decode_to`, 64 characters | 3,517 | 100 ns | 1.3 |
| Control: early-exit equality | 43 to 293 | 6 ns | 1,068 |

The instruction counts are from the x86_64 release build; they vary with the
compiler and the target, not with the secret. The portable AES-GCM rows are
qemu's `-cpu qemu64` (no AES-NI) and a `--no-float` build on x86_64.

In preview 52 the same table had AES-GCM at 2.6 million instructions and 94
µs for 32 bytes, X25519 at 13.4 million and 642 µs, Ed25519 signing at 45
million and 2.0 ms, P-256 signing at 2 billion and 95 ms, and base64
decoding at 10,791 and 338 ns.

## Findings

- **Leak, fixed: base64.** `heap/encoding/base64` decoded each character with
  a chain of range comparisons and encoded through a 64-byte alphabet table.
  The traces showed both: decoding ran 5,367 to 5,975 instructions depending
  on the bytes, and encoding touched different table addresses. dudect did
  not see either (|t| about 1), since the branches predict well and the table
  stays in cache. PEM keys pass through base64 (`heap/crypto/pem`), so
  loading or writing a private key leaked its bytes to a cache or branch
  side channel. Both directions now compute each digit with masks; decoding
  takes eight characters at a time as one 64-bit word, with per-byte range
  masks. Encoding runs at about 600 MB/s, a third of the table's 1,700;
  decoding at 680 MB/s, faster than the branching decoder's 260.
- **No leak in the crypto primitives.** The traces and the timing agree for
  every primitive in the table, on all three architectures, in both build
  modes. The source was written for it:
  - AES is bitsliced, four blocks per pass, with the Boyar-Peralta S-box
    circuit (BearSSL's `aes_ct64` layout), or the CPU's AES instructions.
    GHASH multiplies with integer multiplies whose carries are masked off
    (BearSSL's `ghash_ctmul64`), or with carry-less multiply instructions.
  - X25519 and Ed25519 use five 51-bit limbs and 128-bit products, one
    multiply instruction each on x86_64, aarch64 and riscv64. The ladder
    swaps by masks; Ed25519 multiplies by 4-bit windows over a table read
    whole and selected by masks.
  - P-256 uses Montgomery multiplication over 32-bit limbs, the complete
    projective formulas of Renes, Costello and Batina, a fixed comb for the
    generator and 4-bit windows for other points, and reads every table
    entry, selecting by masks.
  - Comparisons OR every byte.
- **Not constant time by design.** Argon2id's later passes choose blocks from
  the data, as the algorithm specifies; side channels on a password hash are
  out of scope there, as in every Argon2id. Verification (`ed25519.verify`,
  `p256.verify`, `x509.validate`) works on public data and may branch on it.
  The P-256 nonce loop retries a candidate that is zero or not below the
  group order, with odds near 2^-32.
- **Lengths and validity are public.** Every primitive takes time that grows
  with its input lengths, and an AEAD open or a base64 decode returns as soon
  as it knows the input is invalid. The AES-GCM path (instructions or
  portable) depends only on the CPU, which the runtime asks once.
- **Speed.** Against OpenSSL 4.1 on the same machine (a Ryzen 9 9950X):
  AES-256-GCM seals 16 KiB at 3 to 3.8 GB/s with AES-NI and PCLMULQDQ (OpenSSL 25
  GB/s with VAES and AVX-512, which the runtime assembler cannot encode) and
  130 MB/s on the portable path (OpenSSL's vpaes 370 MB/s). X25519 takes 30
  µs (OpenSSL 18 µs), Ed25519 signing 83 µs (16 µs; Dyn's `sign` also
  recomputes the public key from the seed), and P-256 signing 0.12 ms and
  verification 0.5 ms (10 and 32 µs, with OpenSSL's precomputed tables and
  assembly).

## What is not covered

- 32-bit targets (riscv32, thumbv7em), where 64-bit multiplication is a
  library routine, and WebAssembly. They are not traced.
- macOS and Windows run the same machine code for these routines as Linux on
  the same architecture, with two exceptions: Windows x64 computes the
  curve25519 products with `core.multiply_add` (the #asm product needs more
  registers than Windows leaves an #asm block), and Windows on Arm uses the
  portable AES-GCM. Neither is traced.
- The aarch64 AES and PMULL routine is traced under qemu but timed on no
  real aarch64 machine.
- A trace covers the SHA-256 routine the emulated CPU selects; the
  instructions of the hardware SHA-256 routine (`runtime/native_sha256_x86_64.S`)
  are straight-line by construction.
- The traces see instructions and addresses, not instruction timing that
  depends on operand values (for example variable-latency multiplication on
  some processors), which only the timing test can show, and only for the
  machine it runs on.

## Running it

`python3 tests/crypto-ct.py` runs the traces (when `qemu-plugin.h` and
qemu-user are installed) and the timing test, in under a minute. Besides
the default runs, x86_64 is also traced on a CPU without AES-NI or SHA
(`-cpu qemu64`) and aarch64 as a `--no-float` build, so both AES-GCM paths
and both SHA-256 paths are covered. `DYN_CT_FULL=1` takes ten times the
timing samples. To check new code, add it to
`run` in `tests/crypto-ct/main.dyn` and to `NAMES` in the test.
