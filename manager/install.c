#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOCAL_ARCHIVE "modules/rupa_modules.tar.gz"
#define MAX_TMPDIR_LENGTH 4096
#define MAX_PKGDIR_LENGTH 4096
#define MAX_CMD_LENGTH 16384
#define MAX_VERSIONFILE_LENGTH 4096

extern bool pathExists(const char *path);
extern int listArchive(const char *archivePath, const char *label);

static char *getGlobalArchive(void) {
  const char *home = getenv("HOME");
  if (!home || !*home) return NULL;

  size_t len = strlen(home) + strlen("/.rupa/rupa_modules.tar.gz") + 1;
  char *path = malloc(len);
  if (!path) return NULL;
  snprintf(path, len, "%s/.rupa/rupa_modules.tar.gz", home);
  return path;
}

static void showUsage(void) {
  fprintf(stderr, "Usage: bade <command> [args]\n\n");
  fprintf(stderr, "Module management:\n");
  fprintf(stderr, "  bade add | install [-g] <name> <path> [version]\n");
  fprintf(stderr, "  bade add | install [-g] <directory>\n");
  fprintf(stderr, "  bade update [-g] <name> <path> [version]\n");
  fprintf(stderr, "  bade remove | delete [-g] <name>\n");
  fprintf(stderr, "  bade list [-g]\n\n");
  fprintf(stderr, "Archives:\n");
  fprintf(stderr, "  Local:  ./%s\n", LOCAL_ARCHIVE);
  fprintf(stderr, "  Global: ~/.rupa/rupa_modules.tar.gz\n");
}

static int archiveExtract(const char *archivePath, const char *dir) {
  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\" && tar xzf \"%s\" -C \"%s\" 2>/dev/null",
           dir, archivePath, dir);
  return system(cmd);
}

static int archiveWrite(const char *archivePath, const char *dir) {
  char cmd[MAX_CMD_LENGTH];
  snprintf(cmd, sizeof(cmd), "tar czf \"%s\" -C \"%s\" .", archivePath, dir);
  return system(cmd);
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
  return system(cmd) == 0 ? 0 : 1;
}

static int archiveAdd(const char *packageName, const char *sourcePath,
                      bool global, const char *version) {
  char *globalPath = global ? getGlobalArchive() : NULL;
  const char *archivePath = global ? globalPath : LOCAL_ARCHIVE;
  if (global && !archivePath) {
    fprintf(stderr, "Error: HOME is not set.\n");
    return 1;
  }

  char tempDir[MAX_TMPDIR_LENGTH];
  char pkgDir[MAX_PKGDIR_LENGTH];
  char versionFile[MAX_PKGDIR_LENGTH];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "/tmp/bade-add-%ld", (long)getpid());
  snprintf(pkgDir, sizeof(pkgDir), "%s/%s", tempDir, packageName);

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\"", tempDir, tempDir);
  if (system(cmd) != 0) goto fail;

  if (pathExists(archivePath) && archiveExtract(archivePath, tempDir) != 0) goto fail;

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && cp -r \"%s\" \"%s\"", pkgDir, sourcePath, pkgDir);
  if (system(cmd) != 0) {
    fprintf(stderr, "Error: failed to copy module from %s\n", sourcePath);
    goto fail;
  }

  snprintf(versionFile, sizeof(versionFile), "%s/.version", pkgDir);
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
  system(cmd);
  free(globalPath);
  return 0;

fail:
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  system(cmd);
  free(globalPath);
  return 1;
}

static int archiveRemove(const char *packageName, bool global) {
  char *globalPath = global ? getGlobalArchive() : NULL;
  const char *archivePath = global ? globalPath : LOCAL_ARCHIVE;
  if (global && !archivePath) {
    fprintf(stderr, "Error: HOME is not set.\n");
    return 1;
  }
  if (!pathExists(archivePath)) {
    fprintf(stderr, "No archive found.\n");
    free(globalPath);
    return 1;
  }

  char tempDir[MAX_TMPDIR_LENGTH];
  char pkgDir[MAX_PKGDIR_LENGTH];
  char cmd[MAX_CMD_LENGTH];
  snprintf(tempDir, sizeof(tempDir), "/tmp/bade-rm-%ld", (long)getpid());
  snprintf(pkgDir, sizeof(pkgDir), "%s/%s", tempDir, packageName);

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\"", tempDir, tempDir);
  if (system(cmd) != 0 || archiveExtract(archivePath, tempDir) != 0) goto fail;

  struct stat st;
  if (stat(pkgDir, &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "Module '%s' not found.\n", packageName);
    goto fail;
  }

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", pkgDir);
  if (system(cmd) != 0 || archiveWrite(archivePath, tempDir) != 0) goto fail;

  printf("Module '%s' removed.\n", packageName);
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  system(cmd);
  free(globalPath);
  return 0;

fail:
  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tempDir);
  system(cmd);
  free(globalPath);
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
    char *globalPath = global ? getGlobalArchive() : NULL;
    int result;
    if (global) {
      result = globalPath
                   ? listArchive(globalPath, "Global modules (~/.rupa/rupa_modules.tar.gz)")
                   : 1;
    } else {
      result = listArchive(LOCAL_ARCHIVE, "Local modules (./modules/rupa_modules.tar.gz)");
    }
    free(globalPath);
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
