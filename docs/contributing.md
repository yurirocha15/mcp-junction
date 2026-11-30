# Contributing

## Build and test

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The tests carry labels, so `ctest -L <label>` runs one group: `unit`, `integration`, `security`,
`observability`, `concurrency` and `e2e`. The `concurrency` test runs for 60 seconds;
`JUNCTION_STRESS_SECONDS` changes that. The tests that measure memory run on Linux only.

`-DMCP_JUNCTION_SANITIZE=ON` builds with AddressSanitizer and UndefinedBehaviorSanitizer, and
`-DMCP_JUNCTION_TSAN=ON` with ThreadSanitizer. Sanitizer builds skip the memory bounds, since the
sanitizers keep freed memory aside, and use the sanitizers' allocator in place of mimalloc. Run
ThreadSanitizer builds with `TSAN_OPTIONS=suppressions=$PWD/tests/tsan.supp`; the file lists the
reports that are not defects of the gateway, each with its reason.

The benchmark and its scripts are described in [`bench/README.md`](../bench/README.md);
`python3 -m pytest bench/tests -q` tests the scripts without starting a container.

## Toolchains

The gateway builds with GCC 11 and Boost 1.74, the oldest versions it supports, and CI checks them
in an Ubuntu 22.04 container. Coroutines must follow the SDK's rules for those compilers: no
`std::string`, `std::optional<std::string>` or struct holding a string may live in a coroutine
frame across a `co_await`, and no braced initializer or aggregate may be built inside a `co_await`
expression. The SDK's contributing guide explains both
([GCC 11](https://mcp-cpp-sdk.yurirocha.com/contributing.html#gcc-11-sso-coroutine-bug),
[GCC 12 and 13](https://mcp-cpp-sdk.yurirocha.com/contributing.html#gcc-12-and-13-initializer-list-coroutine-ice)).

## Style

[pre-commit](https://pre-commit.com) formats C++ with clang-format and CMake files with
cmake-format, at the versions `.pre-commit-config.yaml` pins:

```sh
pre-commit run --all-files
```

Code comments explain the code as it is, briefly.

## Commits and changes

Commit subjects follow [Conventional Commits](https://www.conventionalcommits.org): `feat:`,
`fix:`, `docs:`, `refactor:`, `perf:`, `test:`, `build:`, `ci:` or `chore:`, then an imperative
summary under 80 characters.

Each change users notice gets one entry under `## [Unreleased]` in `CHANGELOG.md`: one sentence of
at most 200 characters. The documentation holds the details.

Add or update tests for the code you change.
