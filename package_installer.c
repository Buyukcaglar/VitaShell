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
#include "io_process.h"
#include "package_installer.h"
#include "archive.h"
#include "file.h"
#include "message_dialog.h"
#include "language.h"
#include "utils.h"
#include "sfo.h"
#include "sha1.h"

INCLUDE_EXTERN_RESOURCE(head_bin);

/* Serializes every load/use/unload of ScePromoterUtil in this process (see the promote hook notes). */
static int promoter_lock = 0;
static void promoterLock(void) {
  while (__atomic_exchange_n(&promoter_lock, 1, __ATOMIC_ACQUIRE))
    sceKernelDelayThread(10 * 1000);
}
static void promoterUnlock(void) {
  __atomic_store_n(&promoter_lock, 0, __ATOMIC_RELEASE);
}

static int loadScePaf() {
  static uint32_t argp[] = { 0x180000, -1, -1, 1, -1, -1 };

  int result = -1;

  SceSysmoduleOpt opt;
  opt.flags = sizeof(opt);
  opt.result = &result;
  opt.unused[0] = -1;
  opt.unused[1] = -1;

  return sceSysmoduleLoadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, sizeof(argp), argp, &opt);
}

static int unloadScePaf() {
  SceSysmoduleOpt opt;
  memset(&opt, 0, sizeof(opt));
  return sceSysmoduleUnloadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, 0, NULL, &opt);
}

static int promotePsmLocked(const char *path, const char *titleid) {
  int res;
  
  ScePromoterUtilityImportParams promoteArgs;
  memset(&promoteArgs,0x00,sizeof(ScePromoterUtilityImportParams));
  strncpy(promoteArgs.path,path,0x7F);
  strncpy(promoteArgs.titleid,titleid,0xB);
  promoteArgs.type = SCE_PKG_TYPE_PSM;
  promoteArgs.attribute = 0x1;

  res = loadScePaf();
  if (res < 0)
    return res;

  res = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = scePromoterUtilityInit();
  if (res < 0)
    return res;

  res = scePromoterUtilityPromoteImport(&promoteArgs);
  if (res < 0)
    return res;

  res = scePromoterUtilityExit();
  if (res < 0)
    return res;

  res = sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = unloadScePaf();
  if (res < 0)
    return res;

  return res;
}

/*
  Promote polling hook.

  ScePromoterUtil's promote polls for completion with sceKernelDelayThread(1 s), so every
  promote waits up to a second longer than the work takes. While promoting, its 1 s waits are
  shortened to 50 ms; anything else it waits for is left alone.

  Scope and lifetime:
  - it is an import hook in ScePromoterUtil only (VitaShell's own copy of the module, loaded
    for this promote): no other module's or process's waits change;
  - it exists only around scePromoterUtilityPromotePkgWithRif() and is released right after,
    whatever the result, before the module can be unloaded; only exact 1 s waits change;
  - every ScePromoterUtil load/unload in VitaShell (promotePsm, promoteApp, deleteApp,
    checkAppExist) runs under promoter_lock, so no other thread can unload the module while
    the hook is installed (the hook patches the module's import table, so it would affect any
    promote running at the same time);
  - only on firmware where it was measured: 3.65, the real version read through SceVshBridge.
    The test console runs 3.65 (Enso) with HENkaku's version spoofing set to 3.74, so the
    spoofed value (what sceKernelGetSystemSwVersion and the kernel report) must not decide
    this. Elsewhere, or if the hook can't be installed, promote runs exactly as before;
  - if releasing the hook ever fails, the hook stays installed and ScePromoterUtil stays
    loaded until VitaShell exits (it is never unloaded with a live hook); later promotes keep
    the shortened waits through that hook, and no second hook is installed.
*/
#define PROMOTER_POLL_US (50 * 1000)

static tai_hook_ref_t promoter_delay_ref;
static int promoter_hook_busy = 0;
static int promoter_hook_stuck = 0;

static int promoter_delay_patched(SceUInt usec) {
  if (usec == 1000 * 1000)
    usec = PROMOTER_POLL_US;
  return TAI_CONTINUE(int, promoter_delay_ref, usec);
}

// Firmware on which the shortened polling was measured (major.minor, BCD, real version)
#define PROMOTER_HOOK_FW 0x0365

static int promoterHookSupported() {
  SceKernelFwInfo info;
  memset(&info, 0, sizeof(info));
  info.size = sizeof(info);
  if (_vshSblGetSystemSwVersion(&info) < 0)
    return 0;
  return (info.version >> 16) == PROMOTER_HOOK_FW;
}

static int promoteAppLocked(const char *path) {
  int res;
  SceUID delay_hook = -1;
  int own_hook = 0;

  res = loadScePaf();
  if (res < 0)
    return res;

  res = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = scePromoterUtilityInit();
  if (res < 0)
    return res;

  // sceKernelDelayThread as imported by ScePromoterUtil only; released again before the
  // module can be unloaded
  if (!promoter_hook_stuck && promoterHookSupported() &&
      __atomic_exchange_n(&promoter_hook_busy, 1, __ATOMIC_ACQ_REL) == 0) {
    own_hook = 1;
    delay_hook = taiHookFunctionImport(&promoter_delay_ref, "ScePromoterUtil", TAI_ANY_LIBRARY,
                                       0x4B675D05, promoter_delay_patched);
  }

  res = scePromoterUtilityPromotePkgWithRif(path, 1);

  int hook_left = 0;
  if (delay_hook >= 0 && taiHookRelease(delay_hook, promoter_delay_ref) < 0) {
    promoter_hook_stuck = 1;
    hook_left = 1;
  }
  if (own_hook)
    __atomic_store_n(&promoter_hook_busy, 0, __ATOMIC_RELEASE);

  if (res < 0)
    return res;

  // Never unload the module while a hook on its imports may still be installed
  if (hook_left)
    return res;

  res = scePromoterUtilityExit();
  if (res < 0)
    return res;

  res = sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = unloadScePaf();
  if (res < 0)
    return res;

  return res;
}

static int deleteAppLocked(const char *titleid) {
  int res;

  sceAppMgrDestroyOtherApp();

  res = loadScePaf();
  if (res < 0)
    return res;

  res = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = scePromoterUtilityInit();
  if (res < 0)
    return res;

  res = scePromoterUtilityDeletePkg(titleid);
  if (res < 0)
    return res;

  res = scePromoterUtilityExit();
  if (res < 0)
    return res;

  res = sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = unloadScePaf();
  if (res < 0)
    return res;

  return res;
}

static int checkAppExistLocked(const char *titleid) {
  int res;
  int ret;

  res = loadScePaf();
  if (res < 0)
    return res;

  res = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = scePromoterUtilityInit();
  if (res < 0)
    return res;

  ret = scePromoterUtilityCheckExist(titleid, &res);
  if (res < 0)
    return res;

  res = scePromoterUtilityExit();
  if (res < 0)
    return res;

  res = sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
  if (res < 0)
    return res;

  res = unloadScePaf();
  if (res < 0)
    return res;

  return ret >= 0;
}

static void fpkg_hmac(const uint8_t *data, unsigned int len, uint8_t hmac[16]) {
  SHA1_CTX ctx;
  uint8_t sha1[20];
  uint8_t buf[64];

  sha1_init(&ctx);
  sha1_update(&ctx, data, len);
  sha1_final(&ctx, sha1);

  memset(buf, 0, 64);
  memcpy(&buf[0], &sha1[4], 8);
  memcpy(&buf[8], &sha1[4], 8);
  memcpy(&buf[16], &sha1[12], 4);
  buf[20] = sha1[16];
  buf[21] = sha1[1];
  buf[22] = sha1[2];
  buf[23] = sha1[3];
  memcpy(&buf[24], &buf[16], 8);

  sha1_init(&ctx);
  sha1_update(&ctx, buf, 64);
  sha1_final(&ctx, sha1);
  memcpy(hmac, sha1, 16);
}

int promotePsm(const char *path, const char *titleid) {
  promoterLock();
  int res = promotePsmLocked(path, titleid);
  promoterUnlock();
  return res;
}

int promoteApp(const char *path) {
  promoterLock();
  int res = promoteAppLocked(path);
  promoterUnlock();
  return res;
}

int deleteApp(const char *titleid) {
  promoterLock();
  int res = deleteAppLocked(titleid);
  promoterUnlock();
  return res;
}

int checkAppExist(const char *titleid) {
  promoterLock();
  int res = checkAppExistLocked(titleid);
  promoterUnlock();
  return res;
}

// Never truncate a file in a folder the user supplied for installation.
int writePackageFile(const char *path, const void *data, int size) {
  SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_EXCL, 0777);
  if (fd < 0)
    return fd;
  int res = 0;
  for (int done = 0; done < size;) {
    int n = sceIoWrite(fd, (const uint8_t *)data + done, size - done);
    if (n <= 0) {
      res = n < 0 ? n : (int)VITASHELL_ERROR_WRITE_NO_PROGRESS;
      break;
    }
    done += n;
  }
  int closed = sceIoClose(fd);
  if (res >= 0)
    res = closed;
  if (res < 0)
    sceIoRemove(path);
  return res;
}

// Returns one for a new header and zero if the original included one.
int makeHeadBin() {
  uint8_t hmac[16];
  uint32_t off;
  uint32_t len;
  uint32_t out;

  SceIoStat stat;
  memset(&stat, 0, sizeof(SceIoStat));

  if (checkFileExist(HEAD_BIN))
    return 0;

  // Read param.sfo
  void *sfo_buffer = NULL;
  int res = allocateReadFile(PACKAGE_DIR "/sce_sys/param.sfo", &sfo_buffer);
  if (res < 0)
    return res;

  // Get title id
  char titleid[12];
  memset(titleid, 0, sizeof(titleid));
  getSfoString(sfo_buffer, "TITLE_ID", titleid, sizeof(titleid));

  // Enforce TITLE_ID format
  if ((strlen(titleid) != 9) || (strncmp(titleid, strupr(titleid), 9) != 0)) {
    free(sfo_buffer);
    return VITASHELL_ERROR_INVALID_TITLEID;
  }

  // Get content id
  char contentid[48];
  memset(contentid, 0, sizeof(contentid));
  getSfoString(sfo_buffer, "CONTENT_ID", contentid, sizeof(contentid));

  // Free sfo buffer
  free(sfo_buffer);

  // Allocate head.bin buffer
  uint8_t *head_bin = malloc((int)&_binary_resources_head_bin_size);
  if (!head_bin)
    return VITASHELL_ERROR_NO_MEMORY;
  memcpy(head_bin, (void *)&_binary_resources_head_bin_start, (int)&_binary_resources_head_bin_size);

  // Write full title id
  char full_title_id[48];
  snprintf(full_title_id, sizeof(full_title_id), "EP9000-%s_00-0000000000000000", titleid);
  strncpy((char *)&head_bin[0x30], strlen(contentid) > 0 ? contentid : full_title_id, 48);

  // hmac of pkg header
  len = ntohl(*(uint32_t *)&head_bin[0xD0]);
  fpkg_hmac(&head_bin[0], len, hmac);
  memcpy(&head_bin[len], hmac, 16);

  // hmac of pkg info
  off = ntohl(*(uint32_t *)&head_bin[0x8]);
  len = ntohl(*(uint32_t *)&head_bin[0x10]);
  out = ntohl(*(uint32_t *)&head_bin[0xD4]);
  fpkg_hmac(&head_bin[off], len-64, hmac);
  memcpy(&head_bin[out], hmac, 16);

  // hmac of everything
  len = ntohl(*(uint32_t *)&head_bin[0xE8]);
  fpkg_hmac(&head_bin[0], len, hmac);
  memcpy(&head_bin[len], hmac, 16);

  // Make dir
  res = sceIoMkdir(PACKAGE_DIR "/sce_sys/package", 0777);
  if (res >= 0 || res == (int)SCE_ERROR_ERRNO_EEXIST)
    res = writePackageFile(HEAD_BIN, head_bin, (int)&_binary_resources_head_bin_size);

  free(head_bin);

  return res < 0 ? res : 1;
}

static int installPackageLocked(const char *file, int *owned) {
  int res;

  // Claim archive state before touching the shared staging directory.
  res = archiveOpenFresh(file);
  if (res < 0)
    return res;

  char src_path[MAX_PATH_LENGTH];
  int n = snprintf(src_path, sizeof(src_path), "%s/sce_sys/param.sfo", file);
  if (n < 0 || n >= sizeof(src_path) || archiveFileGetstat(src_path, NULL) < 0) {
    archiveClose();
    return VITASHELL_ERROR_INVALID_ARGUMENT;
  }

  // A pre-existing stage may be someone's only copy after an interrupted move.
  res = sceIoMkdir(PACKAGE_DIR, 0777);
  if (res < 0) {
    archiveClose();
    return res;
  }
  *owned = 1;

  // Src path
  strcpy(src_path, file);
  addEndSlash(src_path);

  // Extract process
  res = extractArchivePath(src_path, PACKAGE_DIR "/", NULL);
  if (res <= 0) {
    archiveClose();
    return res < 0 ? res : -1;
  }

  // Close archive
  res = archiveClose();
  if (res < 0)
    return res;

  // Make head.bin
  res = makeHeadBin();
  if (res < 0)
    return res;

  // Promote app
  res = promoteApp(PACKAGE_DIR);
  if (res < 0)
    return res;

  return 0;
}

int installPackage(const char *file) {
  if (!file || !*file || strlen(file) > MAX_PATH_LENGTH - 2)
    return VITASHELL_ERROR_INVALID_ARGUMENT;
  if (!ftpvita_try_begin_install())
    return VITASHELL_ERROR_ALREADY_RUNNING;
  int owned = 0;
  int res = installPackageLocked(file, &owned);
  if (owned)
    removePath(PACKAGE_DIR, NULL);
  ftpvita_end_install();
  return res;
}

static int moveToVacantPath(const char *from, const char *to) {
  SceIoStat st;
  int res = sceIoGetstat(to, &st);
  if (res >= 0)
    return SCE_ERROR_ERRNO_EEXIST;
  if (res != (int)0x80010002) // ENOENT
    return res;
  return sceIoRename(from, to);
}

static void installFailed(int error, const char *original, int new_header) {
  if (original) {
    if (new_header)
      sceIoRemove(HEAD_BIN);
    int rollback = moveToVacantPath(PACKAGE_DIR, original);
    if (rollback < 0) {
      infoDialog("Install failed (0x%08X). Restore failed (0x%08X). "
                 "Recover the original folder from " PACKAGE_DIR ".", error, rollback);
      return;
    }
  }
  errorDialog(error);
}

int install_thread(SceSize args_size, InstallArguments *args) {
  int res;
  SceUID thid = -1;
  char path[MAX_PATH_LENGTH];
  SceIoStat stat;
  int isFolder = 0;
  int owned = 0;
  int opened = 0;

  if (!ftpvita_try_begin_install()) {
    closeWaitDialog();
    setDialogStep(DIALOG_STEP_CANCELED);
    errorDialog(VITASHELL_ERROR_ALREADY_RUNNING);
    return sceKernelExitDeleteThread(0);
  }

  // Lock power timers
  powerLock();

  // Set progress to 0%
  sceMsgDialogProgressBarSetValue(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, 0);
  sceKernelDelayThread(DIALOG_WAIT); // Needed to see the percentage

  res = sceIoGetstat(args->file, &stat);
  if (res < 0) {
    closeWaitDialog();
    errorDialog(res);
    goto EXIT;
  }

  if (SCE_S_ISDIR(stat.st_mode)) {
    // Check for param.sfo
    snprintf(path, MAX_PATH_LENGTH, "%s/sce_sys/param.sfo", args->file);
    if (sceIoGetstat(path, &stat) < 0 || SCE_S_ISDIR(stat.st_mode)) {
      closeWaitDialog();
      errorDialog(-2);
      goto EXIT;
    }

    // Check permissions
    snprintf(path, MAX_PATH_LENGTH, "%s/eboot.bin", args->file);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd >= 0) {
      char buffer[0x88];
      sceIoRead(fd, buffer, sizeof(buffer));
      sceIoClose(fd);

      // Team molecule's request: Full permission access warning
      uint64_t authid = *(uint64_t *)(buffer + 0x80);
      if (!vitashell_config.disable_warning && authid != 0x2F00000000000002) {
        closeWaitDialog();

        initMessageDialog(SCE_MSG_DIALOG_BUTTON_TYPE_YESNO, language_container[INSTALL_WARNING]);
        setDialogStep(DIALOG_STEP_INSTALL_WARNING);

        // Wait for response
        while (getDialogStep() == DIALOG_STEP_INSTALL_WARNING) {
          sceKernelDelayThread(10 * 1000);
        }

        // Canceled
        if (getDialogStep() == DIALOG_STEP_CANCELED) {
          closeWaitDialog();
          goto EXIT;
        }

        // Init again
        initMessageDialog(MESSAGE_DIALOG_PROGRESS_BAR, language_container[INSTALLING]);
        setDialogStep(DIALOG_STEP_INSTALLING);
      }
    }

    res = moveToVacantPath(args->file, PACKAGE_DIR);
    if (res < 0) {
      closeWaitDialog();
      setDialogStep(DIALOG_STEP_CANCELED);
      errorDialog(res);
      goto EXIT;
    }
    sceMsgDialogProgressBarSetValue(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, 50);
    sceKernelDelayThread(COUNTUP_WAIT);

    isFolder = 1;
  } else {
    // Open archive
    res = archiveOpenForInstall(args->file);
    if (res < 0) {
      closeWaitDialog();
      errorDialog(res);
      goto EXIT;
    }

    opened = 1;
    // If you canceled at the time archiveOpen was working,
    // it would still open the full permission dialog instead of termiating.
    // So terminate now
    if (cancelHandler()) {
      closeWaitDialog();
      setDialogStep(DIALOG_STEP_CANCELED);
      goto EXIT;
    }

    // Check for param.sfo
    snprintf(path, MAX_PATH_LENGTH, "%s/sce_sys/param.sfo", args->file);
    if (archiveFileGetstat(path, NULL) < 0) {
      closeWaitDialog();
      errorDialog(-2);
      goto EXIT;
    }

    // Team molecule's request: Full permission access warning
    int unsafe = archiveCheckFilesForUnsafeFself(); // 0: Safe, 1: Unsafe, 2: Dangerous
    if (!vitashell_config.disable_warning && unsafe) {
      closeWaitDialog();

      initMessageDialog(SCE_MSG_DIALOG_BUTTON_TYPE_YESNO, language_container[unsafe == 2 ? INSTALL_BRICK_WARNING : INSTALL_WARNING]);
      setDialogStep(DIALOG_STEP_INSTALL_WARNING);

      // Wait for response
      while (getDialogStep() == DIALOG_STEP_INSTALL_WARNING) {
        sceKernelDelayThread(10 * 1000);
      }

      // Canceled
      if (getDialogStep() == DIALOG_STEP_CANCELED) {
        closeWaitDialog();
        goto EXIT;
      }

      // Init again
      initMessageDialog(MESSAGE_DIALOG_PROGRESS_BAR, language_container[INSTALLING]);
      setDialogStep(DIALOG_STEP_INSTALLING);
    }

    // Src path
    char src_path[MAX_PATH_LENGTH];
    strcpy(src_path, args->file);
    addEndSlash(src_path);

    // Get archive path info
    uint64_t size = 0;
    uint32_t folders = 0, files = 0;
    getArchivePathInfo(src_path, &size, &folders, &files, NULL);

    // Check memory card free space
    if (checkMemoryCardFreeSpace(PACKAGE_DIR, size))
      goto EXIT;

    res = sceIoMkdir(PACKAGE_DIR, 0777);
    if (res < 0) {
      closeWaitDialog();
      errorDialog(res);
      goto EXIT;
    }
    owned = 1;

    // Update thread
    thid = createStartUpdateThread(size + folders*DIRECTORY_SIZE, 1);

    // Extract process
    uint64_t value = 0;

    FileProcessParam param;
    param.value = &value;
    param.max = size + folders * DIRECTORY_SIZE;
    param.SetProgress = SetProgress;
    param.cancelHandler = cancelHandler;

    res = extractArchivePath(src_path, PACKAGE_DIR "/", &param);
    if (res <= 0) {
      closeWaitDialog();
      setDialogStep(DIALOG_STEP_CANCELED);
      errorDialog(res);
      goto EXIT;
    }

    // Close archive
    res = archiveClose();
    opened = 0;
    if (res < 0) {
      closeWaitDialog();
      errorDialog(res);
      goto EXIT;
    }
  }

  // Make head.bin
  res = makeHeadBin();
  if (res < 0) {
    closeWaitDialog();
    installFailed(res, isFolder ? args->file : NULL, 0);
    goto EXIT;
  }
  int new_header = res > 0;

  // Promote app
  res = promoteApp(PACKAGE_DIR);
  if (res < 0) {
    closeWaitDialog();
    installFailed(res, isFolder ? args->file : NULL, new_header);
    goto EXIT;
  }

  // Set progress to 100%
  sceMsgDialogProgressBarSetValue(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, 100);
  sceKernelDelayThread(COUNTUP_WAIT);

  // Close
  sceMsgDialogClose();

  setDialogStep(DIALOG_STEP_INSTALLED);

EXIT:
  if (thid >= 0)
    sceKernelWaitThreadEnd(thid, NULL, NULL);
  if (opened)
    archiveClose();

  // Only extracted data from this attempt is disposable. Never remove a
  // moved original, even if the promoter or reverse rename failed.
  if (owned)
    removePath(PACKAGE_DIR, NULL);
  ftpvita_end_install();

  // Unlock power timers
  powerUnlock();

  return sceKernelExitDeleteThread(0);
}
