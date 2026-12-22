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
#undef MAX_TMPDIR_LENGTH
#undef MAX_PKGDIR_LENGTH
#undef MAX_CMD_LENGTH
#undef MAX_VERSIONFILE_LENGTH
#define MAX_TMPDIR_LENGTH 4096
#define MAX_PKGDIR_LENGTH 4096
#define MAX_CMD_LENGTH 16384
#define MAX_VERSIONFILE_LENGTH 4096

extern bool pathExists(const char *path);
extern int listArchive(const char *archivePath, const char *label);

/* Semua modul berada di satu tempat: $HOME/.rupa/rupa_modules<ext>. */
static const char *const ARCHIVE_EXTS[] = {
    ".tar.gz", ".tgz", ".tar", ".tar.xz", ".tar.bz2", ".txz", NULL};

static bool archiveBase(char *out, size_t n) {
  char dir[MAX_TMPDIR_LENGTH];
  if (!getModulesDir(dir, sizeof(dir))) return false;
  return snprintf(out, n, "%s/rupa_modules", dir) < (int)n;
}

static char *findArchive(const char *base) {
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

static void showUsage(void) {
  fprintf(stderr, "Usage: bade <command> [args]\n\n");
  fprintf(stderr, "Module management:\n");
  fprintf(stderr, "  bade add | install <name> <path> [version]\n");
  fprintf(stderr, "  bade add | install <directory>\n");
  fprintf(stderr, "  bade update <name> <path> [version]\n");
  fprintf(stderr, "  bade remove | delete <name>\n");
  fprintf(stderr, "  bade list\n\n");
  fprintf(stderr, "Archive (ekstensi: tar.gz, tgz, tar, tar.xz, tar.bz2):\n");
  fprintf(stderr, "  ~/.rupa/rupa_modules<ext>\n");
}

static int archiveExtract(const char *archivePath, const char *dir) {
  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\" && tar %s \"%s\" -C \"%s\" 2>/dev/null",
           dir, stdlibArchiveReadFlags(archivePath), archivePath, dir);
  return rupaRunShell(cmd);
}

static int archiveWrite(const char *archivePath, const char *dir) {
  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "tar %s \"%s\" -C \"%s\" .",
           stdlibArchiveWriteFlags(archivePath), archivePath, dir);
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
                      const char *version) {
  char modulesDir[MAX_TMPDIR_LENGTH];
  char base[MAX_TMPDIR_LENGTH];
  if (!getModulesDir(modulesDir, sizeof(modulesDir)) ||
      !archiveBase(base, sizeof(base))) {
    fprintf(stderr, "Error: HOME/USERPROFILE is not set.\n");
    return 1;
  }

  /* Arsip yang sudah ada dipertahankan (ekstensinya ikut); bila belum ada,
     arsip baru memakai .tar sesuai arsip build rupa_modules. */
  char defaultArchive[MAX_TMPDIR_LENGTH + 8];
  char *archiveResolved = findArchive(base);
  const char *archivePath;
  if (archiveResolved) {
    archivePath = archiveResolved;
  } else {
    snprintf(defaultArchive, sizeof(defaultArchive), "%s.tar", base);
    archivePath = defaultArchive;
  }

  char tempDir[MAX_TMPDIR_LENGTH + 64];
  char pkgDir[MAX_PKGDIR_LENGTH];
  char versionFile[MAX_PKGDIR_LENGTH];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "%s/.add-%ld", modulesDir, (long)getpid());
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
         version && *version ? version : "1.0.0", archivePath);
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

static int archiveRemove(const char *packageName) {
  char modulesDir[MAX_TMPDIR_LENGTH];
  char base[MAX_TMPDIR_LENGTH];
  if (!getModulesDir(modulesDir, sizeof(modulesDir)) ||
      !archiveBase(base, sizeof(base))) {
    fprintf(stderr, "Error: HOME/USERPROFILE is not set.\n");
    return 1;
  }

  char *archiveResolved = findArchive(base);
  const char *archivePath = archiveResolved;
  if (!archivePath) {
    fprintf(stderr, "No archive found (~/.rupa/rupa_modules<ext>).\n");
    return 1;
  }

  char tempDir[MAX_TMPDIR_LENGTH + 64];
  char pkgDir[MAX_PKGDIR_LENGTH];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "%s/.rm-%ld", modulesDir, (long)getpid());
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

  /* -g dari versi lama diterima tetapi tidak lagi membedakan lokasi. */
  int argStart = 1;
  if (length > 1 && strcmp(args[1], "-g") == 0) argStart = 2;

  if (strcmp(command, "list") == 0) {
    if (length > 1 && strcmp(args[1], "-g") != 0) {
      fprintf(stderr, "Usage: bade list\n");
      return 1;
    }
    char base[MAX_TMPDIR_LENGTH];
    char *archivePath = NULL;
    if (!archiveBase(base, sizeof(base))) {
      fprintf(stderr, "Error: HOME/USERPROFILE is not set.\n");
      return 1;
    }
    archivePath = findArchive(base);
    char label[MAX_CMD_LENGTH];
    snprintf(label, sizeof(label), "Modules (~/.rupa/rupa_modules<ext>)");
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
      fprintf(stderr, "Usage: bade remove <name>\n");
      return 1;
    }
    return archiveRemove(args[argStart]);
  }

  if (strcmp(command, "add") == 0 || strcmp(command, "install") == 0 ||
      strcmp(command, "update") == 0) {
    if (length - argStart < 1) {
      fprintf(stderr, "Usage: bade %s <name> <path> [version]\n",
              command);
      fprintf(stderr, "       bade %s <directory>\n", command);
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
        fprintf(stderr, "Usage: bade %s <name> <path> [version]\n", command);
        return 1;
      }
      packageName = args[argStart];
      sourcePath = args[argStart + 1];
      if (length - argStart > 2) version = args[argStart + 2];
    }

    return archiveAdd(packageName, sourcePath, version);
  }

  fprintf(stderr, "Unknown command: %s\n", command);
  showUsage();
  return 1;
}
