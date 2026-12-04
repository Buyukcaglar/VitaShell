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
#include "elf.h"

//! Module Information
typedef struct {
  uint16_t attr;  //!< Attribute
  uint16_t ver;  //!< Version
  char name[27];  //!< Name
  uint8_t type;  //!< Type
  uint32_t gp;  //!< Global Pointer (32-bit address in the module)
  uint32_t expTop;  //!< Offset of the top of export table
  uint32_t expBtm;  //!< Offset of the bottom of export table
  uint32_t impTop;  //!< Offset of the top of import table
  uint32_t impBtm;  //!< Offset of the bottom of import table
  uint32_t nid;  //!< NID
  uint32_t unk[3];  //!< Unknown
  uint32_t start;  //!< Offset of module_start function
  uint32_t stop;  //!< Offset of module_stop function
  uint32_t exidxTop;  //!< Offset of the top of exidx section
  uint32_t exidxBtm;  //!< Offset of the bottom of exidx section
  uint32_t extabTop;  //!< Offset of the top of extab section
  uint32_t extabBtm;  //!< Offset of the bottom of extab section
} SceModuleInfo;

// Addresses in these tables are 32-bit module addresses, not host pointers
typedef struct {
  uint16_t size;
  uint16_t lib_version;
  uint16_t attribute;
  uint16_t num_functions;
  uint16_t num_vars;
  uint16_t num_tls_vars;
  uint32_t reserved1;
  uint32_t module_nid;
  uint32_t lib_name;
  uint32_t reserved2;
  uint32_t func_nid_table;
  uint32_t func_entry_table;
  uint32_t var_nid_table;
  uint32_t var_entry_table;
  uint32_t tls_nid_table;
  uint32_t tls_entry_table;
} SceImportsTable2xx;

typedef struct {
  uint16_t size;
  uint16_t lib_version;
  uint16_t attribute;
  uint16_t num_functions;
  uint16_t num_vars;
  uint16_t unknown1;
  uint32_t module_nid;
  uint32_t lib_name;
  uint32_t func_nid_table;
  uint32_t func_entry_table;
  uint32_t var_nid_table;
  uint32_t var_entry_table;
} SceImportsTable3xx;

void convertToImportsTable3xx(SceImportsTable2xx *import_2xx, SceImportsTable3xx *import_3xx) {
  memset(import_3xx, 0, sizeof(SceImportsTable3xx));

  if (import_2xx->size == sizeof(SceImportsTable2xx)) {
    import_3xx->size = import_2xx->size;
    import_3xx->lib_version = import_2xx->lib_version;
    import_3xx->attribute = import_2xx->attribute;
    import_3xx->num_functions = import_2xx->num_functions;
    import_3xx->num_vars = import_2xx->num_vars;
    import_3xx->module_nid = import_2xx->module_nid;
    import_3xx->lib_name = import_2xx->lib_name;
    import_3xx->func_nid_table = import_2xx->func_nid_table;
    import_3xx->func_entry_table = import_2xx->func_entry_table;
    import_3xx->var_nid_table = import_2xx->var_nid_table;
    import_3xx->var_entry_table = import_2xx->var_entry_table;
  } else if (import_2xx->size == sizeof(SceImportsTable3xx)) {
    memcpy(import_3xx, import_2xx, sizeof(SceImportsTable3xx));
  }
}

/*
  Imports verdict of a module: 2 dangerous (SceVshBridge _vshIoMount/vshIoUmount), 1 unsafe
  (ScePromoterUtil or SceShellSvc), 0 safe, or a negative error if the module can't be
  parsed. text is the (uncompressed) data of the segment that holds the module info
  (segment e_entry >> 30); every offset read from it is checked against text_size.
*/
int checkForUnsafeImports(const Elf32_Ehdr *ehdr, const Elf32_Phdr *phdr, const void *text,
                          uint32_t text_size) {
  if (ehdr->e_ident[EI_MAG0] != ELFMAG0 ||
      ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
      ehdr->e_ident[EI_MAG2] != ELFMAG2 ||
      ehdr->e_ident[EI_MAG3] != ELFMAG3) {
    return VITASHELL_ERROR_INVALID_MAGIC;
  }

  uint32_t segment = ehdr->e_entry >> 30;
  uint32_t offset = ehdr->e_entry & 0x3FFFFFFF;
  if (segment >= ehdr->e_phnum)
    return VITASHELL_ERROR_INVALID_ARGUMENT;

  const uint8_t *base = text;
  uint32_t vaddr = phdr[segment].p_vaddr;

  if (offset > text_size || sizeof(SceModuleInfo) > text_size - offset)
    return VITASHELL_ERROR_INVALID_ARGUMENT;

  SceModuleInfo mod_info;
  memcpy(&mod_info, base + offset, sizeof(SceModuleInfo));

  if (mod_info.impTop > mod_info.impBtm || mod_info.impBtm > text_size)
    return VITASHELL_ERROR_INVALID_ARGUMENT;

  int has_dangerous_nids = 0;
  int has_unsafe_libraries = 0;

  uint32_t i = mod_info.impTop;
  while (i < mod_info.impBtm) {
    uint16_t size;
    if (mod_info.impBtm - i < sizeof(size))
      return VITASHELL_ERROR_INVALID_ARGUMENT;
    memcpy(&size, base + i, sizeof(size));

    // Only the two known layouts; anything else would also stop the walk from advancing
    if ((size != sizeof(SceImportsTable2xx) && size != sizeof(SceImportsTable3xx)) ||
        size > mod_info.impBtm - i)
      return VITASHELL_ERROR_INVALID_ARGUMENT;

    SceImportsTable2xx raw;
    SceImportsTable3xx import;
    memset(&raw, 0, sizeof(raw));
    memcpy(&raw, base + i, size);
    convertToImportsTable3xx(&raw, &import);

    // Library name: NUL-terminated inside the segment
    if (import.lib_name < vaddr || import.lib_name - vaddr >= text_size)
      return VITASHELL_ERROR_INVALID_ARGUMENT;
    const char *libname = (const char *)base + (import.lib_name - vaddr);
    if (!memchr(libname, '\0', text_size - (import.lib_name - vaddr)))
      return VITASHELL_ERROR_INVALID_ARGUMENT;

    if (strcmp(libname, "SceVshBridge") == 0) {
      if (import.num_functions > 0) {
        if (import.func_nid_table < vaddr || import.func_nid_table - vaddr > text_size ||
            (uint64_t)import.num_functions * sizeof(uint32_t) > text_size - (import.func_nid_table - vaddr))
          return VITASHELL_ERROR_INVALID_ARGUMENT;

        const uint8_t *func_nid_table = base + (import.func_nid_table - vaddr);
        int j;
        for (j = 0; j < import.num_functions; j++) {
          uint32_t nid;
          memcpy(&nid, func_nid_table + j * sizeof(uint32_t), sizeof(nid));
          // Check for dangerous _vshIoMount/vshIoUmount
          if (nid == 0x3C522C35 || nid == 0x35BC26AC) {
            has_dangerous_nids = 1;
            break;
          }
        }
      }
    } else if (strcmp(libname, "ScePromoterUtil") == 0 || strcmp(libname, "SceShellSvc") == 0) {
      has_unsafe_libraries = 1;
    }

    i += size;
  }

  if (has_dangerous_nids)
    return 2; // Really not safe bro

  if (has_unsafe_libraries)
    return 1; // Unsafe, but won't kill you

  return 0; // Safe
}

/*
  Decompresses all segments of a fself into one buffer, one after the other.
  buffer holds the fself from the first segment's data on (buffer_size bytes); segment[]
  are the segment infos and phdr[] the program headers (ehdr->e_phnum of each). Returns a
  new buffer of *out_size bytes (sum of p_filesz), or NULL if a segment lies outside the
  buffer or doesn't decompress to at most its p_filesz. Shorter output is zero-filled.
*/
char *uncompressBuffer(const Elf32_Ehdr *ehdr, const Elf32_Phdr *phdr, const segment_info *segment,
                       const char *buffer, uint32_t buffer_size, uint32_t *out_size) {
  if (ehdr->e_ident[EI_MAG0] != ELFMAG0 ||
      ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
      ehdr->e_ident[EI_MAG2] != ELFMAG2 ||
      ehdr->e_ident[EI_MAG3] != ELFMAG3) {
    return NULL;
  }

  int i;
  // sum all segment size
  uint64_t total_sz = 0;
  for (i = 0; i < ehdr->e_phnum; i++) {
    total_sz += (phdr + i)->p_filesz;
  }

  if (total_sz == 0 || total_sz > 0x10000000)
    return NULL;

  char *out = calloc(1, (size_t)total_sz);
  if (out == NULL) {
    return NULL;
  }

  // uncompress each segments
  char *buf = out;
  for (i = 0; i < ehdr->e_phnum; i++) {
    uint32_t size = (phdr + i)->p_filesz;
    uint64_t length = (segment + i)->length;

    if ((segment + i)->offset < segment->offset)
      goto error;
    uint64_t offset = (segment + i)->offset - segment->offset;
    if (offset > buffer_size || length > buffer_size - offset)
      goto error;

    if ((segment + i)->compression == 1) {
      if (length > size)
        goto error;
      memcpy(buf, buffer + offset, (size_t)length);
      buf += size;
      continue;
    }

    uLongf buf_len = size;
    int ret = uncompress((Bytef *)buf, &buf_len, (const Bytef *)buffer + offset, (uLong)length);
    if (ret != Z_OK)
      goto error;
    buf += size;
  }

  *out_size = (uint32_t)total_sz;
  return out;

error:
  free(out);
  return NULL;
}
