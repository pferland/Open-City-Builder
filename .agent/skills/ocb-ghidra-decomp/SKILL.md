---
name: ocb-ghidra-decomp
description: >-
  Inspect, query, and verify Ghidra decompilation, vtables, and disassembly for SimCity 4
  classes and functions. Use when recovering original game logic, diagnosing interface/vtable
  slot mismatches, checking struct offsets, or comparing ported C++20 code against binary assembly.
---

# OpenCityBuilder Ghidra Decompilation & Inspection

This skill guides agents through inspecting the original SimCity 4 x86_64 binary and Ghidra decompilation to recover, verify, and fix ported C++20 code.

## Key Principles
1. **The Binary is the Authority**: When ported behavior conflicts with the original or tests fail, check the decompilation and disassembly before changing code or tests.
2. **Decompiler Caveats**: Ghidra decompiler output can omit stack-passed arguments, inline struct copies, or vtable thunk details. Check the raw disassembly when slot offsets or message parameters are ambiguous.
3. **Seam Preservation**: Replace direct engine globals (`SL::sp*`) with clean host interfaces (`I*Host`, `I*Services`), keeping original quirks documented.

## Common Workflows

### 1. Inspecting Vtable Slot Alignment
When a virtual call fails or invokes the wrong function:
```bash
python3 native/scripts/vtable.py <ClassName>
```
Cross-reference the vslot index (e.g. `vslot 0x38` = index 7) with the C++ header declarations to ensure interface vtables match exactly.

### 2. Exporting Class Decompilation
Export an entire class to examine all its methods:
```bash
python3 native/scripts/export_class.py sc4 '^cSC4MyClass$'
```
The output is saved in `work/sc4/cSC4MyClass.txt`.

### 3. Decompiling a Function or Address Range
Query specific function addresses:
```bash
python3 native/scripts/dec_addrs.py 0x1002fcf76 0x1002fd09c
```
Or search by function name:
```bash
python3 native/scripts/dec_addrs.py --grep "WinCatalogView"
```

## Reference Documentation
For complete endpoint details and parameters, see [ghidra-endpoints-and-scripts.md](./references/ghidra-endpoints-and-scripts.md).
