#include <bade.h>

/* Internal core loader (core/src/compiler/interpreter/modules/loader.c).
 * bade tidak meng-include header internal core; cukup deklarasikan entry
 * point yang dipakai wrapper stdlibLoadModule di bawah. */
RuntimeValue loadModuleFileError(const char *module_path, bool require_export, Error *error);

/* Maximum number of external stdlib modules */
#define MAX_STDLIB_MODULES 64

/* Cached module entries */
typedef struct {
  char name[128];
  char path[1024];
  int priority;
  bool loaded;
} StdlibModuleEntry;

static StdlibModuleEntry stdlibCache[MAX_STDLIB_MODULES];
static int stdlibCacheCount = 0;

/* Extracted stdlib directory (cache sementara di dalam ~/.rupa). */
static char extractedModulesDir[1024] = {0};

/*
 * The embedded module archive is produced by satria (WsBuildfile:
 * bade.embedded.modules). Satria generates embedded.h — struct Embedded +
 * getEmbed(key) — as the single API for every asset type: no linker
 * tricks, no per-entry macro plumbing, and the size comes from the data
 * itself (design/embedded.md). Rupa's loader consumes the `modules` entry
 * (key default = entry name). The embedded archive is a bootstrap fallback:
 * when ~/.rupa/rupa_modules<ext> does not exist yet, bade writes it there.
 * Without satria (plain make/CMake) the header is absent and the loader
 * skips the embedded archive; the on-disk archive keeps working.
 */
#if __has_include(<embedded.h>)
#include <embedded.h>
#define RUPA_HAS_EMBEDDED 1
#else
#define RUPA_HAS_EMBEDDED 0
#endif

/**
 * The `modules` entry produced by satria codegen; NULL bila tidak
 * di-embed (build tanpa satria) atau arsip kosong. Pemanggil wajib
 * null-check (design/embedded.md).
 */
static const Embedded *modulesEntry(void) {
#if RUPA_HAS_EMBEDDED
  return getEmbed("modules"); /* key default = nama entri */
#else
  return NULL;
#endif
}

/* Satu lokasi modul: $HOME/.rupa (Windows: %USERPROFILE%/.rupa). */
bool getModulesDir(char *out, size_t n) {
  if (!out || n == 0) return false;
#ifdef _WIN32
  const char *home = getenv("USERPROFILE");
  if (!home || !*home) home = getenv("HOME");
#else
  const char *home = getenv("HOME");
  if (!home || !*home) home = getenv("USERPROFILE");
#endif
  if (!home || !*home) return false;
  if (!rupaCopyStr(out, n, home)) return false;
  for (char *p = out; *p; p++)
    if (*p == '\\') *p = '/';
  size_t len = strlen(out);
  while (len > 1 && out[len - 1] == '/') out[--len] = '\0';
  if (len + 7 >= n) return false; /* "/.rupa" + NUL */
  memcpy(out + len, "/.rupa", 7);
  return true;
}

/* Flag tar untuk membaca/menulis arsip sesuai ekstensi. */
const char *stdlibArchiveReadFlags(const char *path) {
  size_t l = strlen(path);
  const char *p3 = l >= 3 ? path + l - 3 : "";
  const char *p4 = l >= 4 ? path + l - 4 : "";
  if (strcmp(p3, ".gz") == 0 || strcmp(p4, ".tgz") == 0) return "xzf";
  if (strcmp(p3, ".xz") == 0 || strcmp(p4, ".txz") == 0) return "xJf";
  if (strcmp(p4, ".bz2") == 0) return "xjf";
  return "xf";
}

const char *stdlibArchiveWriteFlags(const char *path) {
  size_t l = strlen(path);
  const char *p3 = l >= 3 ? path + l - 3 : "";
  const char *p4 = l >= 4 ? path + l - 4 : "";
  if (strcmp(p3, ".gz") == 0 || strcmp(p4, ".tgz") == 0) return "czf";
  if (strcmp(p3, ".xz") == 0 || strcmp(p4, ".txz") == 0) return "cJf";
  if (strcmp(p4, ".bz2") == 0) return "cjf";
  return "cf";
}

/*
 * Kandidat ekstensi arsip module — daftar yang SAMA dengan manager
 * (bade/manager/install.c ARCHIVE_EXTS) supaya `bade list` dan resolusi
 * `import ... from rupa` tidak pernah memberi jawaban berbeda.
 *
 * Build workspace menghasilkan arsip TAR polos (WsBuildfile:
 * mod.archive.with = tar -> ~/.rupa/rupa_modules.tar); hardcode `.tar.gz`
 * yang dulu ada di sini membuat arsip proyek tak pernah cocok, ekstraksi
 * batal, cache stdlib kosong, dan import gagal dengan
 * "Stdlib package or namespace 'math' not found in 'rupa'".
 */
static const char *const ARCHIVE_EXTS[] = {
    ".tar.gz", ".tgz", ".tar", ".tar.xz", ".tar.bz2", ".txz", NULL};

/* BASENAME tanpa ekstensi + ARCHIVE_EXTS -> path pertama yang ada di disk
 * (malloc, caller-free); NULL bila tidak ada arsip sama sekali. */
static char *findArchiveByExt(const char *base) {
  struct stat st;
  for (int i = 0; ARCHIVE_EXTS[i]; i++) {
    char cand[1216];
    snprintf(cand, sizeof(cand), "%s%s", base, ARCHIVE_EXTS[i]);
    if (stat(cand, &st) != 0) continue;
    char *found = malloc(strlen(cand) + 1);
    if (!found) return NULL;
    strcpy(found, cand);
    return found;
  }
  return NULL;
}

/**
 * Get the path to ~/.rupa/rupa_modules<ext> (single module archive).
 * Caller must free() the returned string. NULL bila arsip tidak ada.
 */
char *getGlobalArchive(void) {
  char dir[1024];
  if (!getModulesDir(dir, sizeof(dir))) return NULL;
  char base[1200];
  snprintf(base, sizeof(base), "%s/rupa_modules", dir);
  return findArchiveByExt(base);
}

/**
 * Check if a file exists.
 */
static bool fileExists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

/**
 * Remove a directory recursively.
 */
static void removeDir(const char *dirpath) {
  DIR *dir = opendir(dirpath);
  if (!dir) return;

  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

    char filepath[1024];
    snprintf(filepath, sizeof(filepath), "%s/%s", dirpath, entry->d_name);

    struct stat st;
    if (stat(filepath, &st) != 0) continue;

    if (S_ISDIR(st.st_mode)) {
      removeDir(filepath);
    } else {
      remove(filepath);
    }
  }
  closedir(dir);
  rmdir(dirpath);
}

/**
 * Create directory recursively.
 */
static void mkdirp(const char *path, mode_t mode) {
  char tmp[1024];
  snprintf(tmp, sizeof(tmp), "%s", path);
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(tmp, mode);
      *p = '/';
    }
  }
  mkdir(tmp, mode);
}

/* Forward declaration because the embedded archive uses the same extractor. */
static int extractArchive(const char *archivePath, const char *extractDir);

/* File di disk identik dengan data embedded? Perbandingan ukuran +
 * isi per blok. Dipakai untuk melewati tulis-ulang arsip + ekstraksi
 * `tar` (spawn proses) pada setiap invokasi rupa — arsip embedded hanya
 * berubah saat binary di-build ulang. */
static bool sameEmbeddedFile(const char *path, const unsigned char *data, size_t size) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  bool same = false;
  if (fseek(f, 0, SEEK_END) == 0 && (size_t)ftell(f) == size && fseek(f, 0, SEEK_SET) == 0) {
    unsigned char buf[65536];
    size_t off = 0;
    same = true;
    while (off < size) {
      size_t chunk = size - off < sizeof(buf) ? size - off : sizeof(buf);
      if (fread(buf, 1, chunk, f) != chunk || memcmp(buf, data + off, chunk) != 0) {
        same = false;
        break;
      }
      off += chunk;
    }
  }
  fclose(f);
  return same;
}

/**
 * Extract the archive embedded in the executable.
 */
static int extractEmbeddedArchive(const char *extractDir) {
  const Embedded *e = modulesEntry();
  if (!e || !e->data || !e->size) return -1;

  char archivePath[1024];
  rupaCat3(archivePath, sizeof(archivePath), extractDir, "/", e->name);

  /* Sudah diekstraksi dari arsip yang sama: lewati tulis + tar. */
  if (sameEmbeddedFile(archivePath, (const unsigned char *)e->data, e->size)) {
    char extracted[1024];
    rupaCat3(extracted, sizeof(extracted), extractDir, "/extracted", "");
    if (fileExists(extracted)) return 0;
  }

  mkdirp(extractDir, 0755);

  FILE *archive = fopen(archivePath, "wb");
  if (!archive) return -1;
  bool written = fwrite(e->data, 1, e->size, archive) == e->size;
  fclose(archive);
  if (!written) return -1;

  char extracted[1024];
  rupaCat3(extracted, sizeof(extracted), extractDir, "/extracted", "");
  return extractArchive(archivePath, extracted);
}

/**
 * Extract a tar.gz archive to a directory.
 * Returns 0 on success, -1 on failure.
 */
static int extractArchive(const char *archivePath, const char *extractDir) {
  if (!fileExists(archivePath)) return -1;

  /* Remove old extraction */
  if (fileExists(extractDir)) {
    removeDir(extractDir);
  }

  /* Create extraction directory */
  mkdirp(extractDir, 0755);

  char cmd[2048];
  snprintf(cmd, sizeof(cmd), "tar %s \"%s\" -C \"%s\" 2>/dev/null",
           stdlibArchiveReadFlags(archivePath), archivePath, extractDir);
  return system(cmd);
}

/**
 * Extract module name from filename.
 * "math.rp" -> "math"
 * Caller must free() the returned string.
 */
static char *moduleNameFromFilename(const char *filename) {
  size_t len = strlen(filename);
  if (len <= 3) return NULL;

  char *name = malloc(len - 2);
  if (!name) return NULL;

  strncpy(name, filename, len - 3);
  name[len - 3] = '\0';
  return name;
}

/**
 * Check if a file is a .rp file.
 */
static bool isRpFile(const char *name) {
  size_t len = strlen(name);
  return len > 3 && strcmp(name + len - 3, ".rp") == 0;
}

/* Add a module to the cache. Higher-priority sources override lower ones. */
static void cacheAdd(const char *name, const char *path, int priority) {
  if (stdlibCacheCount >= MAX_STDLIB_MODULES) return;

  for (int i = 0; i < stdlibCacheCount; i++) {
    if (strcmp(stdlibCache[i].name, name) != 0) continue;
    if (priority > stdlibCache[i].priority) {
      strncpy(stdlibCache[i].path, path, sizeof(stdlibCache[i].path) - 1);
      stdlibCache[i].path[sizeof(stdlibCache[i].path) - 1] = '\0';
      stdlibCache[i].priority = priority;
      stdlibCache[i].loaded = false;
    }
    return;
  }

  strncpy(stdlibCache[stdlibCacheCount].name, name, sizeof(stdlibCache[stdlibCacheCount].name) - 1);
  stdlibCache[stdlibCacheCount].name[sizeof(stdlibCache[stdlibCacheCount].name) - 1] = '\0';
  strncpy(stdlibCache[stdlibCacheCount].path, path, sizeof(stdlibCache[stdlibCacheCount].path) - 1);
  stdlibCache[stdlibCacheCount].path[sizeof(stdlibCache[stdlibCacheCount].path) - 1] = '\0';
  stdlibCache[stdlibCacheCount].priority = priority;
  stdlibCache[stdlibCacheCount].loaded = false;
  stdlibCacheCount++;
}

/**
 * Scan a directory for .rp files and subdirectories.
 * - Top-level .rp files -> cached as module name
 * - Subdirectories with index.rp -> cached as dir name
 */
static void scanDir(const char *dirpath, int priority) {
  DIR *dir = opendir(dirpath);
  if (!dir) return;

  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (stdlibCacheCount >= MAX_STDLIB_MODULES) break;

    /* Skip . and .. */
    if (entry->d_name[0] == '.') continue;

    char filepath[1024];
    snprintf(filepath, sizeof(filepath), "%s/%s", dirpath, entry->d_name);

    struct stat st;
    if (stat(filepath, &st) != 0) continue;

    if (S_ISREG(st.st_mode)) {
      /* Top-level .rp file -> cache as module name */
      if (!isRpFile(entry->d_name)) continue;
      char *moduleName = moduleNameFromFilename(entry->d_name);
      if (!moduleName) continue;
      cacheAdd(moduleName, filepath, priority);
      free(moduleName);
    } else if (S_ISDIR(st.st_mode)) {
      /* Subdirectory -> check for index.rp */
      char indexpath[2048];
      snprintf(indexpath, sizeof(indexpath), "%s/index.rp", filepath);
      struct stat ist;
      if (stat(indexpath, &ist) == 0 && S_ISREG(ist.st_mode)) {
        /* A package directory wins over a same-named top-level file. */
        cacheAdd(entry->d_name, indexpath, priority + 1);
      }
    }
  }

  closedir(dir);
}

/**
 * Muat cache modul dari satu lokasi: ~/.rupa.
 *
 * Arsip ~/.rupa/rupa_modules<ext> adalah sumber utama. Bila arsip belum
 * ada, arsip embedded dari satria ditulis ke lokasi yang sama sebagai
 * bootstrap. Semua arsip diekstrak ke ~/.rupa/extracted (tidak memakai
 * /tmp); stdlib development fixture tidak pernah di-scan saat runtime.
 */
static void stdlibLoaderLoad(void) {
  stdlibCacheCount = 0;

  char modulesDir[1024];
  if (!getModulesDir(modulesDir, sizeof(modulesDir))) return;

  char extracted[1200];
  if (!rupaCat3(extracted, sizeof(extracted), modulesDir, "/extracted", "")) return;

  char *archive = getGlobalArchive();
  if (archive) {
    if (extractArchive(archive, extracted) == 0) {
      rupaCopyStr(extractedModulesDir, sizeof(extractedModulesDir), extracted);
      scanDir(extracted, 1);
    }
    free(archive);
    return;
  }

  /* Tidak ada arsip di disk: ekstrak arsip embedded ke ~/.rupa. */
  if (extractEmbeddedArchive(modulesDir) == 0) {
    rupaCopyStr(extractedModulesDir, sizeof(extractedModulesDir), extracted);
    scanDir(extracted, 1);
  }
}

/**
 * Initialize module loader.
 * Called once at startup.
 */
void stdlibLoaderInit(void) { stdlibLoaderLoad(); }

/**
 * Refresh stdlib cache after adding/removing packages.
 */
void stdlibLoaderRefresh(void) { stdlibLoaderLoad(); }

/**
 * Find a stdlib module by name.
 */
const char *stdlibFindModule(const char *name) {
  if (!name) return NULL;

  for (int i = 0; i < stdlibCacheCount; i++) {
    if (strcmp(stdlibCache[i].name, name) == 0) {
      return stdlibCache[i].path;
    }
  }
  return NULL;
}

/* Find a package index by its public namespace name. A package directory
 * and its namespace do not have to share the same name, e.g.
 * `stdlib/database/index.rp` exposes `namespace db`. */
const char *stdlibFindNamespace(const char *name) {
  if (!name) return NULL;

  for (int i = 0; i < stdlibCacheCount; i++) {
    const char *path = stdlibCache[i].path;
    size_t len = strlen(path);
    if (len < 10 || strcmp(path + len - 9, "/index.rp") != 0) continue;

    FILE *f = fopen(path, "r");
    if (!f) continue;

    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
      char ns[128];
      if (sscanf(line, " namespace %127[^ {\t\r\n]", ns) == 1 && strcmp(ns, name) == 0) {
        found = true;
        break;
      }
    }
    fclose(f);

    if (found) return path;
  }

  return NULL;
}

/**
 * Get the count of cached stdlib modules.
 */
int stdlibModuleCount(void) {
  return stdlibCacheCount;
}

/**
 * Nama modul cache ke-index (untuk modhelp()).
 */
const char *stdlibModuleName(int index) {
  if (index < 0 || index >= stdlibCacheCount) return NULL;
  return stdlibCache[index].name;
}

/**
 * Muat modul Rupamod package dari cache loader.
 */
RuntimeValue stdlibLoadModule(const char *name, Error *error) {
  const char *path = stdlibFindModule(name);
  if (!path) return valueNull();
  return loadModuleFileError(path, false, error);
}

/**
 * Cleanup extracted stdlib directory (cache di dalam ~/.rupa).
 */
void stdlibLoaderCleanup(void) {
  if (extractedModulesDir[0] != '\0' && fileExists(extractedModulesDir)) {
    removeDir(extractedModulesDir);
    extractedModulesDir[0] = '\0';
  }
}
