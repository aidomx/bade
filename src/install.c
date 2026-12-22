#include <bade.h>

/* Package CLI management — uses package utilities from package.c.
 * Contains add and remove operations for the single module archive at
 * ~/.rupa/rupa_modules<ext>. */

/* External declarations from package.c (prefix `pkg` — versi manager/
   package.c memakai nama tanpa prefix; bentrok bila sama). */
extern bool pkgPathExists(const char *path);

#undef MAX_CMD_LENGTH
#undef MAX_PKGDIR_LENGTH
#undef MAX_VERSIONFILE_LENGTH
#define MAX_CMD_LENGTH 16384
#define MAX_PKGDIR_LENGTH 4096
#define MAX_VERSIONFILE_LENGTH 4096

static void showUsage(void) {
  fprintf(stderr, "Usage: bade <command> [args]\n\n");
  fprintf(stderr, "Module management:\n");
  fprintf(stderr, "  bade add | install <package> <path>     Add to ~/.rupa\n");
  fprintf(stderr, "  bade add | install <directory>          Auto-detect name\n");
  fprintf(stderr, "  bade remove <package>                   Remove from ~/.rupa\n");
  fprintf(stderr, "\nArchive:\n");
  fprintf(stderr, "  ~/.rupa/rupa_modules<ext>\n");
}

/* Pilih arsip yang sudah ada di ~/.rupa; bila belum ada, pakai
   ~/.rupa/rupa_modules.tar. Caller membebaskan hasil malloc. */
static char *moduleArchivePath(char *buf, size_t bufSize) {
  char modulesDir[1200];
  if (!getModulesDir(modulesDir, sizeof(modulesDir))) {
    fprintf(stderr, "Error: HOME/USERPROFILE is not set.\n");
    return NULL;
  }
  char *found = getGlobalArchive();
  if (found) return found;
  if (snprintf(buf, bufSize, "%s/rupa_modules.tar", modulesDir) >= (int)bufSize) {
    fprintf(stderr, "Error: module archive path is too long.\n");
    return NULL;
  }
  char *copy = malloc(strlen(buf) + 1);
  if (!copy) return NULL;
  strcpy(copy, buf);
  return copy;
}

static int addPackage(const char *packageName, const char *sourcePath,
                      const char *version) {
  char archiveBuf[1200];
  char *archivePath = moduleArchivePath(archiveBuf, sizeof(archiveBuf));
  if (!archivePath) return -1;

  char modulesDir[1024];
  if (!getModulesDir(modulesDir, sizeof(modulesDir))) {
    free(archivePath);
    return -1;
  }

  char tempDir[1200];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "%.900s/.add-%d", modulesDir, getpid());

  if (pkgPathExists(archivePath)) {
    snprintf(cmd, MAX_CMD_LENGTH, "mkdir -p \"%s\" && tar %s \"%s\" -C \"%s\" 2>/dev/null",
             tempDir, stdlibArchiveReadFlags(archivePath), archivePath, tempDir);
    rupaRunShell(cmd);
  } else {
    snprintf(cmd, MAX_CMD_LENGTH, "mkdir -p \"%s\"", tempDir);
    rupaRunShell(cmd);
  }

  char pkgDir[MAX_PKGDIR_LENGTH];
  snprintf(pkgDir, MAX_PKGDIR_LENGTH, "%s/%s", tempDir, packageName);

  snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", pkgDir);
  rupaRunShell(cmd);

  snprintf(cmd, MAX_CMD_LENGTH, "cp -r \"%s\" \"%s\"", sourcePath, pkgDir);
  if (rupaRunShell(cmd) != 0) {
    fprintf(stderr, "Error: Failed to copy package from %s\n", sourcePath);
    snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", tempDir);
    rupaRunShell(cmd);
    free(archivePath);
    return -1;
  }

  char versionFile[MAX_VERSIONFILE_LENGTH + 16];
  snprintf(versionFile, sizeof(versionFile), "%s/.version", pkgDir);
  FILE *fp = fopen(versionFile, "w");
  if (fp) {
    fprintf(fp, "%s", version);
    fclose(fp);
  }

  snprintf(cmd, MAX_CMD_LENGTH, "mkdir -p \"%s\"", modulesDir);
  rupaRunShell(cmd);

  snprintf(cmd, MAX_CMD_LENGTH, "tar %s \"%s\" -C \"%s\" .",
           stdlibArchiveWriteFlags(archivePath), archivePath, tempDir);
  if (rupaRunShell(cmd) != 0) {
    fprintf(stderr, "Error: Failed to create archive\n");
    snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", tempDir);
    rupaRunShell(cmd);
    free(archivePath);
    return -1;
  }

  snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", tempDir);
  rupaRunShell(cmd);

  printf("Package '%s' (v%s) added to %s.\n", packageName, version, archivePath);
  free(archivePath);

  stdlibLoaderRefresh();

  return 0;
}

static int removePackage(const char *packageName) {
  char archiveBuf[1200];
  char *archivePath = moduleArchivePath(archiveBuf, sizeof(archiveBuf));
  if (!archivePath) return -1;

  if (!pkgPathExists(archivePath)) {
    fprintf(stderr, "No archive found.\n");
    free(archivePath);
    return 1;
  }

  char modulesDir[1024];
  if (!getModulesDir(modulesDir, sizeof(modulesDir))) {
    free(archivePath);
    return -1;
  }

  char tempDir[1200];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "%.900s/.rm-%d", modulesDir, getpid());
  snprintf(cmd, MAX_CMD_LENGTH, "mkdir -p \"%s\" && tar %s \"%s\" -C \"%s\" 2>/dev/null",
           tempDir, stdlibArchiveReadFlags(archivePath), archivePath, tempDir);
  rupaRunShell(cmd);

  char pkgDir[MAX_PKGDIR_LENGTH];
  snprintf(pkgDir, MAX_PKGDIR_LENGTH, "%s/%s", tempDir, packageName);
  struct stat st;
  if (stat(pkgDir, &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "Package '%s' not found.\n", packageName);
    snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", tempDir);
    rupaRunShell(cmd);
    free(archivePath);
    return 1;
  }

  snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", pkgDir);
  rupaRunShell(cmd);

  snprintf(cmd, MAX_CMD_LENGTH, "tar %s \"%s\" -C \"%s\" .",
           stdlibArchiveWriteFlags(archivePath), archivePath, tempDir);
  if (rupaRunShell(cmd) != 0) {
    fprintf(stderr, "Error: Failed to update archive\n");
    snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", tempDir);
    rupaRunShell(cmd);
    free(archivePath);
    return -1;
  }

  snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", tempDir);
  rupaRunShell(cmd);

  printf("Package '%s' removed.\n", packageName);
  free(archivePath);

  stdlibLoaderRefresh();

  return 0;
}

int stdlibManage(const char *args[], int length) {
  if (length < 1) {
    showUsage();
    return 1;
  }

  const char *command = args[0];

  if (strcmp(command, "install") == 0 || strcmp(command, "add") == 0) {
    /* -g lama diterima, tetapi semua paket masuk ke ~/.rupa. */
    int argStart = 1;
    if (length > 1 && strcmp(args[1], "-g") == 0) argStart = 2;

    if (length - argStart < 1) {
      fprintf(stderr, "Usage: bade add | install <package> <path> [version]\n");
      fprintf(stderr, "       bade add | install <directory>\n");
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
        fprintf(stderr, "Usage: bade add | install <package> <path> [version]\n");
        return 1;
      }
      packageName = args[argStart];
      sourcePath = args[argStart + 1];
      if (length - argStart > 2) version = args[argStart + 2];
    }

    return addPackage(packageName, sourcePath, version);
  }

  if (strcmp(command, "remove") == 0) {
    int argStart = 1;
    if (length > 1 && strcmp(args[1], "-g") == 0) argStart = 2;

    if (length - argStart < 1) {
      fprintf(stderr, "Usage: bade remove <package>\n");
      return 1;
    }

    return removePackage(args[argStart]);
  }

  fprintf(stderr, "Unknown command: %s\n", command);
  showUsage();
  return 1;
}
