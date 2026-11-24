# gyldan-space-probe

A probe that checks how each operating system and filesystem reports running out of disk space for
stores through a shared file mapping. It also checks whether the mechanism proposed for growing Gyldan
segments behaves as intended. The probe is standalone: it does not use the Gyldan libraries.

## The mechanism under test

- A segment file is sparse at its full length. Nothing is reserved ahead, and stores cost nothing extra.
- **POSIX.** A SIGBUS or SIGSEGV on the writer's own store into the mapping is handled as follows:
  1. The page is mapped to private memory holding the same contents.
  2. The file is marked invalid.
  3. The handler returns, so the store completes.
  4. The writer throws a C++ exception at its next check, then maps the file again from scratch.
- **Windows.** The structured exception is caught, with `__try`/`__except` (`probe.exe`) or the `/EHa`
  `_set_se_translator` (`probe_eha.exe`), and turned into a C++ exception.
- **Where no fault arrives at the store,** the failure shows up only at the next file sync of that
  data. Gyldan does not sync segments at each commit (MAP-40): the journal is the truth. In Gyldan,
  then, it appears at the seal's body sync, or not at all. See
  [the amendment draft](../dev-docs/SPARSE_SEGMENTS_AMENDMENT.md).

## Scenarios

| Scenario | What it does |
|---|---|
| `alloc-timing` | Stores into a hole through the mapping, then reports when the file's allocated size grows: at the store, or only at flush/sync. No full volume needed. |
| `sparse-fill` | Fills the volume to 1 MiB free, then stores one value per page into a 32 MiB sparse file until it runs out. `--after-fault N` keeps storing N more pages after the first fault; `--sleep S` waits before flushing. |
| `overwrite` | Writes an 8 MiB file, fills the volume completely, then overwrites the file through the mapping. `--clone 1` clones the file first so its blocks are shared (FICLONE, clonefile, ReFS block clone). |
| `commit-fail` | Writes 32 pages and syncs them (a durable checkpoint), then keeps storing until space runs out. Reports where the failure appears and whether a second sync also fails. |
| `verify` | Runs after the driver remounts the volume. Checks that the checkpoint is on disk. |
| `read-fault` | Reads past end of file outside a store. The handler must decline, so the process ends with SIGBUS. |
| `swap-race` | One thread reads a page while another swaps it to private memory and back. Counts wrong reads. |

Variants:
- **POSIX:**
  - `anon-copy`: read the page with `pread` into anonymous memory, then `mremap` it in on Linux, or `MAP_FIXED` plus a copy on macOS.
  - `private-remap`: `MAP_PRIVATE | MAP_FIXED` of the same file page. If that page faults again, the handler falls back to `anon-copy`, and gives up after that.
  - `none`: no handler.
- **Windows:** `seh`, `translator` (from `probe_eha.exe`) and `none`.

## Running

| OS | Build | Run |
|---|---|---|
| Linux | `bash build.sh` | `sudo bash run-linux.sh` (loop images; `WORKROOT` sets where they go) |
| macOS | `bash build.sh` | `bash run-macos.sh` (disk images, no root) |
| Windows | `build.cmd` | `run-windows.ps1` from an elevated PowerShell (VHDX volumes) |

The `run-*` scripts write JSON lines to `results/`. To print one line per case:

```
python summarize.py results/*.jsonl
```

## Results (2026-11-22)

Machines:
- **Linux x86-64:** WSL2, kernel 6.18.33, 4 KiB pages.
- **Linux arm64:** zt-rpi (Raspberry Pi 5), kernel 6.12.62, 16 KiB pages. The loop images were placed on its XFS volume and never filled it.
- **macOS 26.6.2 arm64:** 16 KiB pages.
- **Windows 11 Pro build 26200 x64:** 4 KiB pages.
  - Run on VHDX volumes: 256 MB for NTFS, exFAT and FAT32, and 51 GiB for ReFS.
  - Client Windows formats ReFS only as a Dev Drive, which needs at least 50 GB. That VHDX is dynamic, and the probe fills it by allocating, not by writing data, so it uses little space on the host disk.

| OS, filesystem | Where a full disk shows up | Handler recovers, exception thrown | Copy-on-write overwrite | Checkpoint after remount | Second sync after failure |
|---|---|---|---|---|---|
| Linux ext4 (4 KiB and 1 KiB blocks) | at the store (SIGBUS) | yes, all variants | n/a (no reflink) | intact | n/a (sync succeeds) |
| Linux xfs (reflink) | at the store | yes | cloned file: caught at the store | intact | n/a |
| Linux btrfs | at the store | yes | every overwrite, cloned or not: caught at the store | intact | n/a |
| Linux f2fs (WSL only) | at the store | yes | n/a | intact | n/a |
| Linux tmpfs | at the store | yes, after two handler fixes (below) | n/a | intact (no remount possible) | n/a |
| Linux vfat, exfat | at file creation (`ENOSPC`, `EFBIG`): no sparse files | n/a | n/a | n/a* | n/a |
| macOS APFS | at sync only: `msync` succeeds, `F_FULLFSYNC` fails with `ENOSPC` | never triggered: no fault | cloned file: at sync only | intact; part of the failed transaction also reached disk | fails again (`ENOSPC`) |
| macOS HFS+, ExFAT, FAT32 | at file creation (`ENOSPC`): no sparse files | n/a | n/a | n/a* | n/a |
| Windows NTFS | at the store (`EXCEPTION_IN_PAGE_ERROR`, status `STATUS_DISK_FULL`) | yes, `seh` and `translator` | n/a (block cloning not supported) | intact | n/a (sync succeeds) |
| Windows ReFS (Dev Drive) | at the store (`EXCEPTION_IN_PAGE_ERROR`, status `STATUS_DISK_FULL`) | yes, `seh` and `translator` | cloned file: at flush only (`FlushViewOfFile` and `FlushFileBuffers` fail with `ERROR_DISK_FULL`) | intact | n/a (sync succeeds) |
| Windows exFAT, FAT32 | at file creation (`ERROR_DISK_FULL`): no sparse files | n/a | n/a | n/a | n/a |

\* These runs predate a fix to `verify`. Because `commit-fail` could not create the file on these
filesystems, they reported `checkpoint_damaged` when there was nothing to check. `verify` now reports
`no_checkpoint_file` instead.

Other results:
- **Without a handler (`none`),** the process ended on every Linux filesystem (SIGBUS) and on NTFS and
  ReFS (`EXCEPTION_IN_PAGE_ERROR`). On APFS no fault occurs at all.
- **Windows: where a full disk shows up.**
  - `alloc-timing` shows NTFS and ReFS allocating only at write-back. On a full volume, though, the store into a hole still faults.
  - The status is `STATUS_DISK_FULL` (`0xC000007F`) in `ExceptionInformation[2]`.
  - Space is evidently charged when the store dirties the page. It is charged conservatively: the first fault came at 512 KiB with 1 MiB free, and at 3 MiB with 4 MiB free.
  - A writer that carries on after the fault stored about another 100 pages before faulting again.
- **Windows: what a caught fault leaves.**
  - With `seh` and `translator`, the faulting store does not complete. The C++ exception is thrown at once, and the page is skipped.
  - The flush and the sync that follow both succeed.
  - After the remount, the checkpoint and every page stored before the fault were on disk.
- **ReFS block-cloned overwrite.**
  - Overwriting a cloned file on a full volume does not fault. `FlushViewOfFile` and `FlushFileBuffers` both fail with `ERROR_DISK_FULL`, which is the macOS pattern.
  - gyldan-files calls both and poisons the file on failure. In Gyldan the first such sync is the seal's,
    because commits do not sync segments (MAP-40).
  - The probe's read-back goes through the cache, so it does not show what reached the disk. There was no remount check for this case.
  - Windows 11 copies files on a Dev Drive with block cloning, so a copied segment file is in this state.
- **`read-fault`** ended with SIGBUS on every Linux and macOS filesystem. The handler correctly declines
  faults outside a store.
- **`swap-race`:**
  - Linux: zero wrong reads for both variants (`mremap` replaces the page atomically).
  - macOS: `anon-copy` gave 1.2 to 2.9 million wrong reads per run, because the page reads as zero
    between the `mmap` and the copy back. `private-remap` gave zero.
- **`alloc-timing`:**
  - Linux: every filesystem allocates at the store.
  - APFS, NTFS and ReFS: allocate only at write-back.
  - On a full volume, though, NTFS and ReFS still fault at the store (above). Only APFS waits until the sync to report it.
  - exFAT and FAT32: the whole length is allocated when the file is created.
- **Free space on ext4.** `expected_capacity_pages` uses the free space available to ordinary users.
  The probe runs as root and can also use ext4's root reserve, about 5% of the volume, so it stored
  about four times "free" before faulting. That is not data loss.

Two handler requirements came out of tmpfs:
1. **Read the page's contents with `pread`, not through the mapping.** On tmpfs, reading an unallocated
   page through the mapping needs memory too, faults again inside the handler, and the process dies.
   `pread` of a hole returns zeros without allocating.
2. **Guard against faulting again.** A `MAP_PRIVATE` remap of a tmpfs page faults again when the retried
   store copies the file page. Without a guard the handler loops forever. It must fall back to anonymous
   memory once and give up after that.

## Conclusions so far

- **Linux:** the handler mechanism works on every sparse-capable filesystem tested, including
  copy-on-write overwrites, with 4 KiB and 16 KiB pages. Durable data survives the failure.
- **macOS:** the store never fails. The failure appears only at a file sync (`F_FULLFSYNC`). gyldan-files
  already calls that after `msync`, and poisons the file on error. `msync` alone would miss it.
  - Gyldan's commits do not sync segments (MAP-40), so in Gyldan this shows up at the seal's body sync,
    or not at all.
  - That is safe only if macOS keeps the pages it could not write readable for the rest of the boot.
    The fact that a second sync also fails suggests it does, but this is not yet tested.
- **Windows (NTFS, ReFS):** a full disk faults at the store, as on Linux.
  - `__try`/`__except` and the `/EHa` translator both catch it and turn it into a C++ exception.
  - Durable data and the stores made before the fault survive.
  - The one case that fails only at flush is a block-cloned file on ReFS. It behaves like macOS:
    `FlushViewOfFile` and `FlushFileBuffers` report it.
- **Detection by OS:**
  - **At the store:** Linux and Windows. The handler or SEH contains it, and the commit fails before
    publication.
  - **Only at a later file sync:** macOS, plus overwriting a block-cloned file on ReFS. In Gyldan that
    sync is the seal's.
- **On macOS the handler should use `private-remap`,** because `anon-copy` is not atomic for other
  threads there.
- **Filesystems without sparse files** (FAT, exFAT, HFS+) cannot grow on demand. Creating a full-length
  segment needs its whole size free, and fails cleanly when it is not. On Windows the error is `ERROR_DISK_FULL`.

## Not yet tested

- What reaches the disk after a failed flush of a block-cloned file on ReFS (no remount check).
- Gyldan itself:
  - writes into pages that already hold published data;
  - the root file and journal on a full disk;
  - other processes mapping the same segment;
  - Shared remapping a poisoned file.
- How much memory macOS holds in unwritable modified pages during a large transaction.
- Network filesystems, quotas (`EDQUOT`) and real I/O errors.
