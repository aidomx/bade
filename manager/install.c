#include <bade.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Nilai manager sengaja berbeda dari default core (include/core/limit.h,
 * manifest.h): arsip/tmpdir/perintah shell manager lebih besar. Di-#undef
 * eksplisit agar override ini jelas, bukan redefinisi tak sengaja. */
#undef LOCAL_ARCHIVE
#undef MAX_TMPDIR_LENGTH
#undef MAX_PKGDIR_LENGTH
#undef MAX_CMD_LENGTH
#undef MAX_VERSIONFILE_LENGTH
#define LOCAL_ARCHIVE "modules/rupa_modules"
#define GLOBAL_ARCHIVE "~/.rupa/rupa_modules"
#define MAX_TMPDIR_LENGTH 4096
#define MAX_PKGDIR_LENGTH 4096
#define MAX_CMD_LENGTH 16384
#define MAX_VERSIONFILE_LENGTH 4096

extern bool pathExists(const char *path);
extern int listArchive(const char *archivePath, const char *label);

/*
 * Deteksi arsip module multi-ekstensi (LOCAL_ARCHIVE/GLOBAL_ARCHIVE adalah
 * BASENAME tanpa akhiran): kandidat diurut dari yang paling umum.
 * Ditemukan pertama -> ditulis ke out (malloc, caller-free). NULL bila
 * tidak ada yang ada.
 */
static const char *const ARCHIVE_EXTS[] = {
    ".tar.gz", ".tgz", ".tar", ".tar.xz", ".tar.bz2", ".txz", NULL};

static char *findArchive(const char *base) {
  if (strncmp(base, "~/", 2) == 0) {
    const char *home = getenv("HOME");
    if (!home || !*home) return NULL;
    static char homeBase[MAX_TMPDIR_LENGTH];
    snprintf(homeBase, sizeof(homeBase), "%s/%s", home, base + 2);
    base = homeBase;
  }
  for (int i = 0; ARCHIVE_EXTS[i]; i++) {
    char cand[MAX_TMPDIR_LENGTH];
    rupaCat3(cand, sizeof(cand), base, NULL, ARCHIVE_EXTS[i]);
    if (pathExists(cand)) {
      char *found = malloc(strlen(cand) + 1);
      if (!found) return NULL;
      strcpy(found, cand);
      return found;
    }
  }
  return NULL;
}

/* Flag ekstrak sesuai kompresi: xzf gzip (.gz/.tgz), xJf xz, xjf bzip2,
   xf tar murni. Untuk tulis ulang, arsip baru mengikuti ekstensi arsip
   yang dipilih (archiveWriteFlags). */
static const char *archiveReadFlags(const char *path) {
  size_t l = strlen(path);
  const char *p3 = l >= 3 ? path + l - 3 : "";
  const char *p4 = l >= 4 ? path + l - 4 : "";
  if (strcmp(p3, ".gz") == 0 || strcmp(p4, ".tgz") == 0) return "xzf";
  if (strcmp(p3, ".xz") == 0 || strcmp(p4, ".txz") == 0) return "xJf";
  if (strcmp(p4, ".bz2") == 0) return "xjf";
  return "xf";
}

static const char *archiveWriteFlags(const char *path) {
  size_t l = strlen(path);
  const char *p3 = l >= 3 ? path + l - 3 : "";
  const char *p4 = l >= 4 ? path + l - 4 : "";
  if (strcmp(p3, ".gz") == 0 || strcmp(p4, ".tgz") == 0) return "czf";
  if (strcmp(p3, ".xz") == 0 || strcmp(p4, ".txz") == 0) return "cJf";
  if (strcmp(p4, ".bz2") == 0) return "cjf";
  return "cf";
}

static void showUsage(void) {
  fprintf(stderr, "Usage: bade <command> [args]\n\n");
  fprintf(stderr, "Module management:\n");
  fprintf(stderr, "  bade add | install [-g] <name> <path> [version]\n");
  fprintf(stderr, "  bade add | install [-g] <directory>\n");
  fprintf(stderr, "  bade update [-g] <name> <path> [version]\n");
  fprintf(stderr, "  bade remove | delete [-g] <name>\n");
  fprintf(stderr, "  bade list [-g]\n\n");
  fprintf(stderr, "Archives (ekstensi: tar.gz, tgz, tar, tar.xz, tar.bz2):\n");
  fprintf(stderr, "  Local:  ./%s<ext>\n", LOCAL_ARCHIVE);
  fprintf(stderr, "  Global: ~/.rupa/rupa_modules<ext>\n");
}

static int archiveExtract(const char *archivePath, const char *dir) {
  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\" && tar %s \"%s\" -C \"%s\" 2>/dev/null",
           dir, archiveReadFlags(archivePath), archivePath, dir);
  return rupaRunShell(cmd);
}

static int archiveWrite(const char *archivePath, const char *dir) {
  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "tar %s \"%s\" -C \"%s\" .", archiveWriteFlags(archivePath),
           archivePath, dir);
  return rupaRunShell(cmd);
}

static int ensureArchiveParent(const char *archivePath) {
  char dir[MAX_TMPDIR_LENGTH];
  const char *slash = strrchr(archivePath, '/');
  if (!slash) return 0;

  size_t len = (size_t)(slash - archivePath);
  if (len == 0 || len >= sizeof(dir)) return 1;
  memcpy(dir, archivePath, len);
  dir[len] = '\0';

  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\"", dir);
  return rupaRunShell(cmd) == 0 ? 0 : 1;
}

static int archiveAdd(const char *packageName, const char *sourcePath,
                      bool global, const char *version) {
  /* Resolusi arsip eksisting (multi-ekstensi); untuk add, bila tidak ada,
     arsip baru dibuat dengan ekstensi default .tar.gz. */
  char *archiveResolved = findArchive(global ? GLOBAL_ARCHIVE : LOCAL_ARCHIVE);
  const char *archivePath = archiveResolved ? archiveResolved : (global ? GLOBAL_ARCHIVE : LOCAL_ARCHIVE);
  if (global && strncmp(GLOBAL_ARCHIVE, "~/", 2) == 0 && !getenv("HOME")) {
    fprintf(stderr, "Error: HOME is not set.\n");
    free(archiveResolved);
    return 1;
  }

  char tempDir[MAX_TMPDIR_LENGTH];
  char pkgDir[MAX_PKGDIR_LENGTH];
  char versionFile[MAX_PKGDIR_LENGTH];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "/tmp/bade-add-%ld", (long)getpid());
  int n = snprintf(pkgDir, sizeof(pkgDir), "%s/%s", tempDir, packageName);
  if (n < 0 || n >= (int)sizeof(pkgDir)) goto fail;

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\"", tempDir, tempDir);
  if (rupaRunShell(cmd) != 0) goto fail;

  if (pathExists(archivePath) && archiveExtract(archivePath, tempDir) != 0) goto fail;

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && cp -r \"%s\" \"%s\"", pkgDir, sourcePath, pkgDir);
  if (rupaRunShell(cmd) != 0) {
    fprintf(stderr, "Error: failed to copy module from %s\n", sourcePath);
    goto fail;
  }

  int vn = snprintf(versionFile, sizeof(versionFile), "%s/.version", pkgDir);
  if (vn < 0 || vn >= (int)sizeof(versionFile)) goto fail;
  FILE *fp = fopen(versionFile, "w");
  if (!fp) {
    fprintf(stderr, "Error: failed to write module version.\n");
    goto fail;
  }
  fprintf(fp, "%s", version && *version ? version : "1.0.0");
  fclose(fp);

  if (ensureArchiveParent(archivePath) != 0 || archiveWrite(archivePath, tempDir) != 0) {
    fprintf(stderr, "Error: failed to create archive.\n");
    goto fail;
  }

  printf("Module '%s' (v%s) added to %s.\n", packageName,
         version && *version ? version : "1.0.0", global ? "global" : "local");
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  rupaRunShell(cmd);
  free(archiveResolved);
  return 0;

fail:
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  rupaRunShell(cmd);
  free(archiveResolved);
  return 1;
}

static int archiveRemove(const char *packageName, bool global) {
  char *archiveResolved = findArchive(global ? GLOBAL_ARCHIVE : LOCAL_ARCHIVE);
  const char *archivePath = archiveResolved;
  if (global && !archivePath && !getenv("HOME")) {
    fprintf(stderr, "Error: HOME is not set.\n");
    return 1;
  }
  if (!archivePath) {
    fprintf(stderr, "No archive found (cari %s.tar[.gz|.xz|.bz2]\n", global ? "~/.rupa/rupa_modules" : "./modules/" );
    return 1;
  }

  char tempDir[MAX_TMPDIR_LENGTH];
  char pkgDir[MAX_PKGDIR_LENGTH];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "/tmp/bade-rm-%ld", (long)getpid());
  int n = snprintf(pkgDir, sizeof(pkgDir), "%s/%s", tempDir, packageName);
  if (n < 0 || n >= (int)sizeof(pkgDir)) goto fail;

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\"", tempDir, tempDir);
  if (rupaRunShell(cmd) != 0 || archiveExtract(archivePath, tempDir) != 0) goto fail;

  struct stat st;
  if (stat(pkgDir, &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "Module '%s' not found.\n", packageName);
    goto fail;
  }

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", pkgDir);
  if (rupaRunShell(cmd) != 0 || archiveWrite(archivePath, tempDir) != 0) goto fail;

  printf("Module '%s' removed.\n", packageName);
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  rupaRunShell(cmd);
  free(archiveResolved);
  return 0;

fail:
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  rupaRunShell(cmd);
  free(archiveResolved);
  return 1;
}

static int parseGlobal(const char *args[], int length, int *argStart) {
  *argStart = 1;
  if (length > 1 && strcmp(args[1], "-g") == 0) {
    *argStart = 2;
    return 1;
  }
  return 0;
}

int badeManage(const char *args[], int length) {
  if (!args || length < 1) {
    showUsage();
    return 1;
  }

  const char *command = args[0];
  if (strcmp(command, "help") == 0 || strcmp(command, "--help") == 0 || strcmp(command, "-h") == 0) {
    showUsage();
    return 0;
  }

  int argStart = 1;
  bool global = parseGlobal(args, length, &argStart) != 0;

  if (strcmp(command, "list") == 0) {
    if (length > 1 && strcmp(args[1], "-g") != 0) {
      fprintf(stderr, "Usage: bade list [-g]\n");
      return 1;
    }
    char *archivePath = findArchive(global ? GLOBAL_ARCHIVE : LOCAL_ARCHIVE);
    char label[MAX_CMD_LENGTH];
    snprintf(label, sizeof(label), "%s modules (%s)", global ? "Global" : "Local",
             global ? "~/.rupa/rupa_modules<ext>" : "./modules/rupa_modules<ext>");
    int result;
    if (!archivePath) {
      printf("%s: No archive found.\n", label);
      result = 0;
    } else {
      result = listArchive(archivePath, label);
    }
    free(archivePath);
    return result;
  }

  if (strcmp(command, "remove") == 0 || strcmp(command, "delete") == 0) {
    if (length - argStart != 1) {
      fprintf(stderr, "Usage: bade remove [-g] <name>\n");
      return 1;
    }
    return archiveRemove(args[argStart], global);
  }

  if (strcmp(command, "add") == 0 || strcmp(command, "install") == 0 ||
      strcmp(command, "update") == 0) {
    if (length - argStart < 1) {
      fprintf(stderr, "Usage: bade %s [-g] <name> <path> [version]\n",
              command);
      fprintf(stderr, "       bade %s [-g] <directory>\n", command);
      return 1;
    }

    const char *sourcePath = args[argStart];
    const char *packageName = NULL;
    const char *version = "1.0.0";
    struct stat st;

    if (stat(sourcePath, &st) == 0 && S_ISDIR(st.st_mode)) {
      const char *lastSlash = strrchr(sourcePath, '/');
      packageName = lastSlash ? lastSlash + 1 : sourcePath;
    } else {
      if (length - argStart < 2) {
        fprintf(stderr, "Usage: bade %s [-g] <name> <path> [version]\n", command);
        return 1;
      }
      packageName = args[argStart];
      sourcePath = args[argStart + 1];
      if (length - argStart > 2) version = args[argStart + 2];
    }

    return archiveAdd(packageName, sourcePath, global, version);
  }

  fprintf(stderr, "Unknown command: %s\n", command);
  showUsage();
  return 1;
}
