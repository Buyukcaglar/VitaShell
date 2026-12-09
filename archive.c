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
#include "archive.h"
#include "psarc.h"
#include "file.h"
#include "utils.h"
#include "elf.h"

#include <ctype.h>

static int is_psarc = 0;
static char archive_file[MAX_PATH_LENGTH];
static int archive_path_start = 0;
struct archive *archive_fd = NULL;
static int need_password = 0;
static char password[128];

// Result of the unsafe-fself check done while listing (archiveOpenForInstall)
static int unsafe_checked = 0;
static int unsafe_result = 0;

void waitpid() {}
void __archive_create_child() {}
void __archive_check_child() {}

struct archive_data {
  char *filename;
  SceUID fd;
  void *buffer;
  int block_size;
};

static const char *file_passphrase(struct archive *a, void *client_data) {
  return password;
}

static int file_open(struct archive *a, void *client_data) {
  struct archive_data *archive_data = client_data;
  
  archive_data->fd = sceIoOpen(archive_data->filename, SCE_O_RDONLY, 0);
  if (archive_data->fd < 0)
    return ARCHIVE_FATAL;
  
  archive_data->buffer = memalign(4096, TRANSFER_SIZE);
  archive_data->block_size = TRANSFER_SIZE;
  if (!archive_data->buffer) {
    sceIoClose(archive_data->fd);
    archive_data->fd = -1;
    return ARCHIVE_FATAL;
  }

  return ARCHIVE_OK;
}

static ssize_t file_read(struct archive *a, void *client_data, const void **buff) {
  struct archive_data *archive_data = client_data;
  *buff = archive_data->buffer;
  return sceIoRead(archive_data->fd, archive_data->buffer, archive_data->block_size);
}

static int64_t file_skip(struct archive *a, void *client_data, int64_t request) {
  struct archive_data *archive_data = client_data;
  int64_t old_offset, new_offset;

  if ((old_offset = sceIoLseek(archive_data->fd, 0, SCE_SEEK_CUR)) >= 0 &&
      (new_offset = sceIoLseek(archive_data->fd, request, SCE_SEEK_CUR)) >= 0)
    return new_offset - old_offset;

  return -1;
}

static int64_t file_seek(struct archive *a, void *client_data, int64_t request, int whence) {
  struct archive_data *archive_data = client_data;
  int64_t r;

  r = sceIoLseek(archive_data->fd, request, whence);
  if (r >= 0)
    return r;

  return ARCHIVE_FATAL;
}

static int file_close2(struct archive *a, void *client_data) {
  struct archive_data *archive_data = client_data;

  if (archive_data->fd >= 0) {
    sceIoClose(archive_data->fd);
    archive_data->fd = -1;
  }

  free(archive_data->buffer);
  archive_data->buffer = NULL;

  return ARCHIVE_OK;
}

static int file_close(struct archive *a, void *client_data) {
  struct archive_data *archive_data = client_data;
  file_close2(a, client_data);
  free(archive_data->filename);
  free(archive_data);
  return ARCHIVE_OK;
}

static int file_switch(struct archive *a, void *client_data1, void *client_data2) {
  file_close2(a, client_data1);
  return file_open(a, client_data2);
}

int append_archive(struct archive *a, const char *filename) {
  struct archive_data *archive_data = malloc(sizeof(struct archive_data));
  if (!archive_data)
    return ARCHIVE_FATAL;

  archive_data->buffer = NULL;
  archive_data->fd = -1;
  archive_data->filename = malloc(strlen(filename) + 1);
  if (!archive_data->filename) {
    free(archive_data);
    return ARCHIVE_FATAL;
  }

  strcpy(archive_data->filename, filename);
  if (archive_read_append_callback_data(a, archive_data) != ARCHIVE_OK) {
    free(archive_data->filename);
    free(archive_data);
    return ARCHIVE_FATAL;
  }

  return ARCHIVE_OK;
}

struct archive *open_archive(const char *filename) {
  struct archive *a = archive_read_new();
  if (!a)
    return NULL;
  
  archive_read_support_filter_all(a);
  archive_read_support_format_all(a);
  
  archive_read_set_passphrase_callback(a, NULL, file_passphrase);
  archive_read_set_open_callback(a, file_open);
  archive_read_set_read_callback(a, file_read);
  archive_read_set_skip_callback(a, file_skip);
  archive_read_set_close_callback(a, file_close);
  archive_read_set_switch_callback(a, file_switch);
  archive_read_set_seek_callback(a, file_seek);
  
  // Get path and name of filename
  int type = 0;
  
  char *p = strrchr(filename, '/');
  if (!p)
    p = strrchr(filename, ':');
  if (p) {
    char *q = strrchr(p + 1, '.');
    if (q) {
      char path[MAX_PATH_LENGTH];
      char name[MAX_NAME_LENGTH];
      char new_path[MAX_PATH_LENGTH];
      char format[24];
      int part_format = 0;
      
      strncpy(path, filename, p - filename + 1);
      path[p - filename + 1] = '\0';
      
      strncpy(name, p + 1, q - (p + 1));
      name[q - (p + 1)] = '\0';
      
      // Check for multi volume rar
      if (strcasecmp(q, ".rar") == 0) {
        // Check for .partXXXX.rar archives
        q = strrchr(name, '.');
        if (q) {
          if (strncasecmp(q + 1, "part", 4) == 0) {
            name[q - name] = '\0';
            
            for (part_format = 0; part_format < 4; part_format++) {
              strcpy(format, "%s%s.part%0Xd.rar");
              format[11] = '1' + part_format;
              snprintf(new_path, MAX_PATH_LENGTH, format, path, name, 1);
              if (checkFileExist(new_path)) {
                type = 1;
                break;
              }
            }
          }
        }
        
        // Check for .rXX archives
        if (type == 0) {
          snprintf(new_path, MAX_PATH_LENGTH, "%s%s.r00", path, name);
          if (checkFileExist(new_path)) {
            strcpy(format, "%s%s.r%02d");
            type = 2;
          }
        }
        
        if (type != 0) {
          int num = 1;
          
          if (type == 2) {
            num = 0; // this type begins with .r00
            
            // Append .rar as first archive
            if (append_archive(a, filename) != ARCHIVE_OK) {
              archive_read_free(a);
              return NULL;
            }
          }
          
          // Append other parts
          while (1) {
            snprintf(new_path, MAX_PATH_LENGTH, format, path, name, num);
            if (!checkFileExist(new_path))
              break;
            
            if (append_archive(a, new_path) != ARCHIVE_OK) {
              archive_read_free(a);
              return NULL;
            }
            
            num++;
          }
        }
      }
    }
  }
  
  // Single volume
  if (type == 0) {
    if (append_archive(a, filename) != ARCHIVE_OK) {
      archive_read_free(a);
      return NULL;
    }
  }
  
  // Open archive
  if (archive_read_open1(a)) {
    archive_read_free(a);
    return NULL;
  }
  
  return a;
}

typedef struct ArchiveFileNode {
  struct ArchiveFileNode *child;
  struct ArchiveFileNode *next;
  struct ArchiveFileNode *parent;
  struct ArchiveFileNode *last_child; // Appending a child must not walk the sibling list
  struct ArchiveFileNode *hnext;      // Name index chain
  uint32_t hash;                      // Name index hash of (parent, name)
  char *name;
  SceIoStat stat;
  char *extract_dst; // Destination path while a single-pass extraction is pending
} ArchiveFileNode;

static ArchiveFileNode *archive_root = NULL;

/*
  Archive names.

  Every entry name is put in canonical form before it is added to the tree or compared:
  empty and "." components are dropped ("./a//b" is "a/b", "/a" is "a"), a trailing slash
  marks a folder, and a ".." component or a name longer than MAX_PATH_LENGTH makes the
  archive invalid (it could otherwise be extracted outside the destination folder).
  Names are matched case-insensitively with strcasecmp(); the first spelling seen is kept.

  The tree has one node per name and folder:
  - a folder entry ("x/") and an entry under it ("x/y") make "x" a folder;
  - a file entry with the same name as an empty folder entry turns it into that file (in
    either order) since the folder carries no data; a file and a folder with contents under
    the same name cannot both be extracted, so the archive is rejected
    (VITASHELL_ERROR_ARCHIVE_PATH_CONFLICT) instead of silently dropping one of them;
  - for duplicate file entries the first one wins, both for its data (archiveFileOpen() and
    the single-pass extraction take the first matching entry) and for its listed size.
  Folder entries are never opened as files.
*/

// Name index: a hash table keyed by (parent node, case-folded name), so looking up a name
// no longer scans every sibling. Wide folders made that quadratic: listing or extracting
// N files cost N^2/2 string compares. The hash folds with tolower(), which is what
// strcasecmp() compares with, so names that compare equal always land in the same bucket.
// The table is bounded and optional: if it can't be allocated or grown, lookups keep
// working on the sibling lists (slower, same result).
#ifndef ARCHIVE_NAME_INDEX
#define ARCHIVE_NAME_INDEX 1
#endif

#ifndef ARCHIVE_INDEX_ALLOC
#define ARCHIVE_INDEX_ALLOC(size) malloc(size)
#endif

#define ARCHIVE_INDEX_MIN_BUCKETS 256
#define ARCHIVE_INDEX_MAX_BUCKETS (64 * 1024) // 256 KiB of buckets at most

static ArchiveFileNode **index_buckets = NULL;
static uint32_t index_mask = 0;
static uint32_t index_count = 0;

static uint32_t hashArchiveName(const ArchiveFileNode *parent, const char *name) {
  uint32_t h = 2166136261u ^ (uint32_t)(uintptr_t)parent;
  h *= 16777619u;
  while (*name) {
    h ^= (uint32_t)tolower((unsigned char)*name++);
    h *= 16777619u;
  }
  return h;
}

static void indexFree() {
  free(index_buckets);
  index_buckets = NULL;
  index_mask = 0;
  index_count = 0;
}

static void indexInit() {
  indexFree();
#if ARCHIVE_NAME_INDEX
  index_buckets = ARCHIVE_INDEX_ALLOC(ARCHIVE_INDEX_MIN_BUCKETS * sizeof(ArchiveFileNode *));
  if (index_buckets) {
    memset(index_buckets, 0, ARCHIVE_INDEX_MIN_BUCKETS * sizeof(ArchiveFileNode *));
    index_mask = ARCHIVE_INDEX_MIN_BUCKETS - 1;
  }
#endif
}

static void indexGrow() {
  uint32_t buckets = (index_mask + 1) * 2;
  if (buckets > ARCHIVE_INDEX_MAX_BUCKETS)
    return;

  ArchiveFileNode **table = ARCHIVE_INDEX_ALLOC(buckets * sizeof(ArchiveFileNode *));
  if (!table)
    return; // Keep the current table: longer chains, same results

  memset(table, 0, buckets * sizeof(ArchiveFileNode *));

  uint32_t i;
  for (i = 0; i <= index_mask; i++) {
    ArchiveFileNode *node = index_buckets[i];
    while (node) {
      ArchiveFileNode *next = node->hnext;
      uint32_t k = node->hash & (buckets - 1);
      node->hnext = table[k];
      table[k] = node;
      node = next;
    }
  }

  free(index_buckets);
  index_buckets = table;
  index_mask = buckets - 1;
}

static ArchiveFileNode *findChildNode(ArchiveFileNode *parent, const char *name) {
  ArchiveFileNode *curr;

  if (index_buckets) {
    uint32_t hash = hashArchiveName(parent, name);
    for (curr = index_buckets[hash & index_mask]; curr; curr = curr->hnext) {
      if (curr->hash == hash && curr->parent == parent && strcasecmp(curr->name, name) == 0)
        return curr;
    }
    return NULL;
  }

  for (curr = parent->child; curr; curr = curr->next) {
    if (strcasecmp(curr->name, name) == 0)
      return curr;
  }

  return NULL;
}

static void appendChildNode(ArchiveFileNode *parent, ArchiveFileNode *node) {
  node->parent = parent;
  if (parent->last_child)
    parent->last_child->next = node;
  else
    parent->child = node;
  parent->last_child = node;

  if (index_buckets) {
    node->hash = hashArchiveName(parent, node->name);
    node->hnext = index_buckets[node->hash & index_mask];
    index_buckets[node->hash & index_mask] = node;
    index_count++;
    if (index_count > index_mask + 1)
      indexGrow();
  }
}

// Canonical form of an archive name (see above). out has MAX_PATH_LENGTH bytes.
// Returns 0, or VITASHELL_ERROR_ARCHIVE_INVALID_PATH.
static int normalizeArchivePath(const char *in, char *out, int *is_dir) {
  int len = 0;
  const char *p = in;

  if (is_dir) {
    size_t in_len = strlen(in);
    *is_dir = in_len > 0 && in[in_len - 1] == '/';
  }

  while (1) {
    const char *end = strchr(p, '/');
    size_t n = end ? (size_t)(end - p) : strlen(p);

    if (n == 2 && p[0] == '.' && p[1] == '.')
      return VITASHELL_ERROR_ARCHIVE_INVALID_PATH;

    if (n > 0 && !(n == 1 && p[0] == '.')) {
      if (len + (len > 0) + n >= MAX_PATH_LENGTH)
        return VITASHELL_ERROR_ARCHIVE_INVALID_PATH;
      if (len > 0)
        out[len++] = '/';
      memcpy(out + len, p, n);
      len += n;
    }

    if (!end)
      break;
    p = end + 1;
  }

  out[len] = '\0';
  return 0;
}

// Path relative to the archive root; "" for the archive itself
static const char *archiveRelativePath(const char *path) {
  size_t len = strlen(path);
  if (len < (size_t)archive_path_start)
    return "";
  return path + archive_path_start;
}

static int archiveEntryIsDir(struct archive_entry *archive_entry) {
  const char *name = archive_entry_pathname(archive_entry);
  size_t len = name ? strlen(name) : 0;
  return archive_entry_filetype(archive_entry) == AE_IFDIR || (len > 0 && name[len - 1] == '/');
}

ArchiveFileNode *createArchiveNode(const char *name, SceIoStat *stat) {
  ArchiveFileNode *node = malloc(sizeof(ArchiveFileNode));
  if (!node)
    return NULL;

  memset(node, 0, sizeof(ArchiveFileNode));

  node->name = malloc(strlen(name) + 1);
  if (!node->name) {
    free(node);
    return NULL;
  }

  strcpy(node->name, name);
  memcpy(&node->stat, stat, sizeof(SceIoStat));

  return node;
}

ArchiveFileNode *findArchiveNode(const char *path) {
  char name[MAX_PATH_LENGTH];

  if (!archive_root || normalizeArchivePath(path, name, NULL) < 0)
    return NULL;

  ArchiveFileNode *node = archive_root;
  char *p = name;
  if (*p == '\0')
    return node;

  while (1) {
    char *slash = strchr(p, '/');
    if (slash)
      *slash = '\0';

    node = findChildNode(node, p);
    if (!node || !slash)
      return node;

    if (!SCE_S_ISDIR(node->stat.st_mode))
      return NULL;

    p = slash + 1;
  }
}

// Adds one archive entry to the tree (rules above). Returns 0 or a negative error.
static int addArchiveEntry(const char *entry_name, SceIoStat *stat, int is_dir) {
  char name[MAX_PATH_LENGTH];
  int has_end_slash = 0;

  if (!entry_name)
    return VITASHELL_ERROR_ARCHIVE_INVALID_PATH;

  int res = normalizeArchivePath(entry_name, name, &has_end_slash);
  if (res < 0)
    return res;

  is_dir = is_dir || has_end_slash;

  // "./" or "/": the root itself
  if (name[0] == '\0')
    return 0;

  SceIoStat node_stat;
  memcpy(&node_stat, stat, sizeof(SceIoStat));

  ArchiveFileNode *parent = archive_root;
  char *p = name;

  while (1) {
    char *slash = strchr(p, '/');
    if (slash)
      *slash = '\0';

    ArchiveFileNode *node = findChildNode(parent, p);

    // Parent folder of the entry
    if (slash) {
      if (!node) {
        node_stat.st_mode = SCE_S_IFDIR;
        node_stat.st_size = 0;
        node = createArchiveNode(p, &node_stat);
        if (!node)
          return VITASHELL_ERROR_NO_MEMORY;
        appendChildNode(parent, node);
      } else if (!SCE_S_ISDIR(node->stat.st_mode)) {
        return VITASHELL_ERROR_ARCHIVE_PATH_CONFLICT; // "x" is a file, but "x/..." follows
      }

      parent = node;
      p = slash + 1;
      continue;
    }

    // The entry itself
    memcpy(&node_stat, stat, sizeof(SceIoStat));
    node_stat.st_mode = is_dir ? SCE_S_IFDIR : SCE_S_IFREG;
    if (is_dir)
      node_stat.st_size = 0;

    if (!node) {
      node = createArchiveNode(p, &node_stat);
      if (!node)
        return VITASHELL_ERROR_NO_MEMORY;
      appendChildNode(parent, node);
    } else if (SCE_S_ISDIR(node->stat.st_mode)) {
      if (is_dir) {
        memcpy(&node->stat, &node_stat, sizeof(SceIoStat)); // Explicit entry for a known folder
      } else if (node->child) {
        return VITASHELL_ERROR_ARCHIVE_PATH_CONFLICT; // File "x" and a folder "x/" with contents
      } else {
        memcpy(&node->stat, &node_stat, sizeof(SceIoStat)); // Empty folder entry: the file wins
      }
    }
    // Otherwise a file of that name exists already: a folder entry carries no data and a
    // later file entry is never extracted (the first one wins), so the first stat stays.

    return 0;
  }
}

void freeArchiveNodes(ArchiveFileNode *curr) {
  // Traverse
  while (curr) {
    // Children (only folders have any)
    freeArchiveNodes(curr->child);

    // Get next entry in this directory
    ArchiveFileNode *next = curr->next;
    free(curr->extract_dst);
    free(curr->name);
    free(curr);
    curr = next;
  }
}

/*
  Unsafe-fself check: 0 safe, 1 unsafe, 2 dangerous.

  An entry that starts with the SCE magic is parsed as a fself: the ELF header, program
  headers and segment infos at the offsets in its SCE header, then the imports of the segment
  that holds the module info (decompressed first if it is zlib-compressed). Dangerous imports
  (SceVshBridge _vshIoMount/vshIoUmount) give 2; ScePromoterUtil or SceShellSvc imports give
  1; then any authid other than the safe homebrew one gives 1.
  Every offset and length is checked against the entry: a fself that is truncated, can't be
  read, decompressed or parsed, or doesn't fit in memory is reported as unsafe (1), so the
  warning is shown instead of the file passing as safe; so is any entry whose data can't be
  read at all. Entries shorter than the magic are not fselfs (0). Encrypted entries are
  skipped by both the single-pass and the separate scan (no password at this point).
*/
#define FSELF_SAFE_AUTHID 0x2F00000000000002ULL
#define FSELF_MAX_SEGMENTS 32

static uint64_t readLe64(const uint8_t *p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v)); // Unaligned: no direct 64-bit load
  return v;
}

// Reads up to size bytes of the current entry. Returns the number read (less only at the
// end of the entry) or a negative libarchive error.
static int64_t readEntryData(struct archive *archive, void *buf, uint64_t size) {
  uint64_t done = 0;
  while (done < size) {
    uint64_t chunk = size - done;
    if (chunk > 0x10000000)
      chunk = 0x10000000;
    ssize_t read = archive_read_data(archive, (char *)buf + done, (size_t)chunk);
    if (read < 0)
      return read;
    if (read == 0)
      break;
    done += (uint64_t)read;
  }
  return (int64_t)done;
}

static int skipEntryData(struct archive *archive, uint64_t size) {
  char tmp[256];
  while (size > 0) {
    uint64_t chunk = size < sizeof(tmp) ? size : sizeof(tmp);
    if (readEntryData(archive, tmp, chunk) != (int64_t)chunk)
      return -1;
    size -= chunk;
  }
  return 0;
}

// Imports verdict for the ELF part of a fself (data = the entry from elf_offset on).
// Returns 0, 1 or 2; 1 for anything malformed.
static int checkFselfImports(const char *data, uint32_t size, uint64_t elf_offset,
                             uint64_t phdr_offset, uint64_t section_info_offset) {
  Elf32_Ehdr ehdr;
  if (size < sizeof(Elf32_Ehdr))
    return 1;
  memcpy(&ehdr, data, sizeof(Elf32_Ehdr));

  if (ehdr.e_ident[EI_MAG0] != ELFMAG0 || ehdr.e_ident[EI_MAG1] != ELFMAG1 ||
      ehdr.e_ident[EI_MAG2] != ELFMAG2 || ehdr.e_ident[EI_MAG3] != ELFMAG3)
    return 1;

  uint32_t phnum = ehdr.e_phnum;
  if (phnum == 0 || phnum > FSELF_MAX_SEGMENTS)
    return 1;

  uint64_t phdr_pos = phdr_offset - elf_offset;
  uint64_t info_pos = section_info_offset - elf_offset;
  if (phdr_pos > size || (uint64_t)phnum * sizeof(Elf32_Phdr) > size - phdr_pos)
    return 1;
  if (info_pos > size || (uint64_t)phnum * sizeof(segment_info) > size - info_pos)
    return 1;

  // Aligned copies: the tables can be at any offset in the entry
  Elf32_Phdr phdr[FSELF_MAX_SEGMENTS];
  segment_info info[FSELF_MAX_SEGMENTS];
  memcpy(phdr, data + phdr_pos, phnum * sizeof(Elf32_Phdr));
  memcpy(info, data + info_pos, phnum * sizeof(segment_info));

  uint32_t seg_index = ehdr.e_entry >> 30;
  if (seg_index >= phnum)
    return 1;

  // First segment's data in the entry
  if (info[0].offset < elf_offset || info[0].offset - elf_offset >= size)
    return 1;
  const char *segments = data + (info[0].offset - elf_offset);
  uint32_t segments_size = size - (uint32_t)(info[0].offset - elf_offset);

  const char *text = NULL;
  uint32_t text_size = 0;
  char *uncompressed = NULL;
  uint32_t uncompressed_size = 0;

  // zlib compress magic
  if (segments[0] == 0x78) {
    uncompressed = uncompressBuffer(&ehdr, phdr, info, segments, segments_size, &uncompressed_size);
    if (!uncompressed && info[0].compression == 2)
      return 1; // Declared compressed, but doesn't decompress
  }

  if (uncompressed) {
    // Segments are stored one after the other
    uint64_t pos = 0;
    uint32_t i;
    for (i = 0; i < seg_index; i++)
      pos += phdr[i].p_filesz;
    if (pos > uncompressed_size || phdr[seg_index].p_filesz > uncompressed_size - pos) {
      free(uncompressed);
      return 1;
    }
    text = uncompressed + pos;
    text_size = phdr[seg_index].p_filesz;
  } else {
    if (info[seg_index].offset < elf_offset || info[seg_index].offset - elf_offset >= size)
      return 1;
    uint64_t pos = info[seg_index].offset - elf_offset;
    text = data + pos;
    text_size = phdr[seg_index].p_filesz;
    if (text_size > size - pos)
      return 1;
  }

  int res = checkForUnsafeImports(&ehdr, phdr, text, text_size);
  free(uncompressed);

  if (res < 0)
    return 1; // Malformed
  return res;
}

// Reads the entry's data, so it must run right after archive_read_next_header().
static int checkEntryForUnsafeFself(struct archive *archive, struct archive_entry *archive_entry) {
  // Read magic
  uint32_t magic = 0;
  int64_t read = readEntryData(archive, &magic, sizeof(uint32_t));
  if (read < 0)
    return 1; // Unreadable: can't tell
  if (read != sizeof(uint32_t))
    return 0; // Too short to be a fself

  // SCE magic
  if (magic != 0x00454353)
    return 0;

  uint8_t sce_header[0x84];
  if (readEntryData(archive, sce_header, sizeof(sce_header)) != sizeof(sce_header))
    return 1;

  // Offsets in the file; until here we have read 0x88 bytes
  uint64_t elf1_offset = readLe64(sce_header + 0x3C);
  uint64_t phdr_offset = readLe64(sce_header + 0x44);
  uint64_t section_info_offset = readLe64(sce_header + 0x54);
  uint64_t authid = readLe64(sce_header + 0x7C);

  if (!archive_entry_size_is_set(archive_entry) || archive_entry_size(archive_entry) < 0)
    return 1;
  uint64_t size = (uint64_t)archive_entry_size(archive_entry);

  if (elf1_offset < 0x88 || elf1_offset >= size ||
      phdr_offset < elf1_offset || phdr_offset >= size ||
      section_info_offset < elf1_offset || section_info_offset >= size ||
      size - elf1_offset > 0x7FFFFFFF)
    return 1;

  // jump to ehdr
  if (skipEntryData(archive, elf1_offset - 0x88) < 0)
    return 1;

  // Check imports
  uint32_t data_size = (uint32_t)(size - elf1_offset);
  char *buffer = malloc(data_size);
  if (!buffer)
    return 1; // Can't check it

  int unsafe = 1;
  if (readEntryData(archive, buffer, data_size) == (int64_t)data_size)
    unsafe = checkFselfImports(buffer, data_size, elf1_offset, phdr_offset, section_info_offset);
  free(buffer);

  if (unsafe)
    return unsafe;

  // Check authid flag
  if (authid != FSELF_SAFE_AUTHID)
    return 1; // Unsafe

  return 0;
}

int archiveCheckFilesForUnsafeFself() {
  // Already checked while archiveOpenForInstall() listed the archive
  if (unsafe_checked)
    return unsafe_result;

  // Open archive file. "Can't check" counts as unsafe (1), never as safe.
  struct archive *archive = open_archive(archive_file);
  if (!archive)
    return 1;

  // Traverse. Keep the highest verdict: a 1 (warning) must not hide a later 2 (brick warning),
  // so only a 2 ends the scan early.
  int verdict = 0;
  while (verdict < 2) {
    struct archive_entry *archive_entry;
    int res = archive_read_next_header(archive, &archive_entry);
    if (res == ARCHIVE_EOF)
      break;

    if (res != ARCHIVE_OK) {
      if (verdict < 1)
        verdict = 1;
      break;
    }

    // Encrypted entries can't be read without the password (same as the single pass)
    if (archive_entry_is_encrypted(archive_entry))
      continue;

    int unsafe = checkEntryForUnsafeFself(archive, archive_entry);
    if (unsafe > verdict)
      verdict = unsafe;
  }

  archive_read_free(archive);
  return verdict;
}

int fileListGetArchiveEntries(FileList *list, const char *path, int sort) {
  if (is_psarc)
    return fileListGetPsarcEntries(list, path, sort);
  
  int res;

  if (!list)
    return VITASHELL_ERROR_ILLEGAL_ADDR;

  FileListEntry *entry = malloc(sizeof(FileListEntry));
  if (entry) {
    entry->name_length = strlen(DIR_UP);
    entry->name = malloc(entry->name_length + 1);
    strcpy(entry->name, DIR_UP);
    entry->is_folder = 1;
    entry->is_symlink = 0;
    entry->type = FILE_TYPE_UNKNOWN;
    fileListAddEntry(list, entry, sort);
  }
  
  // Traverse
  ArchiveFileNode *curr = findArchiveNode(archiveRelativePath(path));
  if (curr)
    curr = curr->child;
  while (curr) {
    FileListEntry *entry = malloc(sizeof(FileListEntry));
    if (entry) {
      entry->is_symlink = 0;
      entry->is_folder = SCE_S_ISDIR(curr->stat.st_mode);
      if (entry->is_folder) {
        entry->name_length = strlen(curr->name) + 1;
        entry->name = malloc(entry->name_length + 1);
        strcpy(entry->name, curr->name);
        addEndSlash(entry->name);
        entry->type = FILE_TYPE_UNKNOWN;
        list->folders++;
      } else {
        entry->name_length = strlen(curr->name);
        entry->name = malloc(entry->name_length + 1);
        strcpy(entry->name, curr->name);
        entry->type = getFileType(entry->name);
        list->files++;
      }

      entry->size = curr->stat.st_size;
      
      memcpy(&entry->ctime, (SceDateTime *)&curr->stat.st_ctime, sizeof(SceDateTime));
      memcpy(&entry->mtime, (SceDateTime *)&curr->stat.st_mtime, sizeof(SceDateTime));
      memcpy(&entry->atime, (SceDateTime *)&curr->stat.st_atime, sizeof(SceDateTime));
      
      fileListAddEntry(list, entry, sort);
    }
    
    // Get next entry in this directory
    curr = curr->next;
  }

  return 0;
}

int getArchivePathInfo(const char *path, uint64_t *size, uint32_t *folders,
                       uint32_t *files, int (* handler)(const char *path)) {
  if (is_psarc)
    return getPsarcPathInfo(path, size, folders, files, handler);
  
  SceIoStat stat;
  memset(&stat, 0, sizeof(SceIoStat));

  int res = archiveFileGetstat(path, &stat);
  if (res < 0)
    return res;
  
  if (SCE_S_ISDIR(stat.st_mode)) {
    FileList list;
    memset(&list, 0, sizeof(FileList));
    fileListGetArchiveEntries(&list, path, SORT_NONE);

    FileListEntry *entry = list.head->next; // Ignore ..

    int i;
    for (i = 0; i < list.length - 1; i++, entry = entry->next) {
      char *new_path = malloc(strlen(path) + strlen(entry->name) + 2);
      snprintf(new_path, MAX_PATH_LENGTH, "%s%s", path, entry->name);
      
      if (handler && handler(new_path)) {
        free(new_path);
        continue;
      }
      
      if (entry->is_folder) {
        int ret = getArchivePathInfo(new_path, size, folders, files, handler);
        if (ret <= 0) {
          free(new_path);
          fileListEmpty(&list);
          return ret;
        }
      } else {
        if (size)
          (*size) += entry->size;

        if (files)
          (*files)++;
      }

      free(new_path);
    }

    if (folders)
      (*folders)++;

    fileListEmpty(&list);
  } else {
    if (handler && handler(path))
      return 1;
    
    if (size)
      (*size) += stat.st_size;

    if (files)
      (*files)++;
  }

  return 1;
}

// sceIoWrite() may write less than it was given: write the rest too. A write that makes no
// progress fails instead of being retried forever.
static int writeFully(SceUID fd, const void *buf, int size) {
  const char *p = buf;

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

int extractArchiveFile(const char *src_path, const char *dst_path, FileProcessParam *param) {
  SceUID fdsrc = archiveFileOpen(src_path, SCE_O_RDONLY, 0);
  if (fdsrc < 0)
    return fdsrc;

  void *buf = memalign(4096, TRANSFER_SIZE);
  if (!buf) {
    archiveFileClose(fdsrc);
    return VITASHELL_ERROR_NO_MEMORY;
  }

  SceUID fddst = sceIoOpen(dst_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
  if (fddst < 0) {
    free(buf);
    archiveFileClose(fdsrc);
    return fddst;
  }

  while (1) {
    int read = archiveFileRead(fdsrc, buf, TRANSFER_SIZE);

    if (read < 0) {
      free(buf);

      sceIoClose(fddst);
      archiveFileClose(fdsrc);

      sceIoRemove(dst_path);

      return read;
    }

    if (read == 0)
      break;

    int res = writeFully(fddst, buf, read);

    if (res < 0) {
      free(buf);

      sceIoClose(fddst);
      archiveFileClose(fdsrc);

      sceIoRemove(dst_path);

      return res;
    }

    if (param) {
      if (param->value)
        (*param->value) += read;

      if (param->SetProgress)
        param->SetProgress(param->value ? *param->value : 0, param->max);

      if (param->cancelHandler && param->cancelHandler()) {
        free(buf);

        sceIoClose(fddst);
        archiveFileClose(fdsrc);

        sceIoRemove(dst_path);

        return 0;
      }
    }
  }

  free(buf);
  archiveFileClose(fdsrc);

  // A failed close can lose buffered data: don't keep the file
  int res = sceIoClose(fddst);
  if (res < 0) {
    sceIoRemove(dst_path);
    return res;
  }

  return 1;
}

/*
  Single-pass directory extraction.

  Extracting a directory used to call extractArchiveFile() for every file. Each call
  re-opens the archive (format bidding + re-reading the whole zip central directory)
  and walks the entries from the start until it finds the requested name, so file k
  costs k header reads/seeks. Installing a VPK with N files was O(N^2), and with a few
  thousand small files the memory card spent nearly all its time re-reading the
  archive (the "140 KB/s" installs).

  Now: create the directory tree and mark every file node with its destination path,
  then open the archive once and stream all entries in archive order. An entry is written
  to a node only if it is the entry archiveFileOpen() would pick for that node: the first
  file (not folder) entry whose canonical name matches. Any marked file the pass did not
  reach falls back to the old per-file path, so the result is the same as before for
  unusual archives.
*/
static void clearExtractNodes(ArchiveFileNode *dir) {
  ArchiveFileNode *curr;
  for (curr = dir->child; curr; curr = curr->next) {
    if (SCE_S_ISDIR(curr->stat.st_mode)) {
      clearExtractNodes(curr);
    } else {
      free(curr->extract_dst);
      curr->extract_dst = NULL;
    }
  }
}

static int prepareExtractNodes(ArchiveFileNode *dir, const char *dst_path, FileProcessParam *param,
                               int *pending) {
  int ret = sceIoMkdir(dst_path, 0777);
  if (ret < 0 && ret != SCE_ERROR_ERRNO_EEXIST)
    return ret;

  if (param) {
    if (param->value)
      (*param->value) += DIRECTORY_SIZE;

    if (param->SetProgress)
      param->SetProgress(param->value ? *param->value : 0, param->max);

    if (param->cancelHandler && param->cancelHandler())
      return 0;
  }

  ArchiveFileNode *curr;
  for (curr = dir->child; curr; curr = curr->next) {
    int is_dir = SCE_S_ISDIR(curr->stat.st_mode);
    char *new_dst_path = malloc(strlen(dst_path) + strlen(curr->name) + 2);
    if (!new_dst_path)
      return VITASHELL_ERROR_NO_MEMORY;
    sprintf(new_dst_path, "%s%s%s", dst_path, curr->name, is_dir ? "/" : "");

    if (is_dir) {
      ret = prepareExtractNodes(curr, new_dst_path, param, pending);
      free(new_dst_path);
      if (ret <= 0)
        return ret;
    } else {
      free(curr->extract_dst);
      curr->extract_dst = new_dst_path;
      (*pending)++;
    }
  }

  return 1;
}

static int writeArchiveEntry(struct archive *archive, const char *dst_path, void *buf,
                             FileProcessParam *param) {
  SceUID fddst = sceIoOpen(dst_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
  if (fddst < 0)
    return fddst;

  while (1) {
    int read = archive_read_data(archive, buf, TRANSFER_SIZE);

    if (read < 0) {
      sceIoClose(fddst);
      sceIoRemove(dst_path);
      return read;
    }

    if (read == 0)
      break;

    int res = writeFully(fddst, buf, read);

    if (res < 0) {
      sceIoClose(fddst);
      sceIoRemove(dst_path);
      return res;
    }

    if (param) {
      if (param->value)
        (*param->value) += read;

      if (param->SetProgress)
        param->SetProgress(param->value ? *param->value : 0, param->max);

      if (param->cancelHandler && param->cancelHandler()) {
        sceIoClose(fddst);
        sceIoRemove(dst_path);
        return 0;
      }
    }
  }

  int res = sceIoClose(fddst);
  if (res < 0) {
    sceIoRemove(dst_path);
    return res;
  }

  return 1;
}

/*
  Asynchronous writer.

  Extraction used to inflate a block and then wait for sceIoWrite, strictly one after
  the other. On a Vita the memory card writes ~15 MiB/s and creating a file costs tens
  of ms, while inflate alone runs at ~20 MiB/s, so the CPU sat idle during every write
  and every file creation. A writer thread now performs open/write/close in order while
  the extracting thread inflates the next block or starts the next file.

  Buffers are handed out round-robin and released by the writer in the same FIFO
  order, so the next buffer in rotation is always the oldest one in flight.

  Errors: the writer records the first open/write/close error; the extracting thread polls
  it between blocks, stops, and the error is returned once the queue is drained. A file
  whose open, write or close failed, or that was aborted, is removed, so no incomplete
  file is left looking complete. Every OPEN is followed by a CLOSE or ABORT, and EXIT
  is always queued, so the writer never waits on a producer that has given up.
*/
#define WRITER_BUFFERS  4
#define WRITER_COMMANDS 64

enum {
  WRITER_OPEN,   // path: file to create (writer frees it)
  WRITER_WRITE,  // buf/len: write and release the buffer (len 0: only release)
  WRITER_CLOSE,  // close the current file (removed if its open, a write or the close failed)
  WRITER_ABORT,  // close and remove the current file (cancel / read error)
  WRITER_EXIT,
};

typedef struct {
  int type;
  char *path;
  int buf;
  int len;
} WriterCommand;

typedef struct {
  SceUID thid;
  SceUID cmd_free;
  SceUID cmd_used;
  SceUID buf_free;
  WriterCommand cmds[WRITER_COMMANDS];
  int cmd_head; // next slot the producer fills
  int cmd_tail; // next slot the writer takes
  void *bufs[WRITER_BUFFERS];
  int buf_next;
  int error; // first error the writer hit, 0 if none: only through writerGetError/SetError
} AsyncWriter;

// The writer thread sets the error while the producer polls it, so both use atomic
// accesses; the first error wins. (GCC builtins: ldrex/strex on the Vita's ARMv7.)
static int writerGetError(AsyncWriter *w) {
  return __atomic_load_n(&w->error, __ATOMIC_ACQUIRE);
}

static void writerSetError(AsyncWriter *w, int error) {
  int none = 0;
  __atomic_compare_exchange_n(&w->error, &none, error, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static int writer_thread(SceSize args, void *argp) {
  AsyncWriter *w = *(AsyncWriter **)argp;
  SceUID fd = -1;
  char *path = NULL;
  int file_failed = 0;

  while (1) {
    sceKernelWaitSema(w->cmd_used, 1, NULL);
    WriterCommand cmd = w->cmds[w->cmd_tail];
    w->cmd_tail = (w->cmd_tail + 1) % WRITER_COMMANDS;
    sceKernelSignalSema(w->cmd_free, 1);

    if (cmd.type == WRITER_EXIT)
      break;

    switch (cmd.type) {
      case WRITER_OPEN:
        path = cmd.path;
        file_failed = 0;
        // After an error nothing new is created; the producer is about to stop
        if (writerGetError(w) == 0) {
          fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
          if (fd < 0) {
            writerSetError(w, fd);
            fd = -1;
          }
        }
        break;

      case WRITER_WRITE:
        if (fd >= 0 && cmd.len > 0 && !file_failed) {
          int res = writeFully(fd, w->bufs[cmd.buf], cmd.len);
          if (res < 0) {
            writerSetError(w, res);
            file_failed = 1;
          }
        }
        sceKernelSignalSema(w->buf_free, 1);
        break;

      case WRITER_CLOSE:
      case WRITER_ABORT:
        if (fd >= 0) {
          int res = sceIoClose(fd);
          fd = -1;
          if (res < 0 && !file_failed && cmd.type == WRITER_CLOSE) {
            writerSetError(w, res);
            file_failed = 1;
          }
          if (cmd.type == WRITER_ABORT || file_failed)
            sceIoRemove(path);
        }
        free(path);
        path = NULL;
        break;
    }
  }

  // Not reached with a well-behaved producer: a file still open here is incomplete
  if (fd >= 0) {
    sceIoClose(fd);
    sceIoRemove(path);
    writerSetError(w, VITASHELL_ERROR_INTERNAL);
  }
  free(path);

  return sceKernelExitDeleteThread(0);
}

static void writerPush(AsyncWriter *w, int type, char *path, int buf, int len) {
  sceKernelWaitSema(w->cmd_free, 1, NULL);
  WriterCommand *cmd = &w->cmds[w->cmd_head];
  cmd->type = type;
  cmd->path = path;
  cmd->buf = buf;
  cmd->len = len;
  w->cmd_head = (w->cmd_head + 1) % WRITER_COMMANDS;
  sceKernelSignalSema(w->cmd_used, 1);
}

static int writerGetBuffer(AsyncWriter *w) {
  sceKernelWaitSema(w->buf_free, 1, NULL);
  int idx = w->buf_next;
  w->buf_next = (w->buf_next + 1) % WRITER_BUFFERS;
  return idx;
}

static void writerFree(AsyncWriter *w) {
  int i;
  for (i = 0; i < WRITER_BUFFERS; i++)
    free(w->bufs[i]);
  if (w->cmd_free >= 0)
    sceKernelDeleteSema(w->cmd_free);
  if (w->cmd_used >= 0)
    sceKernelDeleteSema(w->cmd_used);
  if (w->buf_free >= 0)
    sceKernelDeleteSema(w->buf_free);
  free(w);
}

static AsyncWriter *writerStart() {
  AsyncWriter *w = malloc(sizeof(AsyncWriter));
  if (!w)
    return NULL;

  memset(w, 0, sizeof(AsyncWriter));
  w->thid = -1;
  w->cmd_free = sceKernelCreateSema("archive_writer_cmd_free", 0, WRITER_COMMANDS, WRITER_COMMANDS, NULL);
  w->cmd_used = sceKernelCreateSema("archive_writer_cmd_used", 0, 0, WRITER_COMMANDS, NULL);
  w->buf_free = sceKernelCreateSema("archive_writer_buf_free", 0, WRITER_BUFFERS, WRITER_BUFFERS, NULL);

  int i, ok = w->cmd_free >= 0 && w->cmd_used >= 0 && w->buf_free >= 0;
  for (i = 0; ok && i < WRITER_BUFFERS; i++) {
    w->bufs[i] = memalign(4096, TRANSFER_SIZE);
    ok = w->bufs[i] != NULL;
  }

  if (ok) {
    w->thid = sceKernelCreateThread("archive_writer", (SceKernelThreadEntry)writer_thread,
                                    0x10000100, 0x10000, 0, 0, NULL);
    ok = w->thid >= 0 && sceKernelStartThread(w->thid, sizeof(AsyncWriter *), &w) >= 0;
    if (!ok && w->thid >= 0)
      sceKernelDeleteThread(w->thid);
  }

  if (!ok) {
    writerFree(w);
    return NULL;
  }

  return w;
}

// Drains the queue, stops the thread and returns the first write error (0 if none)
static int writerFinish(AsyncWriter *w) {
  writerPush(w, WRITER_EXIT, NULL, 0, 0);
  sceKernelWaitThreadEnd(w->thid, NULL, NULL);
  int error = writerGetError(w);
  writerFree(w);
  return error;
}

static int writeArchiveEntryAsync(struct archive *archive, const char *dst_path, AsyncWriter *w,
                                  FileProcessParam *param) {
  char *path = malloc(strlen(dst_path) + 1);
  if (!path)
    return VITASHELL_ERROR_NO_MEMORY;
  strcpy(path, dst_path);

  writerPush(w, WRITER_OPEN, path, 0, 0);

  while (1) {
    // Open, write or close failed in the writer (it removes the file itself)
    int error = writerGetError(w);
    if (error) {
      writerPush(w, WRITER_CLOSE, NULL, 0, 0);
      return error;
    }

    int idx = writerGetBuffer(w);
    int read = archive_read_data(archive, w->bufs[idx], TRANSFER_SIZE);

    if (read <= 0) {
      writerPush(w, WRITER_WRITE, NULL, idx, 0); // release the buffer
      if (read < 0) {
        writerPush(w, WRITER_ABORT, NULL, 0, 0);
        return read;
      }
      break;
    }

    writerPush(w, WRITER_WRITE, NULL, idx, read);

    if (param) {
      if (param->value)
        (*param->value) += read;

      if (param->SetProgress)
        param->SetProgress(param->value ? *param->value : 0, param->max);

      if (param->cancelHandler && param->cancelHandler()) {
        writerPush(w, WRITER_ABORT, NULL, 0, 0);
        return 0;
      }
    }
  }

  writerPush(w, WRITER_CLOSE, NULL, 0, 0);
  return 1;
}

static int extractPendingNodes(int pending, FileProcessParam *param) {
  struct archive *archive = open_archive(archive_file);
  if (!archive)
    return 1; // Leave everything to the per-file fallback

  // Prefer the writer thread; fall back to synchronous writes if it can't be set up
  AsyncWriter *writer = writerStart();
  void *buf = NULL;
  if (!writer) {
    buf = memalign(4096, TRANSFER_SIZE);
    if (!buf) {
      archive_read_free(archive);
      return 1;
    }
  }

  int ret = 1;

  while (pending > 0) {
    struct archive_entry *archive_entry;
    int res = archive_read_next_header(archive, &archive_entry);
    if (res != ARCHIVE_OK)
      break; // EOF or unreadable header: the fallback handles what is left

    // Folder entries have no data, even if a file of the same name exists
    const char *name = archive_entry_pathname(archive_entry);
    if (!name || archiveEntryIsDir(archive_entry))
      continue;

    // Same lookup that archiveFileOpen() matched against; the first entry of a name wins
    ArchiveFileNode *node = findArchiveNode(name);
    if (!node || !node->extract_dst || SCE_S_ISDIR(node->stat.st_mode))
      continue;

    if (writer)
      ret = writeArchiveEntryAsync(archive, node->extract_dst, writer, param);
    else
      ret = writeArchiveEntry(archive, node->extract_dst, buf, param);
    free(node->extract_dst);
    node->extract_dst = NULL;
    pending--;

    if (ret <= 0)
      break;
  }

  if (writer) {
    // A write or close can still fail after the last block was queued
    int error = writerFinish(writer);
    if (error < 0 && ret > 0)
      ret = error;
  }

  free(buf);
  archive_read_free(archive);

  return ret;
}

static int extractRemainingNodes(ArchiveFileNode *dir, const char *src_path, FileProcessParam *param) {
  ArchiveFileNode *curr;
  for (curr = dir->child; curr; curr = curr->next) {
    int is_dir = SCE_S_ISDIR(curr->stat.st_mode);
    if (!is_dir && !curr->extract_dst)
      continue;

    char *new_src_path = malloc(strlen(src_path) + strlen(curr->name) + 2);
    if (!new_src_path)
      return VITASHELL_ERROR_NO_MEMORY;
    sprintf(new_src_path, "%s%s%s", src_path, curr->name, is_dir ? "/" : "");

    int ret;
    if (is_dir) {
      ret = extractRemainingNodes(curr, new_src_path, param);
    } else {
      ret = extractArchiveFile(new_src_path, curr->extract_dst, param);
      free(curr->extract_dst);
      curr->extract_dst = NULL;
    }

    free(new_src_path);

    if (ret <= 0)
      return ret;
  }

  return 1;
}

int extractArchivePath(const char *src_path, const char *dst_path, FileProcessParam *param) {
  if (is_psarc)
    return extractPsarcPath(src_path, dst_path, param);

  ArchiveFileNode *node = findArchiveNode(archiveRelativePath(src_path));
  if (!node)
    return VITASHELL_ERROR_ILLEGAL_ADDR;

  if (!SCE_S_ISDIR(node->stat.st_mode))
    return extractArchiveFile(src_path, dst_path, param);

  char src_dir[MAX_PATH_LENGTH];
  char dst_dir[MAX_PATH_LENGTH];
  strncpy(src_dir, src_path, MAX_PATH_LENGTH - 2);
  src_dir[MAX_PATH_LENGTH - 2] = '\0';
  strncpy(dst_dir, dst_path, MAX_PATH_LENGTH - 2);
  dst_dir[MAX_PATH_LENGTH - 2] = '\0';
  addEndSlash(src_dir);
  addEndSlash(dst_dir);

  int pending = 0;
  int ret = prepareExtractNodes(node, dst_dir, param, &pending);

  if (ret > 0 && pending > 0)
    ret = extractPendingNodes(pending, param);

  if (ret > 0)
    ret = extractRemainingNodes(node, src_dir, param);

  clearExtractNodes(node);

  return ret;
}

int archiveFileGetstat(const char *file, SceIoStat *stat) {
  if (is_psarc)
    return psarcFileGetstat(file, stat);
    
  ArchiveFileNode *node = findArchiveNode(archiveRelativePath(file));
  if (!node)
    return VITASHELL_ERROR_ILLEGAL_ADDR;
  
  if (stat)
    memcpy(stat, &node->stat, sizeof(SceIoStat));
  
  return 0;
}

int archiveFileOpen(const char *file, int flags, SceMode mode) {
  if (is_psarc)
    return psarcFileOpen(file, flags, mode);
    
  // A file is already open
  if (archive_fd)
    return -1;

  // Canonical names on both sides; folder entries are never opened as files
  char wanted[MAX_PATH_LENGTH];
  char name[MAX_PATH_LENGTH];
  if (normalizeArchivePath(archiveRelativePath(file), wanted, NULL) < 0)
    return -1;

  // Open archive file
  archive_fd = open_archive(archive_file);
  if (!archive_fd)
    return -1;

  // Traverse
  while (1) {
    struct archive_entry *archive_entry;
    int res = archive_read_next_header(archive_fd, &archive_entry);
    if (res == ARCHIVE_EOF)
      break;

    if (res != ARCHIVE_OK) {
      archive_read_free(archive_fd);
      archive_fd = NULL;
      return -1;
    }

    // Compare pathname: the first file entry of a name wins
    const char *entry_name = archive_entry_pathname(archive_entry);
    if (entry_name && !archiveEntryIsDir(archive_entry) &&
        normalizeArchivePath(entry_name, name, NULL) == 0 && strcasecmp(name, wanted) == 0) {
      return ARCHIVE_FD;
    }
  }

  archive_read_free(archive_fd);
  archive_fd = NULL;

  return -1;
}

int archiveFileRead(SceUID fd, void *data, SceSize size) {
  if (is_psarc)
    return psarcFileRead(fd, data, size);
  
  if (!archive_fd || fd != ARCHIVE_FD)
    return -1;

  return archive_read_data(archive_fd, data, size);
}

int archiveFileClose(SceUID fd) {
  if (is_psarc)
    return psarcFileClose(fd);
  
  if (!archive_fd || fd != ARCHIVE_FD)
    return -1;

  archive_read_free(archive_fd);
  archive_fd = NULL;

  return 0;
}

int ReadArchiveFile(const char *file, void *buf, int size) {
  SceUID fd = archiveFileOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0)
    return fd;

  int read = archiveFileRead(fd, buf, size);
  archiveFileClose(fd);
  return read;
}

int archiveNeedPassword() {
  return need_password;
}

void archiveClearPassword() {
  memset(password, 0, sizeof(password));
}

void archiveSetPassword(char *string) {
  strncpy(password, string, sizeof(password) - 1);
  password[sizeof(password) - 1] = '\0';
}

// The archive index, password and extraction state are shared by the browser,
// UI and FTP workers. Hold the reservation until the last node is released.
static int archive_busy;

static int archiveCloseInternal(void) {
  if (is_psarc)
    return psarcClose();
  
  freeArchiveNodes(archive_root);
  archive_root = NULL;
  indexFree();
  return 0;
}

SceMode convert_stat_mode(mode_t mode) {
  SceMode sce_mode = 0;
  if (mode & S_IFDIR)
    sce_mode |= SCE_S_IFDIR;
  if (mode & S_IFREG)
    sce_mode |= SCE_S_IFREG;
  return sce_mode;
}

int archiveClose() {
  int res = archiveCloseInternal();
  __atomic_store_n(&archive_busy, 0, __ATOMIC_RELEASE);
  return res;
}

static int archiveOpenInternal(const char *file, int check_unsafe);

static int archiveAcquire(const char *file, int check_unsafe, int clear_password) {
  if (__atomic_exchange_n(&archive_busy, 1, __ATOMIC_ACQUIRE))
    return VITASHELL_ERROR_ALREADY_RUNNING;
  if (clear_password)
    archiveClearPassword();
  int res = archiveOpenInternal(file, check_unsafe);
  if (res < 0)
    __atomic_store_n(&archive_busy, 0, __ATOMIC_RELEASE);
  return res;
}

int archiveOpen(const char *file) {
  return archiveAcquire(file, 0, 0);
}

int archiveOpenFresh(const char *file) {
  return archiveAcquire(file, 0, 1);
}

// archiveOpen() that also runs the unsafe-fself check in the same pass over the archive,
// so archiveCheckFilesForUnsafeFself() does not have to read the archive a second time.
int archiveOpenForInstall(const char *file) {
  return archiveAcquire(file, 1, 1);
}

static int archiveOpenInternal(const char *file, int check_unsafe) {
  unsafe_checked = 0;
  unsafe_result = 0;

  // Read magic
  uint32_t magic;
  int read = ReadFile(file, &magic, sizeof(uint32_t));
  if (read < 0)
    return read;
  
  // PSARC file
  is_psarc = 0;
  if (magic == 0x52415350) {
    is_psarc = 1;
    return psarcOpen(file);
  }
  
  // Start position of the archive path
  archive_path_start = strlen(file) + 1;
  strcpy(archive_file, file);

  // Open archive file
  struct archive *archive = open_archive(file);
  if (!archive)
    return -1;
  
  // Need password?
  need_password = 0;
  if (archive_read_has_encrypted_entries(archive) == 1)
    need_password = 1;
  
  // Create archive root
  SceIoStat root_stat;
  memset(&root_stat, 0, sizeof(SceIoStat));
  root_stat.st_mode = SCE_S_IFDIR;
  archive_root = createArchiveNode("/", &root_stat);
  if (!archive_root) {
    archive_read_free(archive);
    return VITASHELL_ERROR_NO_MEMORY;
  }
  indexInit();
  
  // Traverse
  while (1) {
    struct archive_entry *archive_entry;
    int res = archive_read_next_header(archive, &archive_entry);
    if (res == ARCHIVE_EOF)
      break;
    
    if (res != ARCHIVE_OK) {
      archive_read_free(archive);
      if (check_unsafe) {
        // Reading entry data for the check may be what failed: list the archive the
        // original way and leave the check to archiveCheckFilesForUnsafeFself()
        archiveCloseInternal();
        return archiveOpenInternal(file, 0);
      }
      archiveCloseInternal();
      return -1;
    }
    
    // // Need password?
    if (archive_entry_is_encrypted(archive_entry))
      need_password = 1;
      
    // Get entry information
    const char *name = archive_entry_pathname(archive_entry);
    
    // File stat
    SceIoStat stat;
    memset(&stat, 0, sizeof(SceIoStat));
    
    stat.st_mode = convert_stat_mode(archive_entry_mode(archive_entry));
    stat.st_size = archive_entry_size(archive_entry);
    
    SceDateTime time;

    sceRtcSetTime_t(&time, archive_entry_ctime(archive_entry));
    convertLocalTimeToUtc(&stat.st_ctime, &time);
    
    sceRtcSetTime_t(&time, archive_entry_mtime(archive_entry));
    convertLocalTimeToUtc(&stat.st_mtime, &time);
    
    sceRtcSetTime_t(&time, archive_entry_atime(archive_entry));
    convertLocalTimeToUtc(&stat.st_atime, &time);  
    
    // Add node: names that can't be extracted safely make the archive invalid
    res = addArchiveEntry(name, &stat, archiveEntryIsDir(archive_entry));
    if (res < 0) {
      archive_read_free(archive);
      archiveCloseInternal();
      return res;
    }

    // Unsafe-fself check: keep the highest verdict and stop checking only after a 2 (brick warning),
    // like the separate scan, so an earlier 1 cannot hide a later dangerous module.
    // Encrypted entries can't be read without the password; the separate scan skips them too.
    if (check_unsafe && unsafe_result < 2 && !archive_entry_is_encrypted(archive_entry)) {
      int v = checkEntryForUnsafeFself(archive, archive_entry);
      if (v > unsafe_result)
        unsafe_result = v;
    }
  }

  archive_read_free(archive);
  unsafe_checked = check_unsafe;
  return 0;
}
