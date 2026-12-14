---
name: block-validator
description: >-
  Guides development, debugging, and verification of the block_validator storage
  contract tester in this repository. Covers the tool's purpose (continuous
  block-device/file correctness validation during live migration and stress
  tests), repository layout, concurrency and state-sharding invariants,
  O_DIRECT/TRIM semantics, and mandatory multi-run flake and fault-injection
  verification. Use when modifying, debugging, reviewing, or adding tests to
  block_validator/ or its human-readable byte parsing helpers in strings/.
  Don't use for unrelated packages in this repo (token_bucket/, stat/, perf/,
  test/).
---

# Block Validator Development Guide

## Purpose & Why Signal Trustworthiness Matters

`block_validator` is a long-running storage contract oracle designed to
continuously validate block devices (or local files) across events like VM live
migration (source side, blackout, target side) and sustained concurrent load.

It verifies:
- **Payload integrity & misdirected writes**: Deterministic XOR payload embeds
  the sequence number, target block index (`LBA`), write start block, and write
  length so torn writes, bit flips, and misdirected writes fail immediately.
- **Atomic write-unit boundaries** (`--block_size`, default 4096 bytes): Two
  overlapping multi-block writes may interleave on block boundaries, never
  mid-block.
- **Read-after-write causality**: A read starting after write `W2` definitively
  overwrote `W1` must never return `W1`.
- **Dropped writes**: Caught by `--read_before_write` and `--validate_on_exit`.
- **TRIM/DISCARD semantics**: Models NVMe's hint semantics (a trimmed block may
  retain old data, become zeroes, or—when `--validate_trim_zeroes=false`—return
  arbitrary data).

**Treat signal trustworthiness as the top invariant.** A false positive sends
engineers chasing nonexistent storage/migration bugs; a false negative silently
misses real data corruption. Every logic or concurrency change must prove both
zero false positives under multithreaded overlap and positive detection of real
faults.

## Repository Layout

```text
exp/
├── block_validator/
│   ├── BUILD.bazel                  # Targets: :block_validator_lib, :block_validator_lib_test, :block_validator
│   ├── block_validator_lib.h        # BlockDevice interface, ValidatorOptions, BlockShard, Generate/VerifyBlockData, RunValidator
│   ├── block_validator_lib.cc       # Core engine: BlockShard state machine, ValidatorContext (out-of-line methods), worker loops
│   ├── block_validator.cc           # CLI entrypoint: Abseil flags, SIGINT, O_DIRECT checks, PosixBlockDevice, PosixFileDevice
│   ├── block_validator_lib_test.cc  # Unit tests + E2E tests (in-memory MockBlockDevice with fault injection + TestPosixFileDevice)
│   └── prompts.md                   # Original design requirements
├── strings/
│   ├── BUILD.bazel                  # :human_readable
│   ├── human_readable.h             # strings::HumanReadableNumBytes (ToInt64 / ToString, binary 1024 units)
│   └── human_readable.cc
├── .bazelversion                    # Pinned Bazel version (used locally via Bazelisk and in CI)
├── MODULE.bazel                     # Bzlmod dependencies (abseil-cpp, googletest, rules_cc)
└── .github/workflows/ci.yml         # CI: bazel build //... and bazel test //... --test_tag_filters=-benchmark
```

## Critical Architecture & Development Invariants

### 1. Per-Shard State Ownership (No False Sharing)

- Keep `states_` encapsulated inside `BlockShard`, never as a single flat array
  in `ValidatorContext`. A single global array indexed by `block_idx` places
  adjacent blocks (owned by different shards and mutexes) on the same 64-byte L1
  cache line, causing severe false sharing under multi-threaded IO.
- `ValidatorContext` rounds `num_shards` to a power of 2
  (`<= min(num_blocks_, 65536)`) and maps each block with bitwise math:
  `shard_idx = block_idx & shard_mask_` and `local_idx = block_idx >> shard_shift_`.

### 2. Fast Path vs. Slow Path (`states_` Bitpacking)

Each `BlockShard::states_[local_idx]` is a dual-purpose `uint64_t`:
- **Bit 63 (`1ULL << 63`) == 0 (fast path)**: Stores the single valid sequence
  number directly.
- **Bit 63 == 1 (slow path)**: Overlapping or recently overwritten writes exist;
  the lower 63 bits hold `overflow_idx` indexing `overflow_states_`, which
  stores `ActiveState::history` (`std::vector<WriteRecord>`).
- **Bit 62 (`kTrimBit = 1ULL << 62`)**: Tags TRIM sequence numbers. Always strip
  `kTrimBit` (`seq & ~kTrimBit`) and label `"TRIM "` vs `"WRITE"` when printing
  diagnostics (see `BlockShard::PrintActionLog`).
- `EndWrite` computes `overwritten_time`, prunes entries with
  `overwritten_time < oldest_read` (tracked per worker via `worker_read_starts_`
  with acquire/release ordering), and returns the block to fast path + pushes
  `overflow_idx` onto `free_overflow_indices_` once only one completed entry
  remains.

### 3. Causality, TRIM, and `--skip_init` Rules

- **Logical clock (`st`, `et`, `ot`)**: `logical_clock_` and `seq_allocator_`
  start at `2` (sequence `0` represents the initial zeroed/unwritten state).
  Write `W1` is definitively overwritten by completed write `W2` only when
  `W1.end_time < W2.start_time`. A read starting at `start_time` that observes a
  sequence with `overwritten_time <= start_time` is a causality violation.
- **TRIM does not erase old valid sequences**: Because NVMe TRIM is a hint, a
  completed TRIM never sets `overwritten_time` on an earlier real write
  (`(other.seq & kTrimBit) == 0` guard in `EndWrite`). Conversely, a subsequent
  real write overwrites both prior writes and prior TRIMs. Reading zeroes while
  a TRIM is active is always valid; reading garbage while a TRIM is active is
  valid only when `--validate_trim_zeroes=false`.
- **`--skip_init` must stay bounded**: Never blindly ignore invalid blocks just
  because `skip_init` is true. Uninitialized pre-existing garbage is legal only
  while sequence `0` has not yet been definitively overwritten before the read
  started (`GetSeqTimes(local_idx, 0, st_0, et_0, ot_0) && ot_0 > start_time`).

### 4. Block Devices vs. Regular Files & `O_DIRECT`

- Keep `PosixBlockDevice` and `PosixFileDevice` separate:
  - `PosixBlockDevice`: No userspace mutex; uses `ioctl(BLKDISCARD)` for
    `Discard`; `IsBlockDevice() == true` (enables 5% TRIM / 45% write / 50% read
    mix). Validates `--region_offset` and `--region_offset + --region_size`
    against `BLKGETSIZE64` with human-readable error messages.
  - `PosixFileDevice`: Serializes `Pread`/`Pwrite`/`Discard` under `file_mutex_`
    to avoid filesystem extent/hole races under concurrent `O_DIRECT` IO; uses
    `fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)` for `Discard`. Note
    that translating file hole-punches into hardware TRIM requires mounting the
    filesystem with the `discard` option (e.g., `mount -o remount,discard`).
- **Verify `O_DIRECT` explicitly**: Open with `O_RDWR | O_DIRECT | O_SYNC` and
  assert `(fcntl(fd, F_GETFL) & O_DIRECT) != 0`. If the filesystem silently
  drops `O_DIRECT`, exit with an error—cached reads silently defeat storage
  validation.
- **Buffer alignment**: All `O_DIRECT` IO buffers must be 4096-byte aligned via
  `posix_memalign(&ptr, 4096, size)`.

### 5. Signal Handling, Style & Safety Hygiene

- **Ctrl+C (`SIGINT`)**: `InitDevice()` must poll `sigint_count_ptr` per chunk,
  free its buffer, and return `absl::CancelledError` so initialization is
  cancellable. First `SIGINT` stops workers and runs full-region validation;
  second `SIGINT` aborts final validation.
- **Safe buffers**: Wrap aligned buffers and `std::vector` slices in
  `absl::Span`, using `subspan()`, `std::copy`, and `std::fill` instead of raw
  pointer arithmetic, `memcpy`, or `memset`. This keeps the codebase clean under
  strict `-Werror,-Wunsafe-buffer-usage` compilers.
- **POSIX errors & warnings**: Check `ret < 0` with
  `absl::ErrnoToStatus(errno, ...)` (or `ret` directly for `posix_memalign`),
  and compare `static_cast<size_t>(ret) != count` for short reads/writes. Use
  `absl::MutexLock lock(mu_);` (not the deprecated `&mu_` pointer constructor).
- **Class readability**: Keep `ValidatorContext` method definitions out-of-line
  below the class definition; keep only trivial (~3-line) methods inline.
- **Human-readable flags & logs**: Parse `--region_offset` and `--region_size`
  with `strings::HumanReadableNumBytes::ToInt64` and log sizes/offsets via
  `ToString`.

## Mandatory Verification Workflow

Never trust a single cached passing test run after modifying `block_validator`.
Concurrency bugs in overlap tracking or history pruning often appear in only
1–2% of runs.

1. **Build the statically linked binary in opt mode**:
   ```bash
   bazel build -c opt //block_validator:block_validator
   ```

2. **Run the unit and E2E test suite**:
   ```bash
   bazel test -c opt --nocache_test_results --test_output=errors \
     //block_validator:block_validator_lib_test
   ```

3. **Stress-test for races and flakes with `--runs_per_test`** (never add
   duplicate 100x test targets to `BUILD.bazel`):
   ```bash
   bazel test -c opt --runs_per_test=100 --test_output=errors \
     //block_validator:block_validator_lib_test
   ```
   Every run out of 100 must pass with zero flakes for any change touching
   locking, sharding, `BlockShard`, causality, TRIM, or worker IO scheduling.

4. **Verify repo-wide CI targets**:
   ```bash
   bazel build //...
   bazel test //... --test_output=errors --test_tag_filters=-benchmark
   ```

5. **Test-authoring rules**:
   - Always set a positive `options.run_time_sec` in tests (`0` runs forever).
   - For every new validation rule or mode, add **both** a passing multithreaded
     test (guarding against false positives) and a fault-injection test via
     `MockBlockDevice` (guarding against false negatives).
   - When changing CLI/POSIX paths, smoke-test against a real local file on an
     `O_DIRECT`-capable filesystem and confirm fault detection by corrupting a
     4 KiB block in place without resizing:
     ```bash
     dd if=/dev/urandom of=/path/to/test_file bs=4096 count=1 conv=notrunc
     ```
