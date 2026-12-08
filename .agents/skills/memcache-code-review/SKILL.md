---
name: memcache-code-review
description: "Use when the user requests a MemCache code review, change review, or review of newly added code. Check changes against this repository's existing docs/zh/c_cpp_naming.md, .clang-format, .pre-commit-config.yaml, pre-commit/pyproject.toml, script/run_ut.sh, docs/zh/SECURITYNOTE.md, and API/installation documentation."
---

# memcache-code-review — Code Review

## Goal

Review added or changed code for compliance with this repository's conventions, scripts, and documentation requirements. Identify issues that could affect builds, tests, API documentation, or security notes.

## Sources

Use only sources already present in this project:

- C/C++ naming, magic numbers, and test naming: `docs/zh/c_cpp_naming.md`.
- C/C++ formatting: `.clang-format` and `.pre-commit-config.yaml`.
- Python checks: `pre-commit/pyproject.toml`.
- Unit test and coverage gates: `script/run_ut.sh`.
- Security notes: `docs/zh/SECURITYNOTE.md`.
- Installation, configuration, and API documentation: `docs/zh/install_whl.md`, `docs/zh/install_run.md`, `docs/zh/memcache_config.md`, `docs/zh/memcache_c_api.md`, `docs/zh/memcache_c++_api.md`, `docs/zh/memcache_python_api.md`, and `docs/zh/memcache_restful_api.md`.

## Scope

- Focus on added or changed lines; do not require a full-file refactor.
- Briefly mention similar issues in existing code when useful, but do not expand the scope of changes.
- Prefer recommendations that follow the project's existing macros, logging, error codes, naming, and scripts.

## Review Checklist

### 1. Naming and Magic Numbers

- Check filenames, types, functions, variables, constants, macros, enumerations, test files, and Mock files against `docs/zh/c_cpp_naming.md`.
- Except for conventional values such as `0` and `-1`, extract numbers with independent semantic meaning into named constants or enumeration values.
- Check test code for magic numbers too, especially ports, retry counts, wait counts, timeouts, multipliers, and thresholds.

### 2. Formatting and Static Checks

- Follow `.clang-format` and `.pre-commit-config.yaml` for C/C++ line width, indentation, braces, and formatting.
- Follow `pre-commit/pyproject.toml` for Python line width and Ruff, Pylint, and Bandit settings.
- When suggesting checks, prefer `TARGET_BRANCH=develop bash script/ci-pre-commit-pr.sh` or `pre-commit run --files ...`.

### 3. Error Handling and Logging

- Use existing project error and success code semantics, such as `MMC_OK`, `MMC_ERROR`, `MMC_NOT_INITIALIZED`, `MMC_INVALID_ARGUMENT`, and `MMC_UNMATCHED_KEY`.
- Prefer existing macros and logging conventions in error paths, such as `MMC_VALIDATE_RETURN`, `MMC_ASSERT*`, and `MMC_LOG_ERROR`.
- If a new error path lacks a diagnosable reason, return code, or key context, report the risk. Do not introduce logging frameworks or fields that the project does not use.

### 4. Tests and Coverage

- Use `script/run_ut.sh` as the main entry point for C++ unit tests.
- Follow the script's coverage gates: at least 70% line coverage and 40% branch coverage.
- Name new C++ test files `*_test.cpp`. Existing `test_*.cpp` files do not need to be renamed solely to meet the naming convention.
- If Python tests require Ascend/NPU, MetaService, a mock server, or Kubernetes, state clearly when they were not run.

### 5. Documentation Updates

- For C API changes, check `docs/zh/memcache_c_api.md`.
- For C++ API changes, check `docs/zh/memcache_c++_api.md`.
- For Python API changes, check `docs/zh/memcache_python_api.md`.
- For REST/MetaService behavior changes, check `docs/zh/memcache_restful_api.md`.
- For installation, configuration, environment variable, or security behavior changes, check `docs/zh/install_whl.md`, `docs/zh/install_run.md`, `docs/zh/memcache_config.md`, and `docs/zh/SECURITYNOTE.md`.

### 6. Security Notes

- Use `docs/zh/SECURITYNOTE.md` when reviewing changes involving TLS, certificates, private keys, port ranges, runtime users, or file permissions.
- Do not include unredacted private keys, certificate passwords, tokens, full configuration values, complete environment dumps, or raw cache/shared-memory data in review output.

### 7. Deadlocks and lock ordering

- **Lock hierarchy.** Acquire the outer container or shard lock before the inner object or entry lock. While holding an inner lock, avoid calls that can acquire the outer lock, including indirect calls to `Erase`, `Insert`, `Find`, `Update`, and `Iterate*`. Inspect query implementations to verify their lock mode. For example, `IterateIf` may hold a shard read lock while its callback waits for an object lock. Calling `Erase` with that object lock held can produce an AB-BA deadlock while it waits for the shard write lock.
- **Conditional callbacks and lock ownership.** Keep the original object alive when changing state across lock levels. Release the object lock before calling a conditional operation such as `EraseIfEmpty`, which takes the shard lock. In the callback, confirm the key still maps to the original object, then acquire its lock and recheck the condition. Hold the object lock through the container mutation. Check normal returns, missing keys, replaced objects, failed conditions, early returns, and exceptions. If the caller requires the object lock on exit and the callback did not acquire it, reacquire it after the shard lock is released. Use the actual ownership state, such as `owns_lock()`, to avoid double locking or missed unlocks, including on exception paths.
- **Reentry and read-to-write upgrades.** Follow lock acquisition through helpers, virtual functions, and callbacks. Check whether a thread reacquires the same nonrecursive lock or tries to take a shard write lock while holding its read lock. Use the lock instance, object aliases, and the shard associated with the key to identify the lock.
- **Lock scope and blocking operations.** Review synchronous RPC, network and disk I/O, condition-variable waits without a timeout, `future.get()`, `join()`, and cross-module callbacks. Check which locks a wait releases and whether the awaited thread or callback needs another lock held by the current thread. Move blocking operations outside the lock when possible.
- **Exit paths and verification.** Prefer RAII lock guards. Check manual `unlock()` and `lock()` along with all early returns, error handling, and exceptions. Flag missing operation stages, redacted keys, or shard identifiers on critical failure paths where those details are needed. Follow the project’s logging macros. Check unit test coverage for scans concurrent with rollback or failure cleanup, replacement of an object under the same key, changing conditions, and lock ownership on return. Use the existing `script/run_ut.sh` entry point to describe the available checks.

**Static review for high-risk lock patterns**

- Search changed functions and their callers for `lock_guard`, `unique_lock`, `shared_lock`, `MmcReadGuard`, `MmcWriteGuard`, `ReadLock`, and `WriteLock`. Identify lock scopes, nested guards, manual unlocks and reacquisitions, and guards passed by reference or moved between functions.
- Identify container writes, queries, callbacks, and blocking operations inside lock scopes. Follow their implementations and record the lock or shard, lock mode, and call site. Compare lock ordering across scans, rollbacks, and exception cleanup. Report trigger conditions and line numbers. For an AB-BA deadlock, include both call chains and the locks they hold.

## Output Format

When issues are found, list them in severity order:

```markdown
### Location
`path/to/file:line`

### Issue
Explain which existing project convention, script, or documentation requirement is violated.

### Recommendation
Suggest the smallest fix and cite the source file that supports it.
```

When no issues are found, state the scope reviewed, the source files used, and any checks that were not run.

## Principles

- Do not add gate rules that the repository does not already have.
- Do not make unrelated refactors or broad formatting changes just to satisfy a rule.
- Do not report unit tests, hardware checks, Kubernetes checks, or performance checks as passing if they were not run.
