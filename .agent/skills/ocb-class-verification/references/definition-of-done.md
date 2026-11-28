# OpenCityBuilder Definition of Done Reference

A class or feature is not considered finished until all verification checks pass cleanly.

## The 6 Mandatory Checks
1. **Ledger Integrity**:
   * No duplicate unique function names in `notes/ledger.csv` (verified via `python3 native/scripts/check_unique_names.py`).
   * Every function must have a unique descriptive name (e.g. prefixed with class name).
2. **Synchronized To-Do Registry**:
   * `notes/todo.csv` is current.
   * Every `recovered-partial` or `pending` function is accounted for with an open to-do item.
3. **Seam Documentation**:
   * Every interface seam (`I*Host`, `I*Services`, `I*Api`) created to replace engine globals (`SL::sp*`) is documented in `docs/SEAMS.md`.
   * Verified via `python3 native/scripts/list_seams.py`.
4. **Progress & Metrics**:
   * `notes/progress.md` and the README decompilation meter reflect current statistics (`python3 native/scripts/progress.py`).
5. **Test Registration & Evidence**:
   * The class has an active test registered in `scripts/run_tests.sh` or a real-data/oracle test.
   * Every row in `notes/ledger.csv` cites valid verification evidence.
6. **No Unaccounted TODOs**:
   * Every `TODO`, `FIXME`, or "not recovered yet" comment in source files maps to a tracking to-do row ID.

## Resolving Stale Registries
Run `verify_class_done.py` with `--fix` to automatically regenerate stale generated files:
```bash
python3 native/scripts/verify_class_done.py <ClassName> --fix
```
Then re-run without `--fix` to ensure all manual requirements (evidence, seams, tests) are satisfied.
