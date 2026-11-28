# Ghidra Decompilation Scripts & Endpoints Reference

The Ghidra backend typically runs via GhidraMCP at `http://127.0.0.1:8089` (or via `GHIDRA_URL` and `GHIDRA_TOKEN` environment variables).

## CLI Helper Scripts (in `native/scripts/`)

### 1. Exporting Class Decompilation
* **`python3 native/scripts/export_class.py <group> '^<ClassName>$'`**
  * Exports all decompiled functions for the specified class into `work/<group>/<ClassName>.txt`.
  * Example: `python3 native/scripts/export_class.py sc4 '^cSC4WinCatalogView$'`

### 2. Vtable Slot Inspection
* **`python3 native/scripts/vtable.py <ClassName>`**
  * Prints virtual method table layouts, offset indices, slot addresses, and function names from `notes/vtables-demangled.txt`.
  * Essential for diagnosing vtable mismatches (e.g. index 3 vs index 7) and COM interface alignment.

### 3. Decompiling Specific Addresses
* **`python3 native/scripts/dec_addrs.py <0xADDR> [0xADDR ...]`**
  * Fetches the decompiled C snippet directly for one or more hex addresses.
* **`python3 native/scripts/dec_addrs.py --grep <REGEX>`**
  * Searches demangled symbols and decompiles matches.

### 4. Reading Raw Memory & Disassembly
* **`python3 native/scripts/read_mem.py <ADDR> <LEN> hex`**
  * Dumps raw binary bytes at address.
* Disassembly command:
  * Decompiler can sometimes omit calling conventions, stack parameters, or message struct packing. Always cross-reference raw assembly when verifying arguments or struct layout.

## HTTP Endpoints
If calling the Ghidra backend directly with `curl`:
```bash
curl -s -H "X-Ghidra-Token: $GHIDRA_TOKEN" "$GHIDRA_URL/get_functions?functions=0x1002fd09c&fields=decompiled_code&include_call_context=false"
curl -s -H "X-Ghidra-Token: $GHIDRA_TOKEN" "$GHIDRA_URL/disassemble_function?address=0x1002fd09c"
curl -s -H "X-Ghidra-Token: $GHIDRA_TOKEN" "$GHIDRA_URL/read_memory?address=0x1002fd09c&length=64"
curl -s -H "X-Ghidra-Token: $GHIDRA_TOKEN" "$GHIDRA_URL/find_functions?name=WinCatalogView&limit=20"
```
