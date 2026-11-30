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
secrets per primitive, two for the P-256 signature; all identical on x86_64,
aarch64 and riscv64, in debug and release. Time is per call, the median.

| Primitive | Traced instructions | Time | dudect \|t\| |
| --- | --- | --- | --- |
| `core.equal_constant_time`, 32 bytes | 264 | 8 ns | 1.4 |
| `poly1305.equal` | 154 | 5 ns | 0.9 |
| `chacha20.xor`, 64 bytes | 5,872 | 193 ns | 1.2 |
| `poly1305.authenticate`, 100 bytes | 5,162 | 290 ns | 0.6 |
| `hmac.sha256`, 100 bytes | 4,319 | 324 ns | 1.2 |
| `chacha20poly1305.seal`, 64 bytes | 15,838 | 890 ns | 0.8 |
| `chacha20poly1305.open`, bad tag | 9,926 | 574 ns | 0.8 |
| `aesgcm.seal`, 32 bytes | 2,604,127 | 94 µs | 1.7 |
| `aesgcm.open`, bad tag | 1,382,000 | 48 µs | 1.1 |
| `x25519.shared` | 13,390,748 | 642 µs | 1.9 |
| `x25519.public_key` | 13,390,762 | 637 µs | 1.4 |
| `ed25519.sign`, 48 bytes | 45,458,141 | 2.0 ms | 2.3 |
| `ed25519.public_key` | 22,682,198 | 1.0 ms | 0.9 |
| `p256.sign_hash` | 1,959,271,102 | 95 ms | 2.9 |
| `base64.encode_to`, 48 bytes | 2,676 | 86 ns | 2.0 |
| `base64.decode_to`, 64 characters | 10,791 | 338 ns | 1.3 |
| Control: early-exit equality | 43 to 293 | 3 ns | 3,134 |

The instruction counts are from the x86_64 release build; they vary with the
compiler and the target, not with the secret.

## Findings

- **Leak, fixed: base64.** `heap/encoding/base64` decoded each character with
  a chain of range comparisons and encoded through a 64-byte alphabet table.
  The traces showed both: decoding ran 5,367 to 5,975 instructions depending
  on the bytes, and encoding touched different table addresses. dudect did
  not see either (|t| about 1), since the branches predict well and the table
  stays in cache. PEM keys pass through base64 (`heap/crypto/pem`), so
  loading or writing a private key leaked its bytes to a cache or branch
  side channel. Both directions now compute each digit with masks. Encoding
  is 3 times slower than with the table (550 MiB/s against 1,700 on x86_64),
  decoding 1.8 times (144 MiB/s against 260).
- **No leak in the crypto primitives.** The traces and the timing agree for
  every primitive in the table, on all three architectures, in both build
  modes. The source was written for it: table-free AES (the S-box is an
  inversion by a fixed addition chain), bit-serial GHASH with masks,
  conditional swaps by masks in X25519, Ed25519 and P-256, and comparisons
  that OR every byte.
- **Not constant time by design.** Argon2id's later passes choose blocks from
  the data, as the algorithm specifies; side channels on a password hash are
  out of scope there, as in every Argon2id. Verification (`ed25519.verify`,
  `p256.verify`, `x509.validate`) works on public data and may branch on it.
  The P-256 nonce loop retries a candidate that is zero or not below the
  group order, with odds near 2^-32.
- **Lengths and validity are public.** Every primitive takes time that grows
  with its input lengths, and an AEAD open or a base64 decode returns as soon
  as it knows the input is invalid.
- **Speed gaps.** The secret-safe designs are slow: AES-GCM (about 0.3 MB/s),
  X25519 (0.64 ms), Ed25519 signing (2 ms) and especially P-256 signing (95
  ms, from bit-serial modular multiplication). They are correct and constant
  time; faster constant-time versions (bitsliced AES or AES instructions,
  radix-2^51 X25519, Montgomery or Solinas P-256) are open work.

## What is not covered

- 32-bit targets (riscv32, thumbv7em), where 64-bit multiplication is a
  library routine, and WebAssembly. They are not traced.
- macOS and Windows run the same machine code for these routines as Linux on
  the same architecture; only the calling convention around it differs.
- A trace covers the SHA-256 routine the emulated CPU selects; the
  instructions of the hardware SHA-256 routine (`runtime/native_sha256_x86_64.S`)
  are straight-line by construction.
- The traces see instructions and addresses, not instruction timing that
  depends on operand values (for example variable-latency multiplication on
  some processors), which only the timing test can show, and only for the
  machine it runs on.

## Running it

`python3 tests/crypto-ct.py` runs the traces (when `qemu-plugin.h` and
qemu-user are installed) and the timing test, in about two minutes.
`DYN_CT_FULL=1` also traces the P-256 signature on aarch64 and riscv64 and
takes ten times the timing samples. To check new code, add it to
`run` in `tests/crypto-ct/main.dyn` and to `NAMES` in the test.
