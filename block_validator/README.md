# `block_validator` — Storage Contract Validator

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Targets**: `//block_validator:block_validator_lib` (library), `//block_validator:block_validator` (static CLI binary), `//block_validator:block_validator_lib_test` (unit + E2E tests)
> - **Namespace**: Global (no enclosing namespace)
> - **Key Headers / Sources**: `block_validator_lib.h`, `block_validator_lib.cc`, `block_validator.cc`
> - **Dependencies**: Abseil (`status`, `synchronization`, `random`, `flat_hash_map`, `flags`, `log`, `time`, `span`), `//strings:human_readable`
> - **Thread Safety**: `BlockShard` is thread-safe (internal `absl::Mutex`). `PosixBlockDevice` is thread-safe via kernel `pread`/`pwrite`/`ioctl`. `PosixFileDevice` serializes IO via an internal `absl::Mutex`.
> - **Platform**: Linux (`O_DIRECT`, `O_SYNC`, `BLKGETSIZE64`, `BLKDISCARD`, `fallocate`).

## Purpose

`block_validator` is a long-running storage correctness oracle designed to continuously validate a block device or regular file's data integrity contract across disruptive lifecycle events such as VM live migration (source side, blackout, target side) and sustained concurrent load.

Specifically, it detects:
- **Payload corruption & bit flips**: Every written block carries a deterministic XOR pattern tied to its sequence number, LBA, write start block, and write length.
- **Misdirected writes**: Writing a block to the wrong LBA fails verification because the expected `block_idx` is embedded in word 1 and mixed into the payload.
- **Torn writes / broken write-unit atomicity**: Overlapping multi-block writes may interleave on `--block_size` boundaries (default 4096 bytes), never mid-block.
- **Read-after-write causality violations**: Once write `W2` starts strictly after `W1` completed (`W1.end_time < W2.start_time`) and `W2` completes, any read starting after `W2.end_time` must never observe `W1`.
- **Dropped writes**: Caught by `--read_before_write` (reads target blocks before overwriting) and `--validate_on_exit` (full-region scan at shutdown).
- **TRIM/DISCARD contract violations**: Models NVMe hint semantics where a trimmed block may retain prior data, become zeroes, or (when `--validate_trim_zeroes=false`) return arbitrary data.

See [`prompts.md`](prompts.md) for the original design requirements.

---

## Architecture & Core Components

### 1. Payload Codec (`block_validator_lib.h` / `block_validator_lib.cc`)

- **`GenerateBlockData(buffer, seq, block_idx, write_start_block, write_num_blocks)`**
- **`VerifyBlockData(buffer, block_idx, out_seq, out_write_start_block, out_write_num_blocks)`**

Each logical block (must be `>= 128` bytes and a multiple of 8 bytes) is treated as an array of `uint64_t` words:

| Word Index | Content |
| :--- | :--- |
| `words[0]` | `seq` — globally unique monotonic sequence number (`0` = unwritten/zeroed/trimmed block) |
| `words[1]` | `block_idx` — target logical block index (LBA relative to `region_offset`) |
| `words[2]` | `write_start_block` — starting block index of the multi-block write |
| `words[3]` | `write_num_blocks` — number of blocks in the write |
| `words[4..N-1]` | `seq ^ block_idx ^ write_start_block ^ write_num_blocks ^ i` |

If `words[0] == 0`, `VerifyBlockData` requires every remaining word to be `0`.

### 2. Sharded State Tracking (`BlockShard`)

To avoid lock contention and L1 cache-line false sharing, `ValidatorContext` partitions blocks across a power-of-two number of `BlockShard` instances (`<= min(num_blocks, 65536)`), mapping `block_idx` via bitwise math:
- `shard_idx = block_idx & shard_mask_`
- `local_idx = block_idx >> shard_shift_`

Each `BlockShard` owns its own `absl::Mutex` and `states_` vector (`uint64_t` per local block) using bitpacked fast/slow paths:

```text
states_[local_idx] (uint64_t)
├── Bit 63 == 0 (Fast path): stores the single current valid sequence number directly
│     └── Bit 62 (kTrimBit): set if the sequence represents a TRIM/DISCARD
└── Bit 63 == 1 (Slow path): lower 63 bits = overflow_idx into overflow_states_
      └── ActiveState { std::vector<WriteRecord> history; }
            └── WriteRecord { seq, start_time, end_time (0 if in-flight), overwritten_time }
```

Key methods on `BlockShard`:
- `StartWrite(local_idx, seq, start_time, wall_start_time)`: Transitions a block from fast path to slow path (allocating/reusing an `overflow_idx` from `free_overflow_indices_`), records `{seq, start_time, 0, UINT64_MAX}`, and logs the action in a 5-entry ring buffer (`action_logs_[local_idx]`). Returns `true` if another write was already overlapping.
- `EndWrite(local_idx, seq, end_time, oldest_read, wall_end_time)`: Sets `end_time`, computes `overwritten_time` for superseded completed records, prunes records where `overwritten_time < oldest_read`, and collapses the block back to fast path when only one completed record remains.
- `GetSeqTimes(local_idx, seq, start_time, end_time, overwritten_time)`: Looks up a sequence's logical lifecycle timestamps for causality validation.
- `HasTrim(local_idx, read_start_time)`: Returns `true` if a TRIM is currently active and not definitively overwritten before `read_start_time`.
- `IsValidSeq(local_idx, seq)`: Checks whether `seq` is currently present in the block's valid state.
- `PrintActionLog(local_idx, read_wall_start_time)`: Logs the last 5 WRITE/TRIM actions (wall-clock start/end times) on corruption to aid debugging.

### 3. Logical Clock, Causality, TRIM & `--skip_init` Rules

- **Logical clock**: `logical_clock_` and `seq_allocator_` start at `2` (`0` is reserved for the initial zeroed/unwritten state).
- **Definitive overwrite**: Completed write `W1` is overwritten by completed write `W2` iff `W1.end_time < W2.start_time`; `W1.overwritten_time` is set to the minimum `W2.end_time` across all such `W2`.
- **Causality check**: A read starting at `start_time` that observes a sequence with `overwritten_time <= start_time` fails validation.
- **History GC**: Each worker publishes its active read start time in `worker_read_starts_[thread_id]` (release/acquire). `GetOldestRead()` computes the minimum across workers so `EndWrite` never prunes records needed by an in-flight read.
- **TRIM semantics**:
  - A completed TRIM (`seq & kTrimBit`) **never** sets `overwritten_time` on an earlier real write (modeling NVMe's hint semantics where the device may ignore discard).
  - A subsequent real write overwrites both prior writes and prior TRIMs.
  - Reading all zeroes while a TRIM is active is always valid. Reading arbitrary/corrupt data while a TRIM is active is valid only when `validate_trim_zeroes == false`.
- **`--skip_init` bounded tolerance**: Pre-existing uninitialized data is accepted only while sequence `0` has not been definitively overwritten before the read started (`GetSeqTimes(..., 0, ...) && ot_0 > start_time`).

### 4. Device Abstraction & Orchestration

- **`BlockDevice`** (`block_validator_lib.h`): Abstract interface (`IsBlockDevice()`, `Pread()`, `Pwrite()`, `Discard()`) enabling dependency injection of mock devices in tests.
- **`ValidatorOptions`** (`block_validator_lib.h`): Configuration struct passed to `RunValidator(options, device)`.
- **`RunValidator(options, device)`** (`block_validator_lib.cc`): Validates `block_size >= 128` and `num_threads > 0`, constructs internal `ValidatorContext`, and executes:
  1. `InitDevice()`: Sequentially zeroes `[region_offset, region_offset + region_size)` in 1 MiB 4096-byte-aligned chunks unless `skip_init` is true (cancellable via `SIGINT`).
  2. Spawns `num_threads` worker threads issuing reads, writes, and (on block devices) TRIMs, with a 5% probability of targeting an in-flight write range (`GenerateOverlappingIo`).
  3. Runs for `run_time_sec` (or indefinitely if `0`) until timer expiry or `SIGINT`.
  4. On exit, runs full-region validation in 1 MiB batches if `validate_on_exit` is true or on first `SIGINT` (a second `SIGINT` aborts final validation).
  5. Logs IO/block/overlap counters and returns `absl::OkStatus()` or `absl::InternalError("Validation failed")`.

### 5. CLI Executable (`block_validator.cc`)

Implements two POSIX `BlockDevice` backends:
- **`PosixBlockDevice`**: Used when `S_ISBLK(st.st_mode)` is true (`IsBlockDevice() == true`). No userspace lock; uses `ioctl(BLKDISCARD)` for `Discard` and `ioctl(BLKGETSIZE64)` for bounds checking.
- **`PosixFileDevice`**: Used for regular files (`IsBlockDevice() == false`). Serializes `Pread`/`Pwrite`/`Discard` under `file_mutex_` to prevent filesystem extent/hole races under concurrent `O_DIRECT` IO; uses `fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)` for `Discard`.

`main()` opens the target with `O_RDWR | O_DIRECT | O_SYNC` (adding `O_CREAT` if missing) and explicitly verifies `(fcntl(fd, F_GETFL) & O_DIRECT) != 0` so cached reads cannot silently mask storage bugs.

#### CLI Flags

| Flag | CLI Default | `ValidatorOptions` Default | Description |
| :--- | :--- | :--- | :--- |
| `--target_file` | `""` (required) | `""` | Path to raw block device or regular file |
| `--region_offset` | `"0"` | `0` | Start offset (human-readable via `strings::HumanReadableNumBytes`, e.g., `1G`, `100M`) |
| `--region_size` | `"0"` (auto) | `1 GiB` | Size of region to validate (`0` = rest of block device, existing file size, or 1 GiB for new files) |
| `--block_size` | `4096` | `4096` | Atomic write unit size in bytes (`>= 128`, multiple of 8; 4096 recommended for `O_DIRECT`) |
| `--num_threads` | `4` | `4` | Concurrent IO worker threads |
| `--run_time_sec` | `0` | `0` | Run duration in seconds (`0` = run until `SIGINT`) |
| `--skip_init` | `false` | `false` | Skip initial zeroing pass (safe on dirty devices via bounded `seq == 0` tolerance) |
| `--validate_on_exit` | `false` | `false` | Scan entire region after workers stop (also triggered automatically by first `SIGINT`) |
| `--validate_trim_zeroes` | `true` | `false` | Reject non-zero/corrupt garbage after TRIM (set `false` if device does not guarantee DZAT) |
| `--read_before_write` | `true` | `false` | Read and validate target blocks before every write/TRIM (catches dropped writes earlier) |

---

## Build, Run & Test

```bash
# Build statically linked release binary
bazel build -c opt //block_validator:block_validator

# Run against a file or raw block device
bazel run -c opt //block_validator:block_validator -- \
  --stderrthreshold=0 \
  --target_file=/path/to/dev_or_file \
  --region_offset=0 --region_size=1G \
  --num_threads=4 --run_time_sec=60 --validate_on_exit=true

# Run unit + E2E tests (MockBlockDevice fault injection + local POSIX file)
bazel test -c opt --nocache_test_results --test_output=errors \
  //block_validator:block_validator_lib_test

# Mandatory concurrency flake check after changing state/locking logic
bazel test -c opt --runs_per_test=100 --test_output=errors \
  //block_validator:block_validator_lib_test
```

---

## TODO / Future Improvements

### Bugs & Correctness
- [ ] **Decouple IO size distribution from operation type in `WorkerThread`** (`block_validator_lib.cc`): Currently a single random draw `r` selects both IO size (`<0.5` => `<=16 KiB`, `<0.9` => `16-64 KiB`, `>=0.9` => `64-128 KiB`) and operation type on block devices (`<0.5` => Read, `0.5..0.95` => Write, `>=0.95` => Trim). As a result, block-device reads are always `<=16 KiB`, writes are never `<=16 KiB`, and TRIMs are always `64-128 KiB`. Draw two independent random numbers.
- [ ] **Fix `PosixFileDevice` region bounds and `fd` leak on startup errors** (`block_validator.cc`): Validate `region_offset >= 0`, `region_size >= 0`, alignment to `block_size`, and `region_offset + region_size <= st.st_size` (and subtract `region_offset` when auto-sizing existing files); wrap `fd` in an RAII handle so early error returns do not leak descriptors.
- [ ] **Guard against `num_blocks_ == 0` and unaligned `region_size`/`region_offset`**: Return `absl::InvalidArgumentError` from `RunValidator` if `region_size < block_size`, `region_size % block_size != 0`, `region_offset % block_size != 0`, or `block_size % 8 != 0` (currently `block_size % 8 != 0` calls `LOG(FATAL)`).
- [ ] **Propagate IO errors as `absl::Status` instead of `LOG(FATAL)`**: `InitDevice`, `IssueWrite`, and `DoReadAndValidate` abort via `LOG(FATAL)` on `Pread`/`Pwrite`/`Discard`/`posix_memalign` errors, preventing clean worker shutdown or programmatic error handling by library callers.
- [ ] **Bound memory growth of `BlockShard::action_logs_`**: `action_logs_` is an `absl::flat_hash_map<uint64_t, BlockActionLog>` that inserts an entry for every block ever written and never evicts entries. On multi-terabyte devices (hundreds of millions of blocks) this can exhaust RAM; bound it with a fixed-size per-shard ring buffer or LRU cache.
- [ ] **Align CLI flag defaults with `ValidatorOptions` defaults**: `--read_before_write` and `--validate_trim_zeroes` default to `true` in `block_validator.cc` but `false` in `ValidatorOptions`, and the `--validate_trim_zeroes` help string says "can validly return zeroes" whereas the flag actually controls whether non-zero garbage is rejected.

### Features & Performance
- [ ] **Reuse per-thread 4096-byte-aligned IO buffers**: `IssueWrite` and `DoReadAndValidate` call `posix_memalign`/`free` on every single IO operation; allocating one reusable max-IO-sized buffer per worker thread eliminates allocator overhead.
- [ ] **Add async IO backend (`io_uring` or `libaio`)**: Allow high queue depths per thread to stress NVMe queues more realistically without spawning hundreds of OS threads.
- [ ] **Make workload mix configurable via flags/options**: Expose read/write/trim ratios, IO size distribution, overlap probability (currently hardcoded to 5%), and optional TRIM enablement on regular files (testing `fallocate` hole punching).
- [ ] **Return structured metrics & periodic progress reporting**: Add a `ValidatorStats` output struct and periodic IOPS/bandwidth/error progress logs during long-running live-migration tests.
- [ ] **Support `--stop_on_error` / fail-fast mode**: Currently workers continue issuing IO after `validation_failed_` is set until `run_time_sec` expires, which can bury the first corruption log in noise.

### Code Hygiene & Testing
- [ ] **Call `absl::InitializeLog()` in `block_validator.cc`'s `main()`** and remove unused Linux headers (`<fcntl.h>`, `<linux/fs.h>`, `<sys/ioctl.h>`, `<sys/stat.h>`, `<unistd.h>`) from `block_validator_lib.cc`.
- [ ] **Deduplicate `PosixFileDevice` / `TestPosixFileDevice`**: Extract POSIX device implementations into a shared header/library so `block_validator_lib_test.cc` tests the exact production `PosixFileDevice` class.
- [ ] **Add unit tests for causality violation detection, `SIGINT` cancellation (during init and final validation), and `ValidatorContext` argument validation**, plus wrap `block_validator` symbols in `namespace mogo` for consistency with the rest of the repository.
