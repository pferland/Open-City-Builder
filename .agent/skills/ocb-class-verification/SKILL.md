---
name: ocb-class-verification
description: >-
  Run the OpenCityBuilder class verification suite, check ledger integrity, manage
  seams, and merge parallel agent ledger fragments. Use when finishing or refactoring
  a class, adding unit test coverage, updating notes/ledger.csv, or ensuring the definition
  of done is satisfied before committing.
---

# OpenCityBuilder Class Verification & Ledger Management

This skill guides agents through running the verification suite, checking ledger evidence, managing seams, and safely folding parallel agent results into OpenCityBuilder.

## Verification Procedures

### 1. Run Class Verification
To audit a recovered class against the Definition of Done:
```bash
python3 native/scripts/verify_class_done.py <ClassName>
```
If generated registries (`notes/todo.csv`, `docs/SEAMS.md`, `notes/progress.md`) are reported stale, regenerate them:
```bash
python3 native/scripts/verify_class_done.py <ClassName> --fix
```

### 2. Checking Unique Names & Duplicates
Verify there are no naming collisions in the global function ledger:
```bash
python3 native/scripts/check_unique_names.py
```
Must report `0 duplicates`.

### 3. Running Unit & Oracle Tests
Build and execute a specific test harness:
```bash
bash native/scripts/build_test_linux.sh native/scripts/tests/<test>.cpp native/src/<group>/<Class>.cpp
```
Or run a registered test:
```bash
bash native/scripts/run_registered_linux.sh <test_name>
```

### 4. Parallel Agent Merging (Conflict-Free Ledger Updates)
When multiple agents work on separate worktrees:
* Do not edit `notes/ledger.csv` or `scripts/run_tests.sh` directly.
* Write class rows to `native/notes/ledger_fragments/<Class>.csv` (or status updates to `<Class>_status_updates.csv`).
* Write test entries to `native/scripts/tests/registry/<name>.txt`.
* Merge into the master ledger and test runner with:
  ```bash
  python3 native/scripts/merge_agent_fragments.py
  ```

## Reference Documentation
For complete requirements of the 6 verification checks, see [definition-of-done.md](./references/definition-of-done.md).
