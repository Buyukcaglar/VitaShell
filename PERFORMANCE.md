# Faster VPK installs in this fork

This fork of [VitaShell](https://github.com/TheOfficialFloW/VitaShell) makes package (VPK) installs and
archive extraction much faster, without changing what gets installed. Everything else is VitaShell 2.02
as released by TheFloW.

It is part of the [VitaWorks](https://github.com/Buyukcaglar/VitaWorks) project on PS Vita storage
performance. The companion kernel plugin [vwmkdir](https://github.com/Buyukcaglar/vwmkdir) speeds up
folder creation on exFAT, which is what limits installs with many folders once this fork's changes are in.

## Contents

- [Results](#results)
- [Changes](#changes)
  - [1. One-pass archive extraction](#1-one-pass-archive-extraction)
  - [2. Writer thread](#2-writer-thread)
  - [3. One-pass extended-permissions check](#3-one-pass-extended-permissions-check)
  - [4. 50 ms promote polling](#4-50-ms-promote-polling)
- [What did not help](#what-did-not-help)
- [How it was tested](#how-it-was-tested)
- [Building](#building)
- [Test setup](#test-setup)

## Results

Installs started over VitaShell's FTP `PROM` command, timed from the request to the installed app.
Only the SD2Vita driver plugins were loaded (YAMT, IOStaging with its default 128 KiB buffer); no other kernel patches.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/install-time-dark.svg">
  <img alt="VPK install time: mixed 565.8 s with VitaShell 2.02 vs 33.7 s with this fork; many_small did not finish in 671 s vs 107.8 s" src="docs/install-time-light.svg">
</picture>

| Test package | VitaShell 2.02 | This fork | Gain |
|---|---|---|---|
| mixed: 605 files, 41 MB compressed | 565.8 s | **33.7 s** | 17× faster |
| many_small: 2,503 files in 361 folders, 20 MB | not finished after 671 s | **107.8 s** | more than 6× faster |
| big_files: 9 files, 61 MB | 31.6 s | 26–41 s | extract phase about 21% faster; whole install within noise |

`big_files` is limited by the card itself: the package is read from and written to the same card, which
sets a floor of about 16 s for this package, and the same install varies by 8–10 s from run to run.
`many_small` is limited by Sony's exFAT driver, which takes ~158 ms to create each folder on a card with
64 KiB clusters; with the [vwmkdir](https://github.com/Buyukcaglar/vwmkdir) plugin it installs in about
40 s.

## Changes

Each change is a separate commit on the `perf/vpk-install` branch.

### 1. One-pass archive extraction

**Commit:** `e496fac` Extract archive folders in a single pass (`archive.c`).

**Problem.** `extractArchivePath()` extracted a folder by calling `extractArchiveFile()` once per file.
Each of those called `archiveFileOpen()`, which

1. opened the archive again with `archive_read_new()` and bid every format,
2. re-read the whole zip central directory (libarchive's seekable zip reader), then
3. called `archive_read_next_header()` from the **first** entry until it reached the requested name;
   every skipped header outside the read buffer cost a seek and a fresh 128 KiB `sceIoRead`.

So installing file *k* re-read roughly everything before it, and an install was **O(files²)** in card
reads. The progress dialog counts bytes *written* per second, which is why it dropped to 100–200 KB/s on
VPKs with many files while large-file VPKs were fine. On the PC test harness, the 2,503-file package
read **23.7 GB** from storage; after the change it reads 18.9 MB.

**Fix.**

1. Walk the in-memory node tree: create the directories and record each file's destination (same
   progress accounting as before).
2. Open the archive **once** and stream all entries in archive order, writing every entry that was
   marked. The node lookup is the one used before, so case-insensitive matching and "first duplicate
   wins" are unchanged.
3. Anything the pass does not reach falls back to the old per-file path, so unusual archives behave as
   before.

This covers every caller: the VPK installer, FTP `PROM`, the network updater, and copying out of an
archive in the file browser.

### 2. Writer thread

**Commit:** `f669c8e` Overlap archive extraction with card writes (`archive.c`).

Open, write and close run on a second thread fed from a small command queue, with 4 rotating
`TRANSFER_SIZE` (128 KiB) buffers, so decompression overlaps card writes and file creation. Error and
cancel behaviour is unchanged, and if the thread cannot be created, extraction falls back to synchronous
writes.

Extract phase on the device, compared with change 1 alone:

| Package | Change 1 only | With writer thread |
|---|---|---|
| big_files | ~27.5 s (stock, estimated) | 21.3 / 22.1 s, about −21% |
| mixed | 30.2 s | 27.5 s, −9% |
| many_small | 94.2 s | 91.9 s, −2% (within noise) |

Pinning the two threads to particular CPU cores changed nothing (the scheduler already puts them on
different cores); the remaining limit is the card.

### 3. One-pass extended-permissions check

**Commit:** `b1d10c0` Check for unsafe fselfs while listing the archive (`archive.c`, `archive.h`,
`package_installer.c`).

Installing from the file browser read the archive **twice** before extracting anything: once in
`archiveOpen()` to list it, and once more in `archiveCheckFilesForUnsafeFself()` for the
"extended permissions" warning. The new `archiveOpenForInstall()` does both in the same pass and stores
the verdict, which `archiveCheckFilesForUnsafeFself()` then returns. If the combined pass fails for any
reason, the archive is listed the original way and the check runs separately as before, so damaged or
encrypted archives behave exactly as they did.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/pre-extract-reads-dark.svg">
  <img alt="Data read before extraction: many_small 38.4 MB to 19.2 MB, mixed 43.4 MB to 21.7 MB, VitaShell VPK 2.2 MB to 1.8 MB" src="docs/pre-extract-reads-light.svg">
</picture>

| Package | Read before extraction: 2.02 | This fork |
|---|---|---|
| many_small | 38.4 MB | 19.2 MB (−50%) |
| mixed | 43.4 MB | 21.7 MB (−50%) |
| VitaShell's own VPK | 2.2 MB | 1.8 MB |

At the card's ~20 MB/s read speed that is roughly 1 s saved per install of this size. FTP `PROM`
installs never ran the check, so they are unaffected.

### 4. 50 ms promote polling

**Commit:** `5074e8d` Poll for promote completion every 50 ms (`package_installer.c`).

After extraction, `promoteApp()` calls Sony's `scePromoterUtilityPromotePkgWithRif()`. A probe build
that hooked the library's imports showed that it waits for completion with
`sceKernelDelayThread(1000000)` in a loop, starting right after the request, so the promote step always
took a whole number of seconds (3.05, 5.05, 13.05 s…) and every install waited up to a second after the
work was done. Calling the asynchronous variant and polling `scePromoterUtilityGetState()` ourselves
does not help: the same 1 s loop runs inside the library.

The fork hooks `sceKernelDelayThread` **as imported by ScePromoterUtil only**, for the duration of the
promote call, and shortens exactly-1-second waits to 50 ms. Other waits are untouched, the hook is
released before the module can unload, and if the hook cannot be installed the promote runs as before.
It is installed only on the firmware it was measured on, 3.65, read as the real version through
SceVshBridge (`d3a9ed2`). From `73189d0` to `d3a9ed2` the check asked for 3.74, so on the test console
(3.65, spoofed to report 3.74) the hook stayed off and promote polled at the stock 1 s.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/promote-poll-dark.svg">
  <img alt="Promote step: replacing a 6-file app 3.05 s to 2.21 s; replacing a 605-file app 5.05 s to 4.53 s; replacing a 2,503-file app 13.05 s to 12.8-12.9 s" src="docs/promote-poll-light.svg">
</picture>

| Promote step of the same install | Sony's 1 s poll | 50 ms poll |
|---|---|---|
| replacing a 6-file app | 3.05 s | 2.21 s |
| replacing a 605-file app | 5.05 s | 4.53 s |
| replacing a 2,503-file app | 13.05 s | 12.8–12.9 s |

Most of the promote time is the system deleting the app being replaced, about 4 ms per file. That part
is done by the system and is not changed by this fork.

## What did not help

- **Writing in 1 MiB chunks** instead of 128 KiB: extraction got slower (23 s vs 16.7 s), because the
  card's reads of the package wait behind the large writes.
- **A read-ahead cache under the package reads** (kernel module): no measurable gain; installs read each
  part of the package once, so there is nothing to reuse.
- **Pinning the extract and writer threads to CPU cores:** no change, see change 2.
- **Asynchronous promote with our own poll:** no change, see change 4.

## How it was tested

- **PC harness.** The real `archive.c` is compiled against an instrumented `sceIo*` layer with the same
  libarchive (3.8.11) as VitaSDK, optionally with a card-latency model. Every extracted tree is compared
  byte-for-byte with the zip.
- **Differential tests** (old vs new code): subfolder and single-file extraction, mixed-case and
  duplicate names, explicit and empty directory entries, `./` prefixes, stored entries, zero-length
  files, corrupt entries, injected write errors (same error codes, no partial files), and cancel under
  simulated card latency.
- **ThreadSanitizer** is clean for full extraction, cancel and write-error runs.
- **Change 3** was compared on 13 packages, including deliberately damaged ones (corrupted entry data,
  broken local header, stored executables): identical warning verdict, listing and extracted files.
- **On a PS Vita:** every timed install was verified byte-for-byte over FTP against the package, and
  file-browser installs were checked to show the extended-permissions warning exactly as before.

The harness, test packages, device scripts and raw results are in the
[VitaWorks](https://github.com/Buyukcaglar/VitaWorks) repository.

## Building

Same as upstream VitaShell (VitaSDK with CMake). The fork builds with the current VitaSDK (GCC 15).

## Test setup

PS Vita on firmware 3.65 with HENkaku Ensō and taiHEN (its version spoofing reports 3.74); SanDisk 1 TB microSD in an SD2Vita adapter,
formatted exFAT with 64 KiB clusters; YAMT and the IOStaging plugin (default 128 KiB staging buffer for
the 2.02-vs-fork runs, 512 KiB for the later measurements of changes 3 and 4). Test
packages are generated by the VitaWorks scripts; times are from the VitaShell FTP `PROM` command unless
noted.
