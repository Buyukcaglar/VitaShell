# VitaShell FTP library

This directory is a local fork of [xerpi/libftpvita at 77a1d39](https://github.com/xerpi/libftpvita/tree/77a1d39c1d6f11a55fe65a6ed9fe707bff5ede4b).
The starting files were the pinned `libftpvita/ftpvita.c` and the matching VitaSDK
`ftpvita.h`. The [upstream MIT license](LICENSE) also ships in the VPK as
`licenses/libftpvita.txt`. CMake builds this source directly. No SDK replacement
or extra linking step is needed.

## Transfer behavior

- Each of up to eight clients lazily obtains one 128 KiB file buffer. The setter
  selects up to 512 KiB for newly allocated buffers. The client reuses its buffer
  across transfers and releases it at disconnect. Uploads fill a block before
  writing and flush the final partial block only on an orderly data close.
- Downloads check the initial length and exact 64-bit seek position. A premature
  file EOF, stalled send, failed write or failed close cannot produce a successful
  transfer reply. Directory listings send complete lines in batches of at most
  8 KiB and fail on enumeration or data errors. The root lists mounted devices
  among the possible devices registered by VitaShell.
- The command reader handles fragmented and coalesced lines. The client thread
  dispatches complete commands immediately. Socket timeouts request 600 seconds
  for idle control reads, 20 seconds for data setup and 60 seconds for transfer
  progress and control sends. These are per-operation limits.
- Shutdown prevents new work, aborts a snapshot of open sockets outside the
  client list lock, and waits up to five seconds each for the listener and
  workers. If a worker is still finishing a filesystem or package operation,
  the next stop or start retries cleanup before reusing the network and mutex.
- Install reservations exclude uploads, appends, deletes, renames and directory
  changes on disk. A competing writer gets a temporary 450 response. Separate
  upload destinations can proceed concurrently. The write reservations cover
  the final, partial and backup names and their parent directories, including
  ASCII case variations and the optional slash after the device prefix.
  Sibling uploads can still proceed independently. Other programs writing to
  the storage are outside this lock.

## Upload recovery

A transfer to `name` requires space for the whole replacement alongside the
original. The worker exclusively creates `name.ftp-part` in the same directory.
It closes the file and data socket and checks the staged length before publishing.
For replacements it moves the old file to `name.ftp-backup`, then renames the
partial to `name`. It tries to restore the old file if the second rename fails.
The backup is removed only after the final success reply was sent locally.

If a stop, power loss, failed rollback or failed reply leaves a sibling file,
inspect the final file and both siblings before retrying. Recover the original
from the backup if necessary. The server refuses to overwrite these recovery
files during a retry. The two renames are not one atomic filesystem operation.
During the brief gap, a failed RETR or SIZE lookup whose name is still reserved
returns a temporary 450. A reader that has already opened the old file keeps
reading its original descriptor. Whether the device permits renaming that open
file depends on the storage driver.

Nonzero `REST` with `STOR` requires a destination of exactly the requested
length. `APPE` explicitly uses the entire existing file. Both copy that prefix
to staging and therefore require additional local I/O. Plain FTP supplies
neither an expected upload length nor a prefix checksum. A clean early data
EOF, a stale equal-size prefix and loss of a reply after a successful local send
require independent client verification. Use size and content checks before
installing or deleting the source.

## Regression checks

Run from the VitaShell directory on a Linux host or in WSL with a C17 compiler.

```sh
sh ftpvita/tests/run.sh
CFLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" sh ftpvita/tests/run.sh
CFLAGS="-fsanitize=thread" setarch "$(uname -m)" -R sh ftpvita/tests/run.sh
```

The tests compile the production source with scripted sockets, POSIX files,
sparse offsets around 2 and 4 GiB and pthread workers. They exercise partial
I/O, setup and close failures, rollback, lost acknowledgements, exact restart
checks and install reservations. One test interrupts a 4,096-entry UTF-8
listing and verifies every name on retry. Others pause workers during upload,
read and publication, check same-target, parent and sibling operations, and
run 16 simulated stop/start cycles across idle control, pending accept,
stalled receive and stalled send. The listener join is simulated, including
a timeout followed by a cleanup retry.
The buffer sweep reports write counts for 8 MiB in 8 KiB receives.

On a Vita, validate timeout behavior for active and passive setup, stop during
idle and active sessions, storage-full and power-loss recovery, real media
rename and exclusive-create semantics, and repeated 1/2/4-worker transfers with
independent hashes. Compare file rates, bandwidth, memory and latency across
buffer sizes on the same console before tuning the default.
