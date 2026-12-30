# `strings` — Human-Readable Byte Formatting & Parsing

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Target**: `//strings:human_readable` (`visibility = public`)
> - **Namespace**: `strings` (note: differs from `namespace mogo` used in other packages)
> - **Files**: `human_readable.h`, `human_readable.cc`
> - **Dependencies**: `@abseil-cpp//absl/strings`
> - **Thread Safety**: Stateless static methods — fully thread-safe.
> - **Current Consumers**: `//block_validator:block_validator` (parses `--region_offset` and `--region_size` flags and formats log output).

## Purpose

Provides binary-unit (base 1024) conversion between human-readable byte size strings (such as `"100M"`, `"1.5GiB"`, `"4KB"`) and 64-bit integer byte counts. Designed primarily for parsing CLI size flags and formatting storage sizes in logs.

---

## API Reference

### `strings::HumanReadableNumBytes`

```cpp
namespace strings {

class HumanReadableNumBytes {
 public:
  static bool ToInt64(absl::string_view str, int64_t* num_bytes);
  static std::string ToString(int64_t num_bytes);
};

}  // namespace strings
```

#### `ToInt64(absl::string_view str, int64_t* num_bytes)`
Parses a non-negative decimal number followed by an optional case-insensitive binary suffix into `*num_bytes`. Returns `true` on success, `false` on empty input, unparseable number, or unrecognized suffix.

- **Supported suffixes** (case-insensitive; optional trailing `B` and optional `I` before `B`, e.g., `K`, `KB`, `KiB`, `k`, `ki`):
  - *(empty)* → `1`
  - `K` / `KB` / `KiB` → `1024` ($2^{10}$)
  - `M` / `MB` / `MiB` → `1024^2` ($2^{20}$)
  - `G` / `GB` / `GiB` → `1024^3` ($2^{30}$)
  - `T` / `TB` / `TiB` → `1024^4` ($2^{40}$)
  - `P` / `PB` / `PiB` → `1024^5` ($2^{50}$)
- **Fractional values**: Parsed as `double` (`absl::SimpleAtod`) and truncated via `static_cast<int64_t>(val * multiplier)`.

#### `ToString(int64_t num_bytes)`
Formats `num_bytes` into a human-readable string using binary (1024-based) divisions:
- Values `< 1024` are formatted as exact integers with `" B"` (e.g., `"512 B"`).
- Values `>= 1024` are formatted with 2 decimal places (`std::fixed`, `std::setprecision(2)`) using suffixes `"KB"`, `"MB"`, `"GB"`, `"TB"`, `"PB"` (e.g., `"1.50 GB"`).
- Negative values are prefixed with `"-"` by recursing on `-num_bytes`.

---

## Build

```bash
bazel build //strings:human_readable
```

---

## TODO / Future Improvements

### Bugs & Edge Cases
- [ ] **Fix `ToString(INT64_MIN)` undefined behavior / infinite recursion**: Calling `ToString(std::numeric_limits<int64_t>::min())` negates `INT64_MIN` (signed overflow UB), which wraps back to `INT64_MIN` and recurses until stack overflow. Convert via `uint64_t` magnitude instead.
- [ ] **Fix bare `"B"` suffix rejection in `ToInt64`**: Inputs like `"512B"` or `"0B"` currently fail because the trailing-`'B'` strip requires `clean_suffix.size() > 1`, leaving `"B"` as an unknown suffix.
- [ ] **Prevent `int64_t` overflow and precision loss in `ToInt64`**: Converting through `double` loses integer precision above $2^{53}$ (~8 PiB) and invokes UB when `val * multiplier` exceeds `INT64_MAX` (or is `NaN`/`Inf`). Check range bounds before casting, and use exact integer parsing when no decimal point is present.
- [ ] **Fix `std::isdigit` signed-`char` UB**: Cast `str[suffix_start]` to `unsigned char` before passing to `std::isdigit`.
- [ ] **Handle whitespace, leading signs, and null output pointer**: Decide whether leading/trailing spaces or negative values (e.g., `"-10M"`, `" 1G "`) should be accepted or explicitly rejected, and guard against `num_bytes == nullptr`.
- [ ] **Reject malformed suffixes like `"KI"` or `"MBI"` if unintended**: Currently stripping `'B'` then `'I'` accepts `"Ki"` as `"K"` and rejects `"Bi"`. Consider matching against an explicit lookup table of valid suffixes (`B`, `K`, `KB`, `KiB`, ..., `E`, `EB`, `EiB`).

### Testing & API
- [ ] **Add unit tests (`strings/human_readable_test.cc`)**: This library currently has zero tests. Cover valid inputs, fractional values, case insensitivity, `0`, `INT64_MAX`, `INT64_MIN`, invalid suffixes, overflow inputs, and `ToString` round-trips.
- [ ] **Support `Exabytes` (`E`/`EB`/`EiB`)** since `int64_t` holds up to ~8 EiB, and consider supporting SI decimal units or explicit `KiB`/`MiB`/`GiB` formatting in `ToString` (currently uses `KB`/`MB`/`GB` labels for base-1024 values).
- [ ] **Add an `AbslParseFlag` / `AbslUnparseFlag` wrapper type** (e.g., `ByteSize`) so Abseil flags in `block_validator` and future tools can parse human-readable byte sizes directly without manual `std::string` flag parsing.
- [ ] **Clean up unused includes** (`<cmath>`, `<vector>`) in `human_readable.cc`.
