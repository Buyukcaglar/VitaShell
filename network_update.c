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

#ifdef VITASHELL_NETWORK_UPDATE

#include "main.h"
#include "io_process.h"
#include "network_update.h"
#include "network_download.h"
#include "package_installer.h"
#include "archive.h"
#include "file.h"
#include "message_dialog.h"
#include "language.h"
#include "utils.h"

#define BASE_ADDRESS "https://raw.githubusercontent.com/TheOfficialFloW/VitaShell/master/release"
#define VERSION_URL "/version.bin"
#define VITASHELL_UPDATE_FILE VITASHELL_HOME "/internal/VitaShell.vpk"
#define VITASHELL_VERSION_FILE VITASHELL_HOME "/internal/version.bin"

extern unsigned char _binary_resources_updater_eboot_bin_start;
extern unsigned char _binary_resources_updater_eboot_bin_size;
extern unsigned char _binary_resources_updater_param_bin_start;
extern unsigned char _binary_resources_updater_param_bin_size;

int network_update_thread(SceSize args, void *argp) {
  uint64_t size = 0;
  if (getDownloadFileSize(BASE_ADDRESS VERSION_URL, &size) >= 0 && size == sizeof(uint32_t)) {
    int res = downloadFile(BASE_ADDRESS VERSION_URL, VITASHELL_VERSION_FILE, NULL);
    if (res <= 0)
      goto EXIT;

    // Read version
    uint32_t version = 0;
    ReadFile(VITASHELL_VERSION_FILE, &version, sizeof(uint32_t));
    sceIoRemove(VITASHELL_VERSION_FILE);

    // Only show update question if no dialog is running
    if (getDialogStep() == DIALOG_STEP_NONE) {
      // New update available
      if (version > VITASHELL_VERSION) {
        int major = (version >> 0x18) & 0xFF;
        int minor = (version >> 0x10) & 0xFF;

        char version_string[8];
        sprintf(version_string, "%X.%02X", major, minor);
        if (version_string[3] == '0')
          version_string[3] = '\0';

        // Update question
        initMessageDialog(SCE_MSG_DIALOG_BUTTON_TYPE_YESNO, language_container[UPDATE_QUESTION], version_string);
        setDialogStep(DIALOG_STEP_UPDATE_QUESTION);

        // Wait for response
        while (getDialogStep() == DIALOG_STEP_UPDATE_QUESTION) {
          sceKernelDelayThread(10 * 1000);
        }

        // No
        if (getDialogStep() == DIALOG_STEP_NONE) {
          goto EXIT;
        }

        // Yes
        return downloadFileProcess(BASE_ADDRESS "/VitaShell.vpk", VITASHELL_UPDATE_FILE, DIALOG_STEP_DOWNLOADED);
      }
    }
  }

EXIT:
  return sceKernelExitDeleteThread(0);
}

static int installUpdater(void) {
  // Existing staging may contain the only copy of a user folder.
  int res = sceIoMkdir(PACKAGE_DIR, 0777);
  if (res < 0)
    return res;
  res = sceIoMkdir(PACKAGE_DIR "/sce_sys", 0777);
  if (res >= 0)
    res = writePackageFile(PACKAGE_DIR "/eboot.bin", &_binary_resources_updater_eboot_bin_start,
                           (int)&_binary_resources_updater_eboot_bin_size);
  if (res >= 0)
    res = writePackageFile(PACKAGE_DIR "/sce_sys/param.sfo", &_binary_resources_updater_param_bin_start,
                           (int)&_binary_resources_updater_param_bin_size);
  if (res >= 0)
    res = makeHeadBin();
  if (res >= 0)
    res = promoteApp(PACKAGE_DIR);
  removePath(PACKAGE_DIR, NULL);
  return res;
}

int update_extract_thread(SceSize args, void *argp) {
  SceUID thid = -1;
  int handed_off = 0;
  int owned = 0;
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

  // Install updater
  int res = installUpdater();
  if (res >= 0)
    res = sceIoMkdir(PACKAGE_DIR, 0777);
  if (res < 0) {
    closeWaitDialog();
    errorDialog(res);
    goto EXIT;
  }
  owned = 1;

  // Open archive
  res = archiveOpenFresh(VITASHELL_UPDATE_FILE);
  if (res < 0) {
    closeWaitDialog();
    errorDialog(res);
    goto EXIT;
  }

  // Src path
  char *src_path = VITASHELL_UPDATE_FILE "/";

  // Get archive path info
  uint64_t size = 0;
  uint32_t folders = 0, files = 0;
  res = getArchivePathInfo(src_path, &size, &folders, &files, NULL);
  if (res < 0) {
    archiveClose();
    closeWaitDialog();
    errorDialog(res);
    goto EXIT;
  }

  // Update thread
  thid = createStartUpdateThread(size + folders * DIRECTORY_SIZE, 1);

  // Extract process
  uint64_t value = 0;

  FileProcessParam param;
  param.value = &value;
  param.max = size + folders * DIRECTORY_SIZE;
  param.SetProgress = SetProgress;
  param.cancelHandler = cancelHandler;

  // The stage was just created by this update and is removed as a whole on failure
  archiveClaimFreshDestination(PACKAGE_DIR "/");

  res = extractArchivePath(src_path, PACKAGE_DIR "/", &param);
  int close_res = archiveClose();
  if (res > 0 && close_res < 0)
    res = close_res;
  if (res <= 0) {
    closeWaitDialog();
    setDialogStep(DIALOG_STEP_CANCELED);
    errorDialog(res);
    goto EXIT;
  }

  // Make head.bin
  res = makeHeadBin();
  if (res < 0) {
    closeWaitDialog();
    errorDialog(res);
    goto EXIT;
  }
  sceIoRemove(VITASHELL_UPDATE_FILE);

  // Set progress to 100%
  sceMsgDialogProgressBarSetValue(SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT, 100);
  sceKernelDelayThread(COUNTUP_WAIT);

  // Close
  sceMsgDialogClose();

  // The updater consumes PACKAGE_DIR after launch. Keep the reservation
  // until launchAppByUriExit exits this process.
  handed_off = 1;
  setDialogStep(DIALOG_STEP_EXTRACTED);

EXIT:
  if (thid >= 0)
    sceKernelWaitThreadEnd(thid, NULL, NULL);
  if (!handed_off) {
    if (owned)
      removePath(PACKAGE_DIR, NULL);
    ftpvita_end_install();
  }

  // Unlock power timers
  powerUnlock();

  return sceKernelExitDeleteThread(0);
}

#endif
