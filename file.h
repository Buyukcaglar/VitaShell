/*
  VitaShell
  Copyright (C) 2015-2018, TheFloW

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef __FILE_H__
#define __FILE_H__

#define SCE_ERROR_ERRNO_EEXIST 0x80010011
#define SCE_ERROR_ERRNO_ENODEV 0x80010013

#define MAX_PATH_LENGTH 1024
#define MAX_NAME_LENGTH 256
#define MAX_SHORT_NAME_LENGTH 64
#define MAX_MOUNT_POINT_LENGTH 16

#define DIRECTORY_SIZE (4 * 1024)
#define TRANSFER_SIZE (128 * 1024)

#define SYMLINK_HEADER_SIZE 4
#define SYMLINK_MAX_SIZE  (SYMLINK_HEADER_SIZE + MAX_PATH_LENGTH)
#define SYMLINK_EXT "lnk"
extern const char symlink_header_bytes[SYMLINK_HEADER_SIZE];


enum FileTypes {
  FILE_TYPE_UNKNOWN,
  FILE_TYPE_ARCHIVE,
  FILE_TYPE_BMP,
  FILE_TYPE_INI,
  FILE_TYPE_JPEG,
  FILE_TYPE_MP3,
  FILE_TYPE_MP4,
  FILE_TYPE_OGG,
  FILE_TYPE_PNG,
  FILE_TYPE_PSP2DMP,
  FILE_TYPE_SFO,
  FILE_TYPE_TXT,
  FILE_TYPE_VPK,
  FILE_TYPE_XML,
};

enum FileSortFlags {
  SORT_NONE,
  SORT_BY_NAME,
  SORT_BY_SIZE,
  SORT_BY_DATE,
};

enum FileMoveFlags {
  MOVE_INTEGRATE  = 0x1, // Integrate directories
  MOVE_REPLACE    = 0x2, // Replace files
};

typedef struct {
  int to_file; // 1: to file, 0: to directory
  char *target_path;
  int target_path_length;
} Symlink;

typedef struct {
  uint64_t *value;
  uint64_t max;
  void (* SetProgress)(uint64_t value, uint64_t max);
  int (* cancelHandler)();
} FileProcessParam;

typedef struct FileListEntry {
  struct FileListEntry *next;
  struct FileListEntry *previous;
  char *name;
  int name_length;
  int is_folder;
  int type;
  int is_symlink;
  Symlink *symlink;
  SceOff size;
  SceOff size2;
  SceDateTime ctime;
  SceDateTime mtime;
  SceDateTime atime;
} FileListEntry;

typedef struct {
  FileListEntry *head;
  FileListEntry *tail;
  int length;
  char path[MAX_PATH_LENGTH];
  int files;
  int folders;
  int is_in_archive;
} FileList;

/*
  Staged publication.

  Copies, extractions and downloads never open an existing file for writing. The data goes
  to an exclusive temporary file next to the destination ("<name>.vs-new-N", created with
  O_EXCL), every write must be accepted in full, the close must succeed and the temporary
  file must have exactly the accepted size. Only then is it published:
  - no destination yet: one rename;
  - an existing file: it is renamed to "<name>.vs-old-N", the new file is renamed into
    place and the old one removed. If the second rename fails the old file is renamed back.
    Should that fail too, both files are kept and VITASHELL_ERROR_PUBLISH_ROLLBACK_FAILED
    is returned; a failed removal of the old copy is VITASHELL_ERROR_PUBLISH_CLEANUP_FAILED
    (the new data is in place, the old copy is kept);
  - an existing folder of that name is never replaced (VITASHELL_ERROR_DST_COLLISION).
  On any failure or cancellation only the temporary file is removed, so a destination this
  operation did not create is never truncated or removed.

  STAGE_DIRECT_OWNED is for a destination folder the caller has just created and owns (the
  installer's fresh stage, removed as a whole on failure): the final name is created
  directly, exclusively, and removed on failure. It is never used for a folder that existed.
*/
#ifndef SCE_ERROR_ERRNO_ENOENT
#define SCE_ERROR_ERRNO_ENOENT 0x80010002
#endif

#include "vitashell_error.h"

// Some units (audio/) include this header without main.h
#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#endif

enum StagedFileModes {
  STAGE_ALWAYS       = 0,
  STAGE_DIRECT_OWNED = 1,
};

#define STAGE_NAME_ATTEMPTS 16

typedef struct {
  SceUID fd;
  int direct;
  SceOff written; // bytes accepted by sceIoWrite()
  char dst[MAX_PATH_LENGTH];
  char tmp[MAX_PATH_LENGTH];
} StagedFile;

// sceIoWrite() may accept less than it was given: write the rest too. A write that makes no
// progress fails instead of being retried forever.
static inline int fileWriteFully(SceUID fd, const void *buf, int size) {
  const char *p = (const char *)buf;

  while (size > 0) {
    int written = sceIoWrite(fd, p, size);
    if (written < 0)
      return written;
    if (written == 0 || written > size)
      return VITASHELL_ERROR_WRITE_NO_PROGRESS;
    p += written;
    size -= written;
  }

  return 0;
}

// A vacant "<path><suffix>N" (checked with getstat; the rename onto it fails if that changes)
static inline int fileVacantName(const char *path, const char *suffix, char *out) {
  int i;
  for (i = 0; i < STAGE_NAME_ATTEMPTS; i++) {
    int n = snprintf(out, MAX_PATH_LENGTH, "%s%s%d", path, suffix, i);
    if (n < 0 || n >= MAX_PATH_LENGTH)
      return VITASHELL_ERROR_PATH_TOO_LONG;

    SceIoStat stat;
    int res = sceIoGetstat(out, &stat);
    if (res == (int)SCE_ERROR_ERRNO_ENOENT)
      return 0;
    if (res < 0)
      return res;
  }

  return VITASHELL_ERROR_NO_VACANT_NAME;
}

// Puts src in place of the existing file dst (rules above). src_is_temp: src belongs to this
// operation and is removed when nothing was changed; otherwise (a user's file being moved)
// src is never removed.
static inline int fileReplaceByRename(const char *src, const char *dst, int src_is_temp) {
  char bak[MAX_PATH_LENGTH];
  SceIoStat stat;
  int res = sceIoGetstat(dst, &stat);

  if (res == (int)SCE_ERROR_ERRNO_ENOENT) {
    // Gone in the meantime: nothing to replace
    res = sceIoRename(src, dst);
    if (res >= 0)
      return 0;
    goto FAIL;
  }

  if (res < 0)
    goto FAIL;

  if (SCE_S_ISDIR(stat.st_mode)) {
    res = VITASHELL_ERROR_DST_COLLISION;
    goto FAIL;
  }

  res = fileVacantName(dst, ".vs-old-", bak);
  if (res < 0)
    goto FAIL;

  res = sceIoRename(dst, bak);
  if (res < 0)
    goto FAIL;

  res = sceIoRename(src, dst);
  if (res < 0) {
    if (sceIoRename(bak, dst) < 0)
      return VITASHELL_ERROR_PUBLISH_ROLLBACK_FAILED; // both kept: src and bak
    goto FAIL;
  }

  if (sceIoRemove(bak) < 0)
    return VITASHELL_ERROR_PUBLISH_CLEANUP_FAILED;

  return 0;

FAIL:
  if (src_is_temp)
    sceIoRemove(src);
  return res;
}

static inline int stagedFileOpen(StagedFile *f, const char *dst, int mode) {
  f->fd = -1;
  f->direct = 0;
  f->written = 0;
  f->tmp[0] = '\0';

  int n = snprintf(f->dst, MAX_PATH_LENGTH, "%s", dst);
  if (n < 0 || n >= MAX_PATH_LENGTH)
    return VITASHELL_ERROR_PATH_TOO_LONG;

  if (mode == STAGE_DIRECT_OWNED) {
    f->fd = sceIoOpen(dst, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_EXCL, 0777);
    if (f->fd < 0)
      return f->fd;
    f->direct = 1;
    return 0;
  }

  int i;
  for (i = 0; i < STAGE_NAME_ATTEMPTS; i++) {
    n = snprintf(f->tmp, MAX_PATH_LENGTH, "%s.vs-new-%d", dst, i);
    if (n < 0 || n >= MAX_PATH_LENGTH) {
      f->tmp[0] = '\0';
      return VITASHELL_ERROR_PATH_TOO_LONG;
    }

    f->fd = sceIoOpen(f->tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_EXCL | SCE_O_TRUNC, 0777);
    if (f->fd >= 0)
      return 0;
    if (f->fd != (int)SCE_ERROR_ERRNO_EEXIST) {
      int res = f->fd;
      f->tmp[0] = '\0';
      return res;
    }
  }

  f->fd = -1;
  f->tmp[0] = '\0';
  return VITASHELL_ERROR_NO_VACANT_NAME;
}

static inline int stagedFileWrite(StagedFile *f, const void *buf, int size) {
  int res = fileWriteFully(f->fd, buf, size);
  if (res < 0)
    return res;
  f->written += size;
  return 0;
}

// Close and remove only what this operation created
static inline void stagedFileAbort(StagedFile *f) {
  if (f->fd >= 0)
    sceIoClose(f->fd);
  f->fd = -1;

  if (f->direct)
    sceIoRemove(f->dst);
  else if (f->tmp[0])
    sceIoRemove(f->tmp);
  f->tmp[0] = '\0';
  f->direct = 0;
}

// Close, verify (size == accepted bytes == expected, if expected >= 0) and publish
static inline int stagedFileCommit(StagedFile *f, SceOff expected) {
  const char *own = f->direct ? f->dst : f->tmp;

  int res = sceIoClose(f->fd);
  f->fd = -1;
  if (res < 0)
    goto FAIL;

  SceIoStat stat;
  res = sceIoGetstat(own, &stat);
  if (res < 0)
    goto FAIL;

  if (stat.st_size != f->written || (expected >= 0 && f->written != expected)) {
    res = VITASHELL_ERROR_VERIFY_FAILED;
    goto FAIL;
  }

  if (f->direct) {
    f->direct = 0;
    return 0;
  }

  res = sceIoRename(f->tmp, f->dst);
  if (res == (int)SCE_ERROR_ERRNO_EEXIST)
    res = fileReplaceByRename(f->tmp, f->dst, 1);
  else if (res < 0)
    sceIoRemove(f->tmp);

  f->tmp[0] = '\0';
  return res < 0 ? res : 0;

FAIL:
  stagedFileAbort(f);
  return res;
}

int allocateReadFile(const char *file, void **buffer);
int ReadFile(const char *file, void *buf, int size);
int WriteFile(const char *file, const void *buf, int size);

int checkFileExist(const char *file);
int checkFolderExist(const char *folder);


char * getBaseDirectory(const char *path);
char * getFilename(const char *path);

// Adds `size` bytes, rounded up to whole `unit`-byte clusters, to *bytes
static inline int addAllocatedSize(uint64_t *bytes, int64_t size, uint32_t unit) {
  if (size < 0 || unit == 0 || (uint64_t)size > UINT64_MAX - (unit - 1))
    return VITASHELL_ERROR_SIZE_OVERFLOW;
  uint64_t add = ((uint64_t)size + unit - 1) / unit * unit;
  if (*bytes + add < *bytes)
    return VITASHELL_ERROR_SIZE_OVERFLOW;
  *bytes += add;
  return 0;
}

int getFileSize(const char *file);
int getFileSha1(const char *file, uint8_t *pSha1Out, FileProcessParam *param);
int getPathInfo(const char *path, uint64_t *size, uint32_t *folders, uint32_t *files, int (* handler)(const char *path));
int getPathInfoAllocated(const char *path, uint32_t unit, uint64_t *allocated, uint64_t *size,
                         uint32_t *folders, uint32_t *files, int (* handler)(const char *path));
int removePath(const char *path, FileProcessParam *param);
int copyFile(const char *src_path, const char *dst_path, FileProcessParam *param);
int copyPath(const char *src_path, const char *dst_path, FileProcessParam *param);
int movePath(const char *src_path, const char *dst_path, int flags, FileProcessParam *param);
int movePathAcrossVolumes(const char *src_path, const char *dst_path, FileProcessParam *param);

int getFileType(const char *file);

int getNumberOfDevices();
char **getDevices();

FileListEntry *fileListCopyEntry(FileListEntry *src);
FileListEntry *fileListFindEntry(FileList *list, const char *name);
FileListEntry *fileListGetNthEntry(FileList *list, int n);
int fileListGetNumberByName(FileList *list, const char *name);

void fileListAddEntry(FileList *list, FileListEntry *entry, int sort);
int fileListRemoveEntry(FileList *list, FileListEntry *entry);
int fileListRemoveEntryByName(FileList *list, const char *name);

void fileListEmpty(FileList *list);

int fileListGetEntries(FileList *list, const char *path, int sort);

int resolveSimLink(Symlink* symlink, const char *target);
int createSymLink(const char *source_location, const char *target);

#endif
