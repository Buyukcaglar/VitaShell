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

#ifndef __VITASHELL_ERROR_H__
#define __VITASHELL_ERROR_H__

enum VitaShellErrors {
  VITASHELL_ERROR_INTERNAL                = 0xF0010000,
  VITASHELL_ERROR_NO_MEMORY               = 0xF0010001,
  VITASHELL_ERROR_NOT_FOUND               = 0xF0010002,
  VITASHELL_ERROR_INVALID_ARGUMENT        = 0xF0010003,
  VITASHELL_ERROR_INVALID_MAGIC           = 0xF0010004,
  VITASHELL_ERROR_INVALID_TYPE            = 0xF0010005,
  VITASHELL_ERROR_ILLEGAL_ADDR            = 0xF0010006,
  VITASHELL_ERROR_ALREADY_RUNNING         = 0xF0010007,
  VITASHELL_ERROR_NOT_RUNNING             = 0xF0010008,

  VITASHELL_ERROR_SRC_AND_DST_IDENTICAL   = 0xF0020000,
  VITASHELL_ERROR_DST_IS_SUBFOLDER_OF_SRC = 0xF0020001,

  VITASHELL_ERROR_INVALID_TITLEID         = 0xF0030000,

  VITASHELL_ERROR_SYMLINK_INVALID_PATH = 0xF0040000,
  VITASHELL_ERROR_SYMLINK_CANT_RESOLVE_BASEDIR = 0xF0040001,
  VITASHELL_ERROR_SYMLINK_CANT_RESOLVE_FILENAME = 0xF0040002,
  VITASHELL_ERROR_SYMLINK_INTERNAL = 0xF0040003,

  VITASHELL_ERROR_NAVIGATION = 0xF0050000,

  VITASHELL_ERROR_ARCHIVE_INVALID_PATH  = 0xF0060000, // ".." component or name too long
  VITASHELL_ERROR_ARCHIVE_PATH_CONFLICT = 0xF0060001, // a name is both a file and a non-empty folder
  VITASHELL_ERROR_WRITE_NO_PROGRESS     = 0xF0060002, // sceIoWrite() wrote nothing

  // Copy, move, extraction and download publication (see "Staged publication" in file.h)
  VITASHELL_ERROR_PATH_TOO_LONG           = 0xF0070000, // a joined path does not fit
  VITASHELL_ERROR_DST_COLLISION           = 0xF0070001, // a file and a folder of the same name
  VITASHELL_ERROR_SOURCE_CHANGED          = 0xF0070002, // the source changed while it was copied
  VITASHELL_ERROR_VERIFY_FAILED           = 0xF0070003, // the written copy does not match
  VITASHELL_ERROR_PUBLISH_ROLLBACK_FAILED = 0xF0070004, // old file kept as "<name>.vs-old-N"
  VITASHELL_ERROR_PUBLISH_CLEANUP_FAILED  = 0xF0070005, // new file in place, old one kept as "<name>.vs-old-N"
  VITASHELL_ERROR_MOVE_PARTIAL_REMOVAL    = 0xF0070006, // moved and verified, some originals remain
  VITASHELL_ERROR_NO_VACANT_NAME          = 0xF0070007, // no free temporary name next to the destination

  // Archive enumeration and space checks
  VITASHELL_ERROR_ARCHIVE_TREE            = 0xF0080000, // the archive tree is incomplete
  VITASHELL_ERROR_SIZE_OVERFLOW           = 0xF0080001, // a size sum overflowed
  VITASHELL_ERROR_FREE_SPACE_QUERY        = 0xF0080002, // free space could not be read
  VITASHELL_ERROR_NOT_ENOUGH_SPACE        = 0xF0080003, // known shortfall, nothing was changed
  VITASHELL_ERROR_WRITER_UNSETTLED        = 0xF0080004, // writer thread exit unproven: restart VitaShell

  // Installer
  VITASHELL_ERROR_NOT_CONFIRMED           = 0xF0090000, // the warning was not answered with Yes
  VITASHELL_ERROR_PROMOTED_CLEANUP_FAILED = 0xF0090001, // installed; ScePromoterUtil teardown failed
  VITASHELL_ERROR_PROMOTER_UNAVAILABLE    = 0xF0090002, // an earlier teardown failed: promoter fenced

  // Downloads
  VITASHELL_ERROR_HTTP_STATUS             = 0xF00A0000, // the server did not answer 200
  VITASHELL_ERROR_DOWNLOAD_INCOMPLETE     = 0xF00A0001, // the body is shorter or longer than announced



};

#endif
