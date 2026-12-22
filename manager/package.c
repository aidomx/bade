#include <bade.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BADE_MAX_PATTERN_LENGTH 512
#define BADE_MAX_PATH_LENGTH 4096
#define BADE_MAX_EXTRACT_LENGTH 4096
#define BADE_MAX_CMD_LENGTH 16384

bool pathExists(const char *path) {
  struct stat st;
  return path && stat(path, &st) == 0;
}

bool readJsonString(const char *json, const char *key, char *out, size_t outSize) {
  if (!json || !key || !out || outSize == 0) return false;

  char pattern[BADE_MAX_PATTERN_LENGTH];
  int n = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  if (n < 0 || (size_t)n >= sizeof(pattern)) return false;

  const char *pos = strstr(json, pattern);
  if (!pos) return false;
  pos = strchr(pos + strlen(pattern), ':');
  if (!pos) return false;
  pos++;
  while (*pos == ' ' || *pos == '\t' || *pos == '\r' || *pos == '\n') pos++;
  if (*pos != '"') return false;
  pos++;

  size_t i = 0;
  while (*pos && *pos != '"' && i + 1 < outSize) out[i++] = *pos++;
  out[i] = '\0';
  return i > 0;
}

bool readModuleJson(const char *dir, char *name, size_t nameSize,
                    char *version, size_t versionSize, char *author,
                    size_t authorSize, char *description, size_t descSize) {
  if (!dir) return false;

  char path[BADE_MAX_PATH_LENGTH];
  if (snprintf(path, sizeof(path), "%s/module.json", dir) >= (int)sizeof(path))
    return false;

  FILE *f = fopen(path, "r");
  if (!f) return false;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return false;
  }
  long size = ftell(f);
  if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return false;
  }

  char *json = malloc((size_t)size + 1);
  if (!json) {
    fclose(f);
    return false;
  }
  size_t got = fread(json, 1, (size_t)size, f);
  fclose(f);
  json[got] = '\0';

  bool ok = true;
  if (name) ok = ok && readJsonString(json, "name", name, nameSize);
  if (version) ok = ok && readJsonString(json, "version", version, versionSize);
  if (author) ok = ok && readJsonString(json, "author", author, authorSize);
  if (description) ok = ok && readJsonString(json, "description", description, descSize);

  free(json);
  return ok;
}

int listArchive(const char *archivePath, const char *label) {
  if (!archivePath || !label) return 1;
  if (!pathExists(archivePath)) {
    printf("%s: No archive found.\n", label);
    return 0;
  }

  char modulesDir[BADE_MAX_PATH_LENGTH];
  char extractDir[BADE_MAX_EXTRACT_LENGTH + 64];
  char cmd[BADE_MAX_CMD_LENGTH];
  if (!getModulesDir(modulesDir, sizeof(modulesDir))) {
    fprintf(stderr, "Error: HOME/USERPROFILE is not set.\n");
    return 1;
  }
  snprintf(extractDir, sizeof(extractDir), "%s/.list-%ld", modulesDir, (long)getpid());

  /* Flag tar sesuai kompresi arsip (xzf gzip, xJf xz, xjf bzip2, xf tar
     murni) — ekstensi kini fleksibel (~/.rupa/rupa_modules.tar bisa murni
     tar tanpa gzip). */
  const char *flags = "xf";
  size_t alen = strlen(archivePath);
  if (alen >= 3 && (strcmp(archivePath + alen - 3, ".gz") == 0 ||
                    strcmp(archivePath + alen - 4, ".tgz") == 0))
    flags = "xzf";
  else if (alen >= 3 && strcmp(archivePath + alen - 3, ".xz") == 0)
    flags = "xJf";
  else if (alen >= 4 && strcmp(archivePath + alen - 4, ".bz2") == 0)
    flags = "xjf";

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" && mkdir -p \"%s\" && tar %s \"%s\" -C \"%s\" 2>/dev/null",
           extractDir, extractDir, flags, archivePath, extractDir);
  if (rupaRunShell(cmd) != 0) {
    fprintf(stderr, "Error: failed to read archive '%s'.\n", archivePath);
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", extractDir);
    rupaRunShell(cmd);
    return 1;
  }

  printf("%s:\n", label);
  fflush(stdout);
  snprintf(cmd, sizeof(cmd), "find \"%s\" -mindepth 1 -maxdepth 1 -type d -printf '%%f\\n' 2>/dev/null | sort", extractDir);
  int ret = rupaRunShell(cmd);

  snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", extractDir);
  rupaRunShell(cmd);
  return ret == 0 ? 0 : 1;
}
