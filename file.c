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

#include "main.h"
#include "browser.h"
#include "init.h"
#include "archive.h"
#include "file.h"
#include "utils.h"
#include "sha1.h"
#include "strnatcmp.h"

static char *devices[] = {
    "gro0:",
    "grw0:",
    "imc0:",
    "os0:",
    "pd0:",
    "sa0:",
    "sd0:",
    "tm0:",
    "ud0:",
    "uma0:",
    "ur0:",
    "ux0:",
    "vd0:",
    "vs0:",
    "xmc0:",
    "host0:",
};

#define N_DEVICES (sizeof(devices) / sizeof(char **))

const char symlink_header_bytes[SYMLINK_HEADER_SIZE] = {0xF1, 0x1E, 0x00, 0x00};

int allocateReadFile(const char *file, void **buffer) {
  SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0)
    return fd;

  int size = sceIoLseek32(fd, 0, SCE_SEEK_END);
  sceIoLseek32(fd, 0, SCE_SEEK_SET);

  *buffer = malloc(size);
  if (!*buffer) {
    sceIoClose(fd);
    return VITASHELL_ERROR_NO_MEMORY;
  }

  int read = sceIoRead(fd, *buffer, size);
  sceIoClose(fd);

  return read;
}

int ReadFile(const char *file, void *buf, int size) {
  SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0)
    return fd;

  int read = sceIoRead(fd, buf, size);

  sceIoClose(fd);
  return read;
}

int WriteFile(const char *file, const void *buf, int size) {
  SceUID fd = sceIoOpen(file, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
  if (fd < 0)
    return fd;

  int written = sceIoWrite(fd, buf, size);

  sceIoClose(fd);
  return written;
}

int getFileSize(const char *file) {
  SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0)
    return fd;

  int fileSize = sceIoLseek(fd, 0, SCE_SEEK_END);

  sceIoClose(fd);
  return fileSize;
}

int checkFileExist(const char *file) {
  SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0)
    return 0;

  sceIoClose(fd);
  return 1;
}

int checkFolderExist(const char *folder) {
  SceUID dfd = sceIoDopen(folder);
  if (dfd < 0)
    return 0;

  sceIoDclose(dfd);
  return 1;
}

int getFileSha1(const char *file, uint8_t *pSha1Out, FileProcessParam *param) {
  // Set up SHA1 context
  SHA1_CTX ctx;
  sha1_init(&ctx);

  // Open the file to read, else return the error
  SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0)
    return fd;

  // Open up the buffer for copying data into
  void *buf = memalign(4096, TRANSFER_SIZE);

  // Actually take the SHA1 sum
  while (1) {
    int read = sceIoRead(fd, buf, TRANSFER_SIZE);

    if (read < 0) {
      free(buf);
      sceIoClose(fd);
      return read;
    }

    if (read == 0)
      break;

    sha1_update(&ctx, buf, read);

    if (param) {
      // Defined in io_process.c, check to make sure pointer isn't null before incrementing
      if (param->value)
        (*param->value)++; // Note: Max value is filesize/TRANSFER_SIZE

      if (param->SetProgress)
        param->SetProgress(param->value ? *param->value : 0, param->max);

      // Check to see if param->cancelHandler exists, if so call it and free memory if canceled
      if (param->cancelHandler && param->cancelHandler()) {
        free(buf);
        sceIoClose(fd);
        return 0;
      }

      // This is CPU intensive so the progress bar won't refresh unless we sleep
      // DIALOG_WAIT seemed too long for this application
      // so I set it to 1/2 of a second every 8192 TRANSFER_SIZE blocks
      if ((*param->value) % 8192 == 0)
        sceKernelDelayThread(500000);
    }
  }

  // Final iteration of SHA1 sum, dump final value into pSha1Out buffer
  sha1_final(&ctx, pSha1Out);

  // Free up file buffer
  free(buf);

  // Close file proper
  sceIoClose(fd);
  return 1;
}

/*
  Checked file operations.

  Every folder enumeration treats a negative sceIoDread() result as an error (not as the end
  of the folder), every allocation and joined path is checked, every read and close is
  checked and writes go through staged publication (file.h), so a short or failed write, a
  failed close or a cancellation never leaves a truncated destination or destroys an
  existing one. Progress counts bytes the destination accepted.
*/

// path + "/" + name into out (MAX_PATH_LENGTH bytes); name "" gives path itself
static int joinPath(char *out, const char *path, const char *name) {
  int n;
  if (!name[0])
    n = snprintf(out, MAX_PATH_LENGTH, "%s", path);
  else
    n = snprintf(out, MAX_PATH_LENGTH, "%s%s%s", path, hasEndSlash(path) ? "" : "/", name);
  if (n < 0 || n >= MAX_PATH_LENGTH)
    return VITASHELL_ERROR_PATH_TOO_LONG;
  return 0;
}

// sceIoGetstat() of a path that may end with a slash (folder entries do)
static int statPath(const char *path, SceIoStat *stat) {
  char p[MAX_PATH_LENGTH];
  int n = snprintf(p, sizeof(p), "%s", path);
  if (n < 0 || n >= (int)sizeof(p))
    return VITASHELL_ERROR_PATH_TOO_LONG;
  if (n > 1 && p[n - 1] == '/' && p[n - 2] != ':')
    p[n - 1] = '\0';
  memset(stat, 0, sizeof(SceIoStat));
  return sceIoGetstat(p, stat);
}

// Adds to the progress. Returns 1 if the user cancelled.
static int fileProgress(FileProcessParam *param, uint64_t add) {
  if (!param)
    return 0;

  if (param->value)
    (*param->value) += add;

  if (param->SetProgress)
    param->SetProgress(param->value ? *param->value : 0, param->max);

  return param->cancelHandler && param->cancelHandler();
}

// Like getPathInfo(); also adds to *allocated (if not NULL) the bytes the tree takes when every file
// occupies whole `unit`-byte clusters and every folder at least one
int getPathInfoAllocated(const char *path, uint32_t unit, uint64_t *allocated, uint64_t *size,
                         uint32_t *folders, uint32_t *files, int (* handler)(const char *path)) {
  SceUID dfd = sceIoDopen(path);
  if (dfd >= 0) {
    char *new_path = malloc(MAX_PATH_LENGTH);
    if (!new_path) {
      sceIoDclose(dfd);
      return VITASHELL_ERROR_NO_MEMORY;
    }

    int res = 0, ret = 1;

    while (1) {
      SceIoDirent dir;
      memset(&dir, 0, sizeof(SceIoDirent));

      res = sceIoDread(dfd, &dir);
      if (res <= 0)
        break;

      ret = joinPath(new_path, path, dir.d_name);
      if (ret < 0)
        break;
      ret = 1;

      if (handler && handler(new_path))
        continue;

      if (SCE_S_ISDIR(dir.d_stat.st_mode)) {
        ret = getPathInfoAllocated(new_path, unit, allocated, size, folders, files, handler);
        if (ret <= 0)
          break;
      } else {
        if (size)
          (*size) += dir.d_stat.st_size;

        if (allocated) {
          ret = addAllocatedSize(allocated, dir.d_stat.st_size, unit);
          if (ret < 0)
            break;
          ret = 1;
        }

        if (files)
          (*files)++;
      }
    }

    free(new_path);
    sceIoDclose(dfd);

    if (res < 0)
      return res; // An unreadable folder is an error, not its end
    if (ret <= 0)
      return ret;

    if (folders)
      (*folders)++;

    if (allocated) {
      ret = addAllocatedSize(allocated, unit, unit);
      if (ret < 0)
        return ret;
    }
  } else {
    if (handler && handler(path))
      return 1;

    if (size || allocated) {
      SceIoStat stat;
      memset(&stat, 0, sizeof(SceIoStat));

      int res = sceIoGetstat(path, &stat);
      if (res < 0)
        return res;

      if (size)
        (*size) += stat.st_size;

      if (allocated) {
        res = addAllocatedSize(allocated, stat.st_size, unit);
        if (res < 0)
          return res;
      }
    }

    if (files)
      (*files)++;
  }

  return 1;
}

int getPathInfo(const char *path, uint64_t *size, uint32_t *folders,
                uint32_t *files, int (* handler)(const char *path)) {
  return getPathInfoAllocated(path, 1, NULL, size, folders, files, handler);
}

int removePath(const char *path, FileProcessParam *param) {
  SceUID dfd = sceIoDopen(path);
  if (dfd >= 0) {
    char *new_path = malloc(MAX_PATH_LENGTH);
    if (!new_path) {
      sceIoDclose(dfd);
      return VITASHELL_ERROR_NO_MEMORY;
    }

    int res = 0, ret = 1;

    while (1) {
      SceIoDirent dir;
      memset(&dir, 0, sizeof(SceIoDirent));

      res = sceIoDread(dfd, &dir);
      if (res <= 0)
        break;

      ret = joinPath(new_path, path, dir.d_name);
      if (ret < 0)
        break;

      if (SCE_S_ISDIR(dir.d_stat.st_mode)) {
        ret = removePath(new_path, param);
        if (ret <= 0)
          break;
      } else {
        ret = sceIoRemove(new_path);
        if (ret < 0)
          break;

        ret = 1;
        if (fileProgress(param, 1)) {
          ret = 0;
          break;
        }
      }
    }

    free(new_path);
    sceIoDclose(dfd);

    if (res < 0)
      return res;
    if (ret <= 0)
      return ret;

    ret = sceIoRmdir(path);
    if (ret < 0)
      return ret;

    if (fileProgress(param, 1))
      return 0;
  } else {
    int ret = sceIoRemove(path);
    if (ret < 0)
      return ret;

    if (fileProgress(param, 1))
      return 0;
  }

  return 1;
}

static int checkSrcDst(const char *src_path, const char *dst_path) {
  // The source and destination paths are identical
  if (strcasecmp(src_path, dst_path) == 0)
    return VITASHELL_ERROR_SRC_AND_DST_IDENTICAL;

  // The destination is a subfolder of the source folder
  int len = strlen(src_path);
  if (strncasecmp(src_path, dst_path, len) == 0 && (dst_path[len] == '/' || dst_path[len - 1] == '/'))
    return VITASHELL_ERROR_DST_IS_SUBFOLDER_OF_SRC;

  return 0;
}

/*
  Collision check before anything is written: every source entry whose destination already
  exists must be of the same type (a file over a file is replaced, a folder into a folder is
  merged). A file and a folder of the same name are rejected here, not halfway through.
*/
static int checkCopyCollisions(const char *src_path, const char *dst_path) {
  SceIoStat src_stat, dst_stat;

  int res = statPath(src_path, &src_stat);
  if (res < 0)
    return res;

  res = statPath(dst_path, &dst_stat);
  if (res == (int)SCE_ERROR_ERRNO_ENOENT)
    return 1; // Nothing below it exists either
  if (res < 0)
    return res;

  int src_is_dir = SCE_S_ISDIR(src_stat.st_mode);
  if (src_is_dir != SCE_S_ISDIR(dst_stat.st_mode))
    return VITASHELL_ERROR_DST_COLLISION;

  if (!src_is_dir)
    return 1;

  SceUID dfd = sceIoDopen(src_path);
  if (dfd < 0)
    return dfd;

  char *new_src_path = malloc(MAX_PATH_LENGTH);
  char *new_dst_path = malloc(MAX_PATH_LENGTH);
  int ret = 1;

  if (!new_src_path || !new_dst_path)
    ret = VITASHELL_ERROR_NO_MEMORY;

  while (ret > 0) {
    SceIoDirent dir;
    memset(&dir, 0, sizeof(SceIoDirent));

    res = sceIoDread(dfd, &dir);
    if (res < 0)
      ret = res;
    if (res <= 0)
      break;

    ret = joinPath(new_src_path, src_path, dir.d_name);
    if (ret >= 0)
      ret = joinPath(new_dst_path, dst_path, dir.d_name);
    if (ret >= 0)
      ret = checkCopyCollisions(new_src_path, new_dst_path);
  }

  free(new_dst_path);
  free(new_src_path);
  sceIoDclose(dfd);

  return ret;
}

// Copies one file through staged publication. sha1/size_out (optional) describe the bytes
// that were read and accepted. The source must keep the size it had when it was opened.
static int copyFileChecked(const char *src_path, const char *dst_path, FileProcessParam *param,
                           uint8_t *sha1, SceOff *size_out) {
  SceUID fdsrc = sceIoOpen(src_path, SCE_O_RDONLY, 0);
  if (fdsrc < 0)
    return fdsrc;

  SceIoStat stat;
  memset(&stat, 0, sizeof(SceIoStat));
  int res = sceIoGetstatByFd(fdsrc, &stat);
  if (res < 0) {
    sceIoClose(fdsrc);
    return res;
  }

  void *buf = memalign(4096, TRANSFER_SIZE);
  if (!buf) {
    sceIoClose(fdsrc);
    return VITASHELL_ERROR_NO_MEMORY;
  }

  StagedFile *dst = malloc(sizeof(StagedFile));
  if (!dst) {
    free(buf);
    sceIoClose(fdsrc);
    return VITASHELL_ERROR_NO_MEMORY;
  }

  res = stagedFileOpen(dst, dst_path, STAGE_ALWAYS);
  if (res < 0) {
    free(dst);
    free(buf);
    sceIoClose(fdsrc);
    return res;
  }

  SHA1_CTX ctx;
  sha1_init(&ctx);

  while (1) {
    int read = sceIoRead(fdsrc, buf, TRANSFER_SIZE);
    if (read < 0) {
      res = read;
      goto FAIL;
    }

    if (read == 0)
      break;

    res = stagedFileWrite(dst, buf, read);
    if (res < 0)
      goto FAIL;

    sha1_update(&ctx, buf, read);

    if (fileProgress(param, read)) {
      res = 0;
      goto FAIL;
    }
  }

  // A file that grew or shrank while it was copied is not a copy of anything
  if (dst->written != stat.st_size) {
    res = VITASHELL_ERROR_SOURCE_CHANGED;
    goto FAIL;
  }

  // Inherit file stat (timestamps and mode only; a failure here loses no data)
  sceIoChstatByFd(dst->fd, &stat, 0x3B);

  res = sceIoClose(fdsrc);
  fdsrc = -1;
  if (res < 0)
    goto FAIL;

  SceOff written = dst->written;
  res = stagedFileCommit(dst, written);
  free(dst);
  free(buf);
  if (res < 0)
    return res;

  if (sha1)
    sha1_final(&ctx, sha1);
  if (size_out)
    *size_out = written;

  return 1;

FAIL:
  stagedFileAbort(dst);
  free(dst);
  free(buf);
  if (fdsrc >= 0)
    sceIoClose(fdsrc);
  return res;
}

// SHA-1 and size of a file, every read checked
static int hashFile(const char *path, uint8_t *sha1, SceOff *size) {
  SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
  if (fd < 0)
    return fd;

  void *buf = memalign(4096, TRANSFER_SIZE);
  if (!buf) {
    sceIoClose(fd);
    return VITASHELL_ERROR_NO_MEMORY;
  }

  SHA1_CTX ctx;
  sha1_init(&ctx);
  *size = 0;

  int res = 0;
  while (1) {
    int read = sceIoRead(fd, buf, TRANSFER_SIZE);
    if (read <= 0) {
      res = read;
      break;
    }
    sha1_update(&ctx, buf, read);
    *size += read;
  }

  free(buf);
  int close_res = sceIoClose(fd);
  if (res < 0)
    return res;
  if (close_res < 0)
    return close_res;

  sha1_final(&ctx, sha1);
  return 0;
}

int copyFile(const char *src_path, const char *dst_path, FileProcessParam *param) {
  int res = checkSrcDst(src_path, dst_path);
  if (res < 0)
    return res;

  res = checkCopyCollisions(src_path, dst_path);
  if (res < 0)
    return res;

  return copyFileChecked(src_path, dst_path, param, NULL, NULL);
}

// Creates dst_path as a folder, or accepts an existing folder (never a file of that name)
static int makeFolderLike(const char *dst_path, SceIoStat *stat) {
  int ret = sceIoMkdir(dst_path, stat->st_mode & 0xFFF);
  if (ret == (int)SCE_ERROR_ERRNO_EEXIST) {
    SceIoStat dst_stat;
    ret = statPath(dst_path, &dst_stat);
    if (ret < 0)
      return ret;
    if (!SCE_S_ISDIR(dst_stat.st_mode))
      return VITASHELL_ERROR_DST_COLLISION;
    sceIoChstat(dst_path, stat, 0x3B);
    return 0;
  }

  return ret;
}

static int copyPathChecked(const char *src_path, const char *dst_path, FileProcessParam *param) {
  SceUID dfd = sceIoDopen(src_path);
  if (dfd < 0)
    return copyFileChecked(src_path, dst_path, param, NULL, NULL);

  // Folder mode and times (by path: a folder descriptor does not reliably give them)
  SceIoStat stat;
  int ret = statPath(src_path, &stat);
  if (ret < 0) {
    sceIoDclose(dfd);
    return ret;
  }

  stat.st_mode |= SCE_S_IWUSR;

  ret = makeFolderLike(dst_path, &stat);
  if (ret < 0) {
    sceIoDclose(dfd);
    return ret;
  }

  if (fileProgress(param, DIRECTORY_SIZE)) {
    sceIoDclose(dfd);
    return 0;
  }

  char *new_src_path = malloc(MAX_PATH_LENGTH);
  char *new_dst_path = malloc(MAX_PATH_LENGTH);
  ret = (new_src_path && new_dst_path) ? 1 : VITASHELL_ERROR_NO_MEMORY;

  while (ret > 0) {
    SceIoDirent dir;
    memset(&dir, 0, sizeof(SceIoDirent));

    int res = sceIoDread(dfd, &dir);
    if (res < 0)
      ret = res; // An unreadable folder is an error, not its end
    if (res <= 0)
      break;

    ret = joinPath(new_src_path, src_path, dir.d_name);
    if (ret >= 0)
      ret = joinPath(new_dst_path, dst_path, dir.d_name);
    if (ret < 0)
      break;

    if (SCE_S_ISDIR(dir.d_stat.st_mode))
      ret = copyPathChecked(new_src_path, new_dst_path, param);
    else
      ret = copyFileChecked(new_src_path, new_dst_path, param, NULL, NULL);
  }

  free(new_dst_path);
  free(new_src_path);
  sceIoDclose(dfd);

  return ret;
}

int copyPath(const char *src_path, const char *dst_path, FileProcessParam *param) {
  int res = checkSrcDst(src_path, dst_path);
  if (res < 0)
    return res;

  res = checkCopyCollisions(src_path, dst_path);
  if (res < 0)
    return res;

  return copyPathChecked(src_path, dst_path, param);
}

// Names in a folder, read completely before anything in it changes
typedef struct {
  char **names;
  int *is_dir;
  int count, capacity;
} NameList;

static void nameListFree(NameList *list) {
  int i;
  for (i = 0; i < list->count; i++)
    free(list->names[i]);
  free(list->names);
  free(list->is_dir);
  memset(list, 0, sizeof(NameList));
}

static int nameListAdd(NameList *list, const char *name, int is_dir) {
  if (list->count == list->capacity) {
    int capacity = list->capacity ? list->capacity * 2 : 32;
    char **names = realloc(list->names, capacity * sizeof(char *));
    if (!names)
      return VITASHELL_ERROR_NO_MEMORY;
    list->names = names;
    int *dirs = realloc(list->is_dir, capacity * sizeof(int));
    if (!dirs)
      return VITASHELL_ERROR_NO_MEMORY;
    list->is_dir = dirs;
    list->capacity = capacity;
  }

  char *copy = malloc(strlen(name) + 1);
  if (!copy)
    return VITASHELL_ERROR_NO_MEMORY;
  strcpy(copy, name);

  list->names[list->count] = copy;
  list->is_dir[list->count] = is_dir;
  list->count++;
  return 0;
}

static int readFolderNames(const char *path, NameList *list) {
  memset(list, 0, sizeof(NameList));

  SceUID dfd = sceIoDopen(path);
  if (dfd < 0)
    return dfd;

  int ret = 0;
  while (1) {
    SceIoDirent dir;
    memset(&dir, 0, sizeof(SceIoDirent));

    int res = sceIoDread(dfd, &dir);
    if (res < 0)
      ret = res;
    if (res <= 0)
      break;

    ret = nameListAdd(list, dir.d_name, SCE_S_ISDIR(dir.d_stat.st_mode));
    if (ret < 0)
      break;
  }

  sceIoDclose(dfd);

  if (ret < 0)
    nameListFree(list);
  return ret;
}

/*
  Move on one partition: rename. With MOVE_REPLACE an existing file is replaced through a
  backup rename (fileReplaceByRename: the old file is never removed before the new one is in
  place). With MOVE_INTEGRATE an existing folder receives the source's children; the source
  folder is removed last, and if that fails (for example a new child appeared) the result is
  VITASHELL_ERROR_MOVE_PARTIAL_REMOVAL. Any other rename error is returned as is.
*/
int movePath(const char *src_path, const char *dst_path, int flags, FileProcessParam *param) {
  int res = checkSrcDst(src_path, dst_path);
  if (res < 0)
    return res;

  res = sceIoRename(src_path, dst_path);
  if (res >= 0)
    return 1;

  if (res != (int)SCE_ERROR_ERRNO_EEXIST || !(flags & (MOVE_INTEGRATE | MOVE_REPLACE)))
    return res;

  // Src stat
  SceIoStat src_stat;
  res = statPath(src_path, &src_stat);
  if (res < 0)
    return res;

  // Dst stat
  SceIoStat dst_stat;
  res = statPath(dst_path, &dst_stat);
  if (res < 0)
    return res;

  // Is dir
  int src_is_dir = SCE_S_ISDIR(src_stat.st_mode);
  int dst_is_dir = SCE_S_ISDIR(dst_stat.st_mode);

  // One of them is a file and the other a directory, no replacement or integration possible
  if (src_is_dir != dst_is_dir)
    return VITASHELL_ERROR_INVALID_TYPE;

  // Replace file
  if (!src_is_dir) {
    if (!(flags & MOVE_REPLACE))
      return SCE_ERROR_ERRNO_EEXIST;

    res = fileReplaceByRename(src_path, dst_path, 0);
    return res < 0 ? res : 1;
  }

  // Integrate directory
  if (!(flags & MOVE_INTEGRATE))
    return SCE_ERROR_ERRNO_EEXIST;

  NameList list;
  res = readFolderNames(src_path, &list);
  if (res < 0)
    return res;

  char *new_src_path = malloc(MAX_PATH_LENGTH);
  char *new_dst_path = malloc(MAX_PATH_LENGTH);
  int ret = (new_src_path && new_dst_path) ? 1 : VITASHELL_ERROR_NO_MEMORY;

  int i;
  for (i = 0; ret > 0 && i < list.count; i++) {
    ret = joinPath(new_src_path, src_path, list.names[i]);
    if (ret >= 0)
      ret = joinPath(new_dst_path, dst_path, list.names[i]);
    if (ret >= 0)
      ret = movePath(new_src_path, new_dst_path, flags, param); // Recursive move
  }

  free(new_dst_path);
  free(new_src_path);
  nameListFree(&list);

  if (ret <= 0)
    return ret;

  // Integrated, now remove this directory
  if (sceIoRmdir(src_path) < 0)
    return VITASHELL_ERROR_MOVE_PARTIAL_REMOVAL;

  return 1;
}

/*
  Move between partitions: copy, verify, then remove only verified originals.

  1. The source tree is recorded completely (folders, including empty ones, and files);
     an unreadable folder, a failed allocation or a path that does not fit is an error.
  2. Collisions are checked before anything is written (checkCopyCollisions).
  3. Folders are created and files copied through staged publication; the SHA-1 and size
     of every file's accepted bytes are recorded.
  4. Every destination entry is checked: folders exist, files have the recorded size and
     SHA-1.
  5. The source is recorded again and must be exactly the same set of entries, every file
     with the same size and SHA-1. A new, missing or changed entry stops the move with both
     sides kept (VITASHELL_ERROR_SOURCE_CHANGED).
  6. Only the recorded files are removed, then the recorded folders, deepest first. A
     folder that cannot be removed (for example because a child appeared after step 5) or
     any other removal failure stops with VITASHELL_ERROR_MOVE_PARTIAL_REMOVAL: every
     remaining original is kept, and the destination is complete.
  Cancellation is honoured until removal starts; the source is then complete.
*/
typedef struct {
  char *rel;
  int is_dir;
  SceOff size;
  uint8_t sha1[20];
} MoveEntry;

typedef struct {
  MoveEntry *entries;
  int count, capacity;
} MoveManifest;

static void manifestFree(MoveManifest *m) {
  int i;
  for (i = 0; i < m->count; i++)
    free(m->entries[i].rel);
  free(m->entries);
  memset(m, 0, sizeof(MoveManifest));
}

static int manifestAdd(MoveManifest *m, const char *rel, int is_dir) {
  if (m->count == m->capacity) {
    int capacity = m->capacity ? m->capacity * 2 : 64;
    MoveEntry *entries = realloc(m->entries, capacity * sizeof(MoveEntry));
    if (!entries)
      return VITASHELL_ERROR_NO_MEMORY;
    m->entries = entries;
    m->capacity = capacity;
  }

  MoveEntry *e = &m->entries[m->count];
  memset(e, 0, sizeof(MoveEntry));
  e->rel = malloc(strlen(rel) + 1);
  if (!e->rel)
    return VITASHELL_ERROR_NO_MEMORY;
  strcpy(e->rel, rel);
  e->is_dir = is_dir;
  m->count++;
  return 0;
}

// Records root/rel and, for a folder, everything below it (pre-order: parents first)
static int manifestScan(MoveManifest *m, const char *root, const char *rel, int is_dir) {
  int res = manifestAdd(m, rel, is_dir);
  if (res < 0 || !is_dir)
    return res;

  char *path = malloc(MAX_PATH_LENGTH);
  char *child = malloc(MAX_PATH_LENGTH);
  NameList list;
  memset(&list, 0, sizeof(NameList));

  res = (path && child) ? joinPath(path, root, rel) : VITASHELL_ERROR_NO_MEMORY;
  if (res >= 0)
    res = readFolderNames(path, &list);

  int i;
  for (i = 0; res >= 0 && i < list.count; i++) {
    res = joinPath(child, rel, list.names[i]);
    if (res >= 0 && !rel[0]) {
      int n = snprintf(child, MAX_PATH_LENGTH, "%s", list.names[i]);
      if (n < 0 || n >= MAX_PATH_LENGTH)
        res = VITASHELL_ERROR_PATH_TOO_LONG;
    }
    if (res >= 0)
      res = manifestScan(m, root, child, list.is_dir[i]);
  }

  nameListFree(&list);
  free(child);
  free(path);
  return res;
}

int movePathAcrossVolumes(const char *src_path, const char *dst_path, FileProcessParam *param) {
  int res = checkSrcDst(src_path, dst_path);
  if (res < 0)
    return res;

  SceIoStat stat;
  res = statPath(src_path, &stat);
  if (res < 0)
    return res;

  res = checkCopyCollisions(src_path, dst_path);
  if (res < 0)
    return res;

  MoveManifest m, again;
  memset(&m, 0, sizeof(MoveManifest));
  memset(&again, 0, sizeof(MoveManifest));

  char *src = malloc(MAX_PATH_LENGTH);
  char *dst = malloc(MAX_PATH_LENGTH);
  if (!src || !dst) {
    res = VITASHELL_ERROR_NO_MEMORY;
    goto EXIT;
  }

  // 1. Record the source
  res = manifestScan(&m, src_path, "", SCE_S_ISDIR(stat.st_mode));
  if (res < 0)
    goto EXIT;

  // 3. Copy
  int i;
  for (i = 0; i < m.count; i++) {
    MoveEntry *e = &m.entries[i];
    res = joinPath(src, src_path, e->rel);
    if (res >= 0)
      res = joinPath(dst, dst_path, e->rel);
    if (res < 0)
      goto EXIT;

    if (e->is_dir) {
      SceIoStat dir_stat;
      res = statPath(src, &dir_stat);
      if (res < 0)
        goto EXIT;
      if (!SCE_S_ISDIR(dir_stat.st_mode)) {
        res = VITASHELL_ERROR_SOURCE_CHANGED;
        goto EXIT;
      }
      dir_stat.st_mode |= SCE_S_IWUSR;
      res = makeFolderLike(dst, &dir_stat);
      if (res < 0)
        goto EXIT;
      if (fileProgress(param, DIRECTORY_SIZE)) {
        res = 0;
        goto EXIT;
      }
    } else {
      res = copyFileChecked(src, dst, param, e->sha1, &e->size);
      if (res <= 0)
        goto EXIT;
    }
  }

  // 4. Verify the destination
  for (i = 0; i < m.count; i++) {
    MoveEntry *e = &m.entries[i];
    res = joinPath(dst, dst_path, e->rel);
    if (res < 0)
      goto EXIT;

    if (e->is_dir) {
      SceIoStat dir_stat;
      res = statPath(dst, &dir_stat);
      if (res < 0)
        goto EXIT;
      if (!SCE_S_ISDIR(dir_stat.st_mode)) {
        res = VITASHELL_ERROR_VERIFY_FAILED;
        goto EXIT;
      }
    } else {
      uint8_t sha1[20];
      SceOff size = 0;
      res = hashFile(dst, sha1, &size);
      if (res < 0)
        goto EXIT;
      if (size != e->size || memcmp(sha1, e->sha1, sizeof(sha1)) != 0) {
        res = VITASHELL_ERROR_VERIFY_FAILED;
        goto EXIT;
      }
    }
  }

  // 5. The source must be unchanged: same entries, same contents
  res = statPath(src_path, &stat);
  if (res < 0)
    goto EXIT;
  res = manifestScan(&again, src_path, "", SCE_S_ISDIR(stat.st_mode));
  if (res < 0)
    goto EXIT;

  if (again.count != m.count) {
    res = VITASHELL_ERROR_SOURCE_CHANGED;
    goto EXIT;
  }

  for (i = 0; i < m.count; i++) {
    MoveEntry *e = &m.entries[i];
    if (strcmp(e->rel, again.entries[i].rel) != 0 || e->is_dir != again.entries[i].is_dir) {
      res = VITASHELL_ERROR_SOURCE_CHANGED;
      goto EXIT;
    }

    if (!e->is_dir) {
      res = joinPath(src, src_path, e->rel);
      if (res < 0)
        goto EXIT;

      uint8_t sha1[20];
      SceOff size = 0;
      res = hashFile(src, sha1, &size);
      if (res < 0)
        goto EXIT;
      if (size != e->size || memcmp(sha1, e->sha1, sizeof(sha1)) != 0) {
        res = VITASHELL_ERROR_SOURCE_CHANGED;
        goto EXIT;
      }
    }
  }

  if (param && param->cancelHandler && param->cancelHandler()) {
    res = 0;
    goto EXIT;
  }

  // 6. Remove the verified originals: files, then folders deepest first
  for (i = 0; i < m.count; i++) {
    MoveEntry *e = &m.entries[i];
    if (e->is_dir)
      continue;
    res = joinPath(src, src_path, e->rel);
    if (res >= 0)
      res = sceIoRemove(src);
    if (res < 0) {
      res = VITASHELL_ERROR_MOVE_PARTIAL_REMOVAL;
      goto EXIT;
    }
    fileProgress(param, 1);
  }

  for (i = m.count - 1; i >= 0; i--) {
    MoveEntry *e = &m.entries[i];
    if (!e->is_dir)
      continue;
    res = joinPath(src, src_path, e->rel);
    if (res >= 0)
      res = sceIoRmdir(src);
    if (res < 0) {
      res = VITASHELL_ERROR_MOVE_PARTIAL_REMOVAL;
      goto EXIT;
    }
    fileProgress(param, 1);
  }

  res = 1;

EXIT:
  manifestFree(&again);
  manifestFree(&m);
  free(dst);
  free(src);
  return res;
}

typedef struct {
  char *extension;
  int type;
} ExtensionType;

static ExtensionType extension_types[] = {
  { ".7Z",       FILE_TYPE_ARCHIVE },
  { ".AR",       FILE_TYPE_ARCHIVE },
  { ".BMP",      FILE_TYPE_BMP },
  { ".BZ2",      FILE_TYPE_ARCHIVE },
  { ".CPIO",     FILE_TYPE_ARCHIVE },
  { ".GRZ",      FILE_TYPE_ARCHIVE },
  { ".GZ",       FILE_TYPE_ARCHIVE },
  { ".INI",      FILE_TYPE_INI },
  { ".ISO",      FILE_TYPE_ARCHIVE },
  { ".JPEG",     FILE_TYPE_JPEG },
  { ".JPG",      FILE_TYPE_JPEG },
  { ".LRZ",      FILE_TYPE_ARCHIVE },
  { ".LZ",       FILE_TYPE_ARCHIVE },
  { ".LZ4",      FILE_TYPE_ARCHIVE },
  { ".LZMA",     FILE_TYPE_ARCHIVE },
  { ".LZO",      FILE_TYPE_ARCHIVE },
  { ".MP3",      FILE_TYPE_MP3 },
  { ".MP4",      FILE_TYPE_MP4 },
  { ".MTREE",    FILE_TYPE_ARCHIVE },
  { ".OGG",      FILE_TYPE_OGG },
  { ".PNG",      FILE_TYPE_PNG },
  { ".PSARC",    FILE_TYPE_ARCHIVE },
  { ".PSP2ARC",  FILE_TYPE_ARCHIVE },
  { ".PSP2DMP",  FILE_TYPE_PSP2DMP },
  { ".RAR",      FILE_TYPE_ARCHIVE },
  { ".SFO",      FILE_TYPE_SFO },
  { ".SHAR",     FILE_TYPE_ARCHIVE },
  { ".TAR",      FILE_TYPE_ARCHIVE },
  { ".TAZ",      FILE_TYPE_ARCHIVE },
  { ".TBZ",      FILE_TYPE_ARCHIVE },
  { ".TBZ2",     FILE_TYPE_ARCHIVE },
  { ".TGZ",      FILE_TYPE_ARCHIVE },
  { ".TLZ",      FILE_TYPE_ARCHIVE },
  { ".TMP",      FILE_TYPE_PSP2DMP },
  { ".TXT",      FILE_TYPE_TXT },
  { ".TXZ",      FILE_TYPE_ARCHIVE },
  { ".TZ",       FILE_TYPE_ARCHIVE },
  { ".TZ2",      FILE_TYPE_ARCHIVE },
  { ".TZMA",     FILE_TYPE_ARCHIVE },
  { ".TZO",      FILE_TYPE_ARCHIVE },
  { ".TZST",     FILE_TYPE_ARCHIVE },
  { ".UU",       FILE_TYPE_ARCHIVE },
  { ".VPK",      FILE_TYPE_VPK },
  { ".WAR",      FILE_TYPE_ARCHIVE },
  { ".XAR",      FILE_TYPE_ARCHIVE },
  { ".XML",      FILE_TYPE_XML },
  { ".XZ",       FILE_TYPE_ARCHIVE },
  { ".Z",        FILE_TYPE_ARCHIVE },
  { ".ZIP",      FILE_TYPE_ARCHIVE },
  { ".ZST",      FILE_TYPE_ARCHIVE },
};

int getFileType(const char *file) {
  char *p = strrchr(file, '.');
  if (p) {
    int i;
    for (i = 0; i < (sizeof(extension_types) / sizeof(ExtensionType)); i++) {
      if (strcasecmp(p, extension_types[i].extension) == 0) {
        return extension_types[i].type;
      }
    }
  }

  return FILE_TYPE_UNKNOWN;
}

int getNumberOfDevices() {
  return N_DEVICES;
}

char **getDevices() {
  return devices;
}

FileListEntry *fileListCopyEntry(FileListEntry *src) {
  FileListEntry *dst = malloc(sizeof(FileListEntry));
  if (!dst)
    return NULL;

  memcpy(dst, src, sizeof(FileListEntry));
  dst->name = malloc(src->name_length + 1);
  strcpy(dst->name, src->name);
  return dst;
}

FileListEntry *fileListFindEntry(FileList *list, const char *name) {
  if (!list)
    return NULL;

  FileListEntry *entry = list->head;

  int name_length = strlen(name);

  while (entry) {
    if (entry->name_length == name_length && strcasecmp(entry->name, name) == 0)
      return entry;

    entry = entry->next;
  }

  return NULL;
}

FileListEntry *fileListGetNthEntry(FileList *list, int n) {
  if (!list)
    return NULL;

  FileListEntry *entry = list->head;

  while (n > 0 && entry) {
    n--;
    entry = entry->next;
  }

  if (n != 0)
    return NULL;

  return entry;
}

int fileListGetNumberByName(FileList *list, const char *name) {
  if (!list)
    return VITASHELL_ERROR_ILLEGAL_ADDR;

  FileListEntry *entry = list->head;

  int name_length = strlen(name);

  int n = 0;

  while (entry) {
    if (entry->name_length == name_length && strcasecmp(entry->name, name) == 0)
      return n;

    n++;
    entry = entry->next;
  }

  return VITASHELL_ERROR_NOT_FOUND;
}

void fileListAddEntry(FileList *list, FileListEntry *entry, int sort) {
  if (!list || !entry)
    return;

  entry->next = NULL;
  entry->previous = NULL;

  if (list->head == NULL) {
    list->head = entry;
    list->tail = entry;
  } else {
    if (sort != SORT_NONE) {
      FileListEntry *p = list->head;
      FileListEntry *previous = NULL;

      char entry_name[MAX_NAME_LENGTH];
      strcpy(entry_name, entry->name);
      removeEndSlash(entry_name);

      while (p) {
        char p_name[MAX_NAME_LENGTH];
        strcpy(p_name, p->name);
        removeEndSlash(p_name);

        // '..' is always at first
        if (strcmp(entry_name, "..") == 0)
          break;

        if (strcmp(p_name, "..") == 0) {
          previous = p;
          p = p->next;
          continue;
        }

        // Sort by type
        if (sort == SORT_BY_NAME) {
          // First folders then files
          if (entry->is_folder > p->is_folder)
            break;
        } else if (sort == SORT_BY_SIZE || sort == SORT_BY_DATE) {
          // First files then folders
          if (entry->is_folder < p->is_folder)
            break;
        }

        if (sort == SORT_BY_NAME) {
          // Sort by name within the same type
          if (entry->is_folder == p->is_folder) {
            if (strnatcasecmp(entry_name, p_name) < 0) {
              break;
            }
          }
        } else if (sort == SORT_BY_SIZE) {
          // Sort by name for folders
          if (entry->is_folder && p->is_folder) {
            if (strnatcasecmp(entry_name, p_name) < 0) {
              break;
            }
          } else if (!entry->is_folder && !p->is_folder) {
            // Sort by size for files
            if (entry->size > p->size)
              break;

            // Sort by name for files with the same size
            if (entry->size == p->size) {
              if (strnatcasecmp(entry_name, p_name) < 0) {
                break;
              }
            }
          }
        } else if (sort == SORT_BY_DATE) {
          if (entry->is_folder == p->is_folder) {
            SceRtcTick entry_tick, p_tick;
            sceRtcGetTick(&entry->mtime, &entry_tick);
            sceRtcGetTick(&p->mtime, &p_tick);

            // Sort by date within the same type
            if (entry_tick.tick > p_tick.tick)
              break;

            // Sort by name for files and folders with the same date
            if (entry_tick.tick == p_tick.tick) {
              if (strnatcasecmp(entry_name, p_name) < 0) {
                break;
              }
            }
          }
        }

        previous = p;
        p = p->next;
      }

      if (previous == NULL) { // Order: entry (new head) -> p (old head)
        entry->next = p;
        p->previous = entry;
        list->head = entry;
      } else if (previous->next == NULL) { // Order: p (old tail) -> entry (new tail)
        FileListEntry *tail = list->tail;
        tail->next = entry;
        entry->previous = tail;
        list->tail = entry;
      } else { // Order: previous -> entry -> p
        previous->next = entry;
        entry->previous = previous;
        entry->next = p;
        p->previous = entry;
      }
    } else {
      FileListEntry *tail = list->tail;
      tail->next = entry;
      entry->previous = tail;
      list->tail = entry;
    }
  }

  list->length++;
}

int fileListRemoveEntry(FileList *list, FileListEntry *entry) {
  if (!list || !entry)
    return 0;

  if (entry->previous) {
    entry->previous->next = entry->next;
  } else {
    list->head = entry->next;
  }

  if (entry->next) {
    entry->next->previous = entry->previous;
  } else {
    list->tail = entry->previous;
  }

  list->length--;
  free(entry->name);
  free(entry);

  if (list->length == 0) {
    list->head = NULL;
    list->tail = NULL;
  }

  return 1;
}

int fileListRemoveEntryByName(FileList *list, const char *name) {
  if (!list)
    return 0;

  FileListEntry *entry = list->head;
  FileListEntry *previous = NULL;

  int name_length = strlen(name);

  while (entry) {
    if (entry->name_length == name_length && strcasecmp(entry->name, name) == 0) {
      if (previous) {
        previous->next = entry->next;
      } else {
        list->head = entry->next;
      }

      if (list->tail == entry) {
        list->tail = previous;
      }

      list->length--;
      free(entry->name);
      free(entry);

      if (list->length == 0) {
        list->head = NULL;
        list->tail = NULL;
      }

      return 1;
    }

    previous = entry;
    entry = entry->next;
  }

  return 0;
}

void fileListEmpty(FileList *list) {
  if (!list)
    return;

  FileListEntry *entry = list->head;

  while (entry) {
    FileListEntry *next = entry->next;
    free(entry->name);
    free(entry);
    entry = next;
  }

  list->head = NULL;
  list->tail = NULL;
  list->length = 0;
  list->files = 0;
  list->folders = 0;
}

int fileListGetDeviceEntries(FileList *list) {
  if (!list)
    return VITASHELL_ERROR_ILLEGAL_ADDR;

  int i;
  for (i = 0; i < N_DEVICES; i++) {
    if (devices[i]) {
      if (is_safe_mode && strcmp(devices[i], "ux0:") != 0)
        continue;

      SceIoStat stat;
      memset(&stat, 0, sizeof(SceIoStat));
      if (sceIoGetstat(devices[i], &stat) >= 0) {
        FileListEntry *entry = malloc(sizeof(FileListEntry));
        if (entry) {
          entry->name_length = strlen(devices[i]);
          entry->name = malloc(entry->name_length + 1);
          strcpy(entry->name, devices[i]);
          entry->is_folder = 1;
          entry->type = FILE_TYPE_UNKNOWN;
          entry->is_symlink = 0;

          SceIoDevInfo info;
          memset(&info, 0, sizeof(SceIoDevInfo));
          int res = sceIoDevctl(entry->name, 0x3001, NULL, 0, &info, sizeof(SceIoDevInfo));
          if (res >= 0) {
            entry->size = info.free_size;
            entry->size2 = info.max_size;
          } else {
            if (strcmp(devices[i], "ux0:") == 0) {
              sceAppMgrGetDevInfo("ux0:", (uint64_t *)&entry->size2, (uint64_t *)&entry->size);
            } else {
              entry->size = 0;
              entry->size2 = 0;
            }
          }

          memcpy(&entry->ctime, (SceDateTime *) &stat.st_ctime, sizeof(SceDateTime));
          memcpy(&entry->mtime, (SceDateTime *) &stat.st_mtime, sizeof(SceDateTime));
          memcpy(&entry->atime, (SceDateTime *) &stat.st_atime, sizeof(SceDateTime));

          fileListAddEntry(list, entry, SORT_BY_NAME);

          list->folders++;
        }
      }
    }
  }

  return 0;
}

int fileListGetDirectoryEntries(FileList *list, const char *path, int sort) {
  if (!list)
    return VITASHELL_ERROR_ILLEGAL_ADDR;

  SceUID dfd = sceIoDopen(path);
  if (dfd < 0)
    return dfd;

  FileListEntry *entry = malloc(sizeof(FileListEntry));
  if (entry) {
    entry->name_length = strlen(DIR_UP);
    entry->name = malloc(entry->name_length + 1);
    strcpy(entry->name, DIR_UP);
    entry->is_folder = 1;
    entry->type = FILE_TYPE_UNKNOWN;
    entry->is_symlink = 0;
    fileListAddEntry(list, entry, sort);
  }

  int res = 0;

  do {
    SceIoDirent dir;
    memset(&dir, 0, sizeof(SceIoDirent));

    res = sceIoDread(dfd, &dir);
    if (res > 0) {
      FileListEntry *entry = malloc(sizeof(FileListEntry));
      if (entry) {
        entry->is_folder = SCE_S_ISDIR(dir.d_stat.st_mode);
        entry->is_symlink = 0;
        entry->symlink = NULL;

        if (entry->is_folder) {
          entry->name_length = strlen(dir.d_name) + 1;
          entry->name = malloc(entry->name_length + 1);
          strcpy(entry->name, dir.d_name);
          addEndSlash(entry->name);
          entry->type = FILE_TYPE_UNKNOWN;
          list->folders++;
        } else {
          entry->name_length = strlen(dir.d_name);
          entry->name = malloc(entry->name_length + 1);
          strcpy(entry->name, dir.d_name);
          entry->type = getFileType(entry->name);
          list->files++;

          if (dir.d_stat.st_size <= SYMLINK_MAX_SIZE) {
            char *p = malloc(strlen(path) + strlen(dir.d_name) + 2);
            if (!p) {
              return VITASHELL_ERROR_INTERNAL;
            }
            snprintf(p, MAX_PATH_LENGTH, "%s%s%s",
                     path, hasEndSlash(path) ? "" : "/", dir.d_name);

            Symlink* symlink = malloc(sizeof(Symlink));
            if (!symlink) {
              return VITASHELL_ERROR_INTERNAL;
            }
            int res = resolveSimLink(symlink, p);
            if (res < 0) {
              if (symlink)
                free(symlink);
            } else {
              entry->is_symlink = 1;
              entry->symlink = symlink;
            }
            free(p);
          }
        }
        entry->size = dir.d_stat.st_size;
        memcpy(&entry->ctime, (SceDateTime *) &dir.d_stat.st_ctime, sizeof(SceDateTime));
        memcpy(&entry->mtime, (SceDateTime *) &dir.d_stat.st_mtime, sizeof(SceDateTime));
        memcpy(&entry->atime, (SceDateTime *) &dir.d_stat.st_atime, sizeof(SceDateTime));

        fileListAddEntry(list, entry, sort);
      }
    }
  } while (res > 0);

  sceIoDclose(dfd);

  return 0;
}

int fileListGetEntries(FileList *list, const char *path, int sort) {
  if (!list)
    return VITASHELL_ERROR_ILLEGAL_ADDR;

  if (isInArchive()) {
    return fileListGetArchiveEntries(list, path, sort);
  }

  if (strcasecmp(path, HOME_PATH) == 0) {
    return fileListGetDeviceEntries(list);
  }

  return fileListGetDirectoryEntries(list, path, sort);
}

// returns < 0 on error
int resolveSimLink(Symlink *symlink, const char *path) {
  SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
  if (fd < 0)
    return VITASHELL_ERROR_SYMLINK_INTERNAL;
  char magic[SYMLINK_HEADER_SIZE + 1];
  magic[SYMLINK_HEADER_SIZE] = '\0';

  if (sceIoRead(fd, &magic, SYMLINK_HEADER_SIZE) < SYMLINK_HEADER_SIZE) {
    sceIoClose(fd);
    return VITASHELL_ERROR_SYMLINK_INTERNAL;
  }
  if(memcmp(magic, symlink_header_bytes, SYMLINK_HEADER_SIZE) != 0) {
    sceIoClose(fd);
    return VITASHELL_ERROR_SYMLINK_INTERNAL;
  }
  char *resolve = (char *) malloc(MAX_PATH_LENGTH);
  if (!resolve) {
    sceIoClose(fd);
    return VITASHELL_ERROR_INTERNAL;
  }
  int bytes_read = sceIoRead(fd, resolve, MAX_PATH_LENGTH - 1);
  sceIoClose(fd);

  if (bytes_read <= 0) {
    free(resolve);
    return VITASHELL_ERROR_SYMLINK_INTERNAL;
  }
  resolve[bytes_read] = '\0';
  SceIoStat io_stat;
  memset(&io_stat, 0, sizeof(SceIoStat));
  if (sceIoGetstat(resolve, &io_stat) < 0) {
    free(resolve);
    return VITASHELL_ERROR_SYMLINK_INTERNAL;
  }
  symlink->to_file = !SCE_S_ISDIR(io_stat.st_mode);
  symlink->target_path = resolve;
  symlink->target_path_length = bytes_read + 1;
  return 0;
}

// return < 0 on error
int createSymLink(const char *store_location, const char *target) {
  SceUID fd = sceIoOpen(store_location, SCE_O_WRONLY | SCE_O_CREAT, 0777);
  if (fd < 0) {
    return VITASHELL_ERROR_SYMLINK_INTERNAL;
  }
  sceIoWrite(fd, (void*) &symlink_header_bytes, SYMLINK_HEADER_SIZE);
  sceIoWrite(fd, (void*) target, strnlen(target, MAX_PATH_LENGTH));
  sceIoClose(fd);
  return 0;
}

// get directory path from filename
// result has slash at the end
char * getBaseDirectory(const char * path) {
  int i;
  int sep_ind = -1;
  int len = strlen(path);
  if (len > MAX_PATH_LENGTH - 1  || len <= 0) return NULL;
  for(i = len - 1; i >=0; i --) {
    if (path[i] == '/' || path[i] == ':') {
      sep_ind = i;
      break;
    }
  }
  if (sep_ind == -1) return NULL;

  char * res = (char *) malloc(MAX_PATH_LENGTH);
  if (!res) return NULL;

  strncpy(res, path, MAX_PATH_LENGTH);
  res[sep_ind + 1] = '\0';
  return res;
}

// returns NULL when no filename found or error
// result is at most MAX_PATH_LEN
char * getFilename(const char *path) {
  int i;
  int sep_ind = -1;
  int len = strlen(path);
  if (len > MAX_PATH_LENGTH || len <= 0) return NULL;
  if (path[len - 1] == '/' || path[len - 1] == ':') return NULL; // no file

  for(i = len - 1; i >=0; i --) {
    if (path[i] == '/' || path[i] == ':') {
      sep_ind = i;
      break;
    }
  }
  if (sep_ind == -1) return NULL;
  char * res = (char *) malloc(MAX_PATH_LENGTH);
  if (!res) return NULL;

  int new_len = len - (sep_ind + 1);
  strncpy(res, path + (sep_ind + 1), new_len); // dont copy separation char
  if (new_len + 1 < MAX_PATH_LENGTH)
    res[new_len] = '\0';
  else
    res[MAX_PATH_LENGTH - 1] = '\0';
  return res;
}