# db-nids — NID Reference and Derivation

> **Authority:** `configs/nids.csv` (shipped data) + `include/psprecomp/nid_registry.hpp` (mechanism).
> **For a title:** `psp_analyze`'s `*_imports.csv` is the real list. This file is the *shipped* subset.

---

## What a NID is

A 32-bit import/export identifier derived from a function name:

```
nid = little_endian_u32( SHA1(name)[0..3] )
```

It is **not** a hash of the signature, not a library-scoped value, and not stable across a rename. The key is always the pair:

```
(library, nid)
```

The same NID can legitimately appear in two libraries, and one library can export two different NIDs for functions with the same name in different SDK versions.

---

## CSV format

```csv
# comments allowed
library,nid,name
IoFileMgrForUser,0x109F50BC,sceIoOpen
```

Loaded by `NidRegistry::load_csv(path)`; looked up with `resolve(library, nid)`.

---

## Shipped set — 42 entries

### `ThreadManForUser` (18)

| NID | Name |
|-----|------|
| `0x446D8DE6` | `sceKernelCreateThread` |
| `0xF475845D` | `sceKernelStartThread` |
| `0x809CE29B` | `sceKernelExitDeleteThread` |
| `0x293B45B8` | `sceKernelGetThreadId` |
| `0xCEADEB47` | `sceKernelDelayThread` |
| `0x68DA9E36` | `sceKernelDelayThreadCB` |
| `0x278C0DF5` | `sceKernelWaitThreadEnd` |
| `0xE81CAF8F` | `sceKernelCreateCallback` |
| `0xEDBA5844` | `sceKernelDeleteCallback` |
| `0xD6DA4BA1` | `sceKernelCreateSema` |
| `0x28B6489C` | `sceKernelDeleteSema` |
| `0x3F53E640` | `sceKernelSignalSema` |
| `0x4E3A1105` | `sceKernelWaitSema` |
| `0xEA748E31` | `sceKernelChangeCurrentThreadAttr` |
| `0xC07BB470` | `sceKernelCreateFpl` |
| `0xD979E9BF` | `sceKernelAllocateFpl` |

### `IoFileMgrForUser` (11)

| NID | Name |
|-----|------|
| `0x109F50BC` | `sceIoOpen` |
| `0x810C4BC3` | `sceIoClose` |
| `0x6A638D83` | `sceIoRead` |
| `0x42EC03AC` | `sceIoWrite` |
| `0x27EB27B8` | `sceIoLseek` |
| `0x68963324` | `sceIoLseek32` |
| `0xACE946E8` | `sceIoGetstat` |
| `0x54F5FB11` | `sceIoDevctl` |
| `0xB293727F` | `sceIoChangeAsyncPriority` |
| `0xB29DDF9C` | `sceIoDopen` |
| `0xE3EB004C` | `sceIoDread` |
| `0xEB092469` | `sceIoDclose` |

### `SysMemUserForUser` (8)

| NID | Name |
|-----|------|
| `0x7591C7DB` | `sceKernelSetCompiledSdkVersion` |
| `0xF77D77CB` | `sceKernelSetCompilerVersion` |
| `0x237DBD4F` | `sceKernelAllocPartitionMemory` |
| `0xB6D61D02` | `sceKernelFreePartitionMemory` |
| `0x9D9A5BA1` | `sceKernelGetBlockHeadAddr` |
| `0x13A5ABEF` | `sceKernelPrintf` |
| `0xA291F107` | `sceKernelMaxFreeMemSize` |

### `sceUmdUser` (6)

| NID | Name |
|-----|------|
| `0x46EBB729` | `sceUmdCheckMedium` |
| `0x6B4A146C` | `sceUmdGetDriveStat` |
| `0x8EF08FCE` | `sceUmdWaitDriveStat` |
| `0xAEE7404D` | `sceUmdRegisterUMDCallBack` |
| `0xBD2BDE07` | `sceUmdUnRegisterUMDCallBack` |
| `0xC6183D47` | `sceUmdActivate` |

### `LoadExecForUser` (1)

| NID | Name |
|-----|------|
| `0x4AC57943` | `sceKernelRegisterExitCallback` |

> Counts above reflect the shipped CSV. If a row and the CSV disagree, **the CSV wins** — regenerate this table rather than trusting it.

---

## What a title actually imports

The `tow-3` reference EBOOT has **391 imports**. Most are *not* SDK libraries — they are data-driven module names (`anise`, `enm010`, `hum040`, `bom030`, …), one import each. Real SDK libraries in that title:

| Library | Imports |
|---------|---------|
| `ThreadManForUser` | 40 |
| `sceSasCore` | 27 |
| `sceMpeg` | 25 |
| `sceUtility` | 24 |
| `IoFileMgrForUser` | 14 |
| `sceGe_user` | 11 |
| `sceAtrac3plus` | 11 |
| `sceDisplay` | 10 |
| `SysMemUserForUser` | 9 |
| `sceAudio` | 9 |
| `sceLibFont` | 8 |
| `Kernel_Library` | 7 |
| `ModuleMgrForUser` | 7 |
| `UtilsForUser` | 8 |
| `sceUmdUser` | 5 |
| `sceRtc` | 4 |
| `LoadExecForUser` | 3 |
| `StdioForUser` | 3 |
| `sceSuspendForUser` | 3 |
| `scePower` | 3 |
| `sceCtrl` | 2 |
| `sceGameUpdate` | 2 |
| `sceDmac`, `sceImpose`, `sceOpenPSID` | 1 each |

**Do not HLE per-asset module names.** They are not SDK contracts.

---

## Extending the database

1. Take the NID from your title's `*_imports.csv`.
2. Determine the name — PSPSDK stubs, or the NID derivation if you know the name.
3. Add the row, keep it sorted by library.
4. Re-run `psp_analyze`; `imports.csv` now shows a name for that row.

An unnamed import is **implementable by NID** without knowing the name. The name is documentation, not a prerequisite:

```cpp
rt.register_hle("sceMpeg", 0x0ABCDEF0u, my_handler);   // works fine unnamed
```

---

## Traps

| Trap | Reality |
|------|----------|
| "NID matches → my HLE is correct" | NID proves **identity**, not behaviour |
| "Same name in two libs" | Resolve on `(library, nid)` |
| "I remember the NID" | Recompute or read the CSV |
| "Unknown NID → can't implement" | Implement by NID; name later |
| "The library name is a character name" | Data-driven module, not an SDK library |

---

## Cross-references

- HLE contracts → `04-hle-nid-imports.md`
- Syscall distinction → `db-syscalls.md`
- Analyzer output → `15-psp-analyze.md`
- External sources → `08-debugging-and-references.md`
