# `test` — C++ Language Experiments

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Target**: `//test:tuple_unwrapping_test` (`cc_test`, `visibility = private`)
> - **Namespace**: Global
> - **Files**: `tuple_unwrapping_test.cc`
> - **Dependencies**: `@abseil-cpp//absl/log`, `@googletest//:gtest_main`
> - **Status**: Scratchpad / sandbox for C++ template metaprogramming experiments (not a production library).

## Purpose

Contains standalone C++ language experiments packaged as GoogleTest targets so they compile and run cleanly under Bazel CI.

### `tuple_unwrapping_test.cc`
Demonstrates variadic template parameter pack expansion combined with `std::tuple` and `std::index_sequence`:
- `Wrapper<T>`: Lightweight reference wrapper logging when each argument is wrapped.
- `Print(const Args&...)`: Recursive variadic template logging each argument in sequence (base case `Print<>()`).
- `MyPrint(const Args&...)` / `MyPrintImpl(const Tuple&, std::index_sequence<Indices...>)`: Packs arguments into `std::tuple<Wrapper<Args>...>`, then unpacks each element's `.v` back into `Print(...)` via `std::get<Indices>(t).v...`.
- `Unwrap<T>`: Unused helper template left from experimentation.

## Run

```bash
bazel test --test_output=streamed //test:tuple_unwrapping_test
```

## TODO / Future Improvements

- [ ] **Add real assertions (`EXPECT_EQ`)**: `TEST(StringTest, Test1)` currently only logs via `LOG(INFO)` and has no assertions verifying argument order or unpacked values (and rename the test suite from `StringTest` to `TupleUnwrappingTest`).
- [ ] **Remove or exercise unused `Unwrap<T>` helper** in `tuple_unwrapping_test.cc`.
- [ ] **Compare modern C++17+ idioms**: Add examples using `std::apply` and C++17 fold expressions alongside the manual `std::index_sequence` unpacking pattern.
