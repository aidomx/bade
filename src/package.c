#include <bade.h>

/* Package utilities — extracted from install.c for modularity.
 * Contains path checking, JSON reading, and archive listing.
 * CLI management remains in install.c.
 *
 * NOTE: fungsi di sini diberi prefix `pkg` — bade juga memuat
 * manager/package.c dengan fungsi bernama sama; tanpa prefix,
 * link libbade.so/bin/bade gagal "multiple definition". */

bool pkgPathExists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

bool pkgReadJsonString(const char *json, const char *key, char *out, size_t outSize) {
  char *pattern = gccalloc(MAX_PATTERN_LENGTH, sizeof(char));
  snprintf(pattern, MAX_PATTERN_LENGTH, "\"%s\"", key);

  const char *pos = strstr(json, pattern);
  if (!pos) return false;

  pos = strchr(pos + strlen(pattern), ':');
  if (!pos) return false;
  pos++;

  while (*pos == ' ' || *pos == '\t')
    pos++;

  if (*pos != '"') return false;
  pos++;

  size_t i = 0;
  while (*pos && *pos != '"' && i < outSize - 1) {
    out[i++] = *pos++;
  }
  out[i] = '\0';
  return i > 0;
}

bool pkgReadModuleJson(const char *dir, char *name, size_t nameSize, char *version, size_t versionSize,
                    char *author, size_t authorSize, char *description, size_t descSize) {
  char *path = gccalloc(MAX_PATH_LENGTH, sizeof(char));
  snprintf(path, MAX_PATH_LENGTH, "%s/module.json", dir);

  FILE *f = fopen(path, "r");
  if (!f) return false;

  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);

  char *json = malloc(size + 1);
  if (!json) {
    fclose(f);
    return false;
  }
  if (size < 0 || fread(json, 1, (size_t)size, f) != (size_t)size) {
    free(json);
    fclose(f);
    return false;
  }
  json[size] = '\0';
  fclose(f);

  bool ok = true;
  if (name) ok = ok && pkgReadJsonString(json, "name", name, nameSize);
  if (version) ok = ok && pkgReadJsonString(json, "version", version, versionSize);
  if (author) ok = ok && pkgReadJsonString(json, "author", author, authorSize);
  if (description) ok = ok && pkgReadJsonString(json, "description", description, descSize);

  free(json);
  return ok;
}

int pkgListArchive(const char *archivePath, const char *label) {
  if (!pkgPathExists(archivePath)) {
    printf("%s: No archive found.\n", label);
    return 0;
  }

  char modulesDir[MAX_PATH_LENGTH];
  if (!getModulesDir(modulesDir, sizeof(modulesDir))) {
    fprintf(stderr, "Error: HOME/USERPROFILE is not set.\n");
    return 1;
  }
  char *extractDir = gccalloc(MAX_EXTRACT_LENGTH + 32, sizeof(char));
  snprintf(extractDir, MAX_EXTRACT_LENGTH + 32, "%s/.pkg-%d", modulesDir, getpid());

  char *cmd = gccalloc(MAX_CMD_LENGTH, sizeof(char));
  snprintf(cmd, MAX_CMD_LENGTH, "mkdir -p \"%s\" && tar %s \"%s\" -C \"%s\" 2>/dev/null",
           extractDir, stdlibArchiveReadFlags(archivePath), archivePath, extractDir);
  rupaRunShell(cmd);

  printf("%s:\n", label);
  snprintf(cmd, MAX_CMD_LENGTH, "ls -1 \"%s\"", extractDir);
  int ret = rupaRunShell(cmd);

  snprintf(cmd, MAX_CMD_LENGTH, "rm -rf \"%s\"", extractDir);
  rupaRunShell(cmd);

  return ret;
}
