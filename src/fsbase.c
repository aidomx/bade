#include <bade.h>

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "rpx.h" /* fsbaseReadString — shared read helper */
/* Primitives filesystem: read/write/append/size/isDir/exists.
 * Level tinggi (readLines, copy, move, …) ditulis dalam bahasa Rupa
 * di stdlib/fs yang mem-fasade modul native ini (rupa.fsbase). */

static InterpreterResult fsError(Error *error, const char *code, const char *msg) {
  if (error)
    addError(error, (ErrorInfo){.code = (char *)code,
                                .message = (char *)msg,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INTERNAL});
  return resultFlow(FLOW_ERROR, valueNull());
}

/* ==================== File handle (fs.open) ==================== */
/* Handle = object bertag "__file" berisi pointer FILE* sebagai number.
 * Pola tag "__" sama seperti "__color"/"__spec": tidak menambah ValueType
 * baru dan otomatis tidak ikut dicetak sebagai field biasa. */

static bool fsHandleOf(RuntimeValue value, FILE **out) {
  if (value.type != VALUE_OBJECT) return false;
  RuntimeValue handle;
  if (!valueObjectGet(value, "__file", &handle)) return false;
  if (handle.type != VALUE_NUMBER || handle.as.number == 0) return false;
  *out = (FILE *)(intptr_t)handle.as.number;
  return true;
}

/* Mode yang diterima: r, w, a, r+, w+, a+, dan varian "b". */
static bool fsModeValid(const char *mode) {
  if (!mode || !*mode || strlen(mode) > 4) return false;
  if (!strchr("rwa", mode[0])) return false;
  for (size_t i = 1; mode[i]; i++)
    if (!strchr("+b", mode[i])) return false;
  return true;
}

static InterpreterResult fsOpen(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.open() expects a string path");

  const char *mode = "r";
  if (argc >= 2) {
    if (argv[1].type != VALUE_STRING || !argv[1].as.string || !fsModeValid(argv[1].as.string))
      return fsError(error, "TypeError", "fsbase.open() expects a valid mode string");
    mode = argv[1].as.string;
  }

  FILE *fp = fopen(argv[0].as.string, mode);
  if (!fp) return fsError(error, "IOError", "cannot open file");

  RuntimeValue handle = valueObject(NULL);
  valueObjectSet(&handle, "__file", valueNumber((long long)(intptr_t)fp));
  valueObjectSet(&handle, "__path", valueString(argv[0].as.string));
  valueObjectSet(&handle, "__mode", valueString(mode));
  return resultNormal(handle);
}

static InterpreterResult fsClose(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  FILE *fp = NULL;
  if (argc < 1 || !fsHandleOf(argv[0], &fp))
    return fsError(error, "TypeError", "fsbase.close() expects a file handle");
  if (fclose(fp) != 0) return fsError(error, "IOError", "close failed");
  return resultNormal(valueBoolean(true));
}

/* fseek ke offset absolut; mengembalikan offset baru. */
static InterpreterResult fsSeek(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  FILE *fp = NULL;
  if (argc < 2 || !fsHandleOf(argv[0], &fp))
    return fsError(error, "TypeError", "fsbase.seek() expects (handle, offset)");
  long long offset = 0;
  if (argv[1].type == VALUE_NUMBER)
    offset = argv[1].as.number;
  else if (argv[1].type == VALUE_DECIMAL)
    offset = (long long)argv[1].as.decimal;
  else
    return fsError(error, "TypeError", "fsbase.seek() offset must be a number");

  if (fseek(fp, (long)offset, SEEK_SET) != 0)
    return fsError(error, "IOError", "seek failed");
  long pos = ftell(fp);
  return resultNormal(valueNumber((long long)(pos < 0 ? -1 : pos)));
}

/* Baca satu baris (tanpa "\n"); null di EOF. */
static InterpreterResult fsReadLine(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  FILE *fp = NULL;
  if (argc < 1 || !fsHandleOf(argv[0], &fp))
    return fsError(error, "TypeError", "fsbase.readLine() expects a file handle");

  size_t cap = 256, len = 0;
  char *line = malloc(cap);
  if (!line) return fsError(error, "IOError", "out of memory");
  int ch;
  while ((ch = fgetc(fp)) != EOF && ch != '\n') {
    if (len + 2 > cap) {
      cap *= 2;
      char *grown = realloc(line, cap);
      if (!grown) {
        free(line);
        return fsError(error, "IOError", "out of memory");
      }
      line = grown;
    }
    line[len++] = (char)ch;
  }
  if (ch == EOF && len == 0) {
    free(line);
    return resultNormal(valueNull());
  }
  if (len > 0 && line[len - 1] == '\r') len--;
  line[len] = '\0';
  RuntimeValue result = valueString(line);
  free(line);
  return resultNormal(result);
}

/* ==================== fsbase.read(path) ==================== */
static InterpreterResult fsRead(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1)
    return fsError(error, "TypeError", "fsbase.read() expects a path or file handle");

  /* read(handle) = seluruh sisa file (seperti file.read() Python);
   * read(handle, n) = paling banyak n byte. */
  FILE *fp = NULL;
  if (fsHandleOf(argv[0], &fp)) {
    long long limit = -1;
    if (argc >= 2) {
      if (argv[1].type == VALUE_NUMBER)
        limit = argv[1].as.number;
      else if (argv[1].type == VALUE_DECIMAL)
        limit = (long long)argv[1].as.decimal;
      else
        return fsError(error, "TypeError", "fsbase.read() count must be a number");
    }
    if (limit < 0) limit = -1;

    size_t cap = 8192, len = 0;
    char *out = malloc(cap);
    if (!out) return fsError(error, "IOError", "out of memory");
    while (limit < 0 || (long long)len < limit) {
      if (len + 4097 > cap) {
        char *grown = realloc(out, cap * 2);
        if (!grown) {
          free(out);
          return fsError(error, "IOError", "out of memory");
        }
        out = grown;
        cap *= 2;
      }
      size_t want = cap - len - 1;
      if (limit >= 0) {
        size_t remain = (size_t)(limit - (long long)len);
        if (want > remain) want = remain;
      }
      size_t got = fread(out + len, 1, want, fp);
      len += got;
      if (got < want) break;
    }
    out[len] = '\0';
    RuntimeValue result = valueString(out);
    free(out);
    return resultNormal(result);
  }

  if (argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.read() expects a string path");

  return fsbaseReadString(argv[0].as.string, error);
}

/* Shared read helper — dipakai fsbase.read() dan module lain (rpx.c).
 * Return FLOW_NORMAL berisi VALUE_STRING bila sukses; error sudah
 * dicatat bila gagal. */
InterpreterResult fsbaseReadString(const char *path, Error *error) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return fsError(error, "IOError", "cannot open file for reading");

  char buf[8192];
  size_t total = 0, cap = 16384;
  char *out = malloc(cap);
  if (!out) {
    fclose(fp);
    return fsError(error, "IOError", "out of memory");
  }
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
    if (total + n + 1 > cap) {
      cap = (total + n + 1) * 2;
      char *tmp = realloc(out, cap);
      if (!tmp) {
        free(out);
        fclose(fp);
        return fsError(error, "IOError", "out of memory");
      }
      out = tmp;
    }
    memcpy(out + total, buf, n);
    total += n;
  }
  fclose(fp);
  out[total] = '\0';

  RuntimeValue result = valueString(out);
  free(out);
  return resultNormal(result);
}

/* ==================== fsbase.write(path, content) ==================== */
static InterpreterResult fsWrite(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 2 || argv[1].type != VALUE_STRING || !argv[1].as.string)
    return fsError(error, "TypeError", "fsbase.write() expects (path, content) strings");

  /* write(handle, text) — tulis ke file yang sudah dibuka. */
  FILE *handle = NULL;
  if (fsHandleOf(argv[0], &handle)) {
    size_t len = strlen(argv[1].as.string);
    size_t written = fwrite(argv[1].as.string, 1, len, handle);
    fflush(handle);
    if (written != len) return fsError(error, "IOError", "write failed");
    return resultNormal(valueNumber((long long)written));
  }

  if (argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.write() expects (path, content) strings");

  FILE *fp = fopen(argv[0].as.string, "wb");
  if (!fp) return fsError(error, "IOError", "cannot open file for writing");
  size_t len = strlen(argv[1].as.string);
  bool ok = fwrite(argv[1].as.string, 1, len, fp) == len;
  fclose(fp);
  if (!ok) return fsError(error, "IOError", "write failed");
  return resultNormal(valueBoolean(true));
}

/* ==================== fsbase.append(path, content) ==================== */
static InterpreterResult fsAppend(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 2 || argv[0].type != VALUE_STRING || !argv[0].as.string ||
      argv[1].type != VALUE_STRING || !argv[1].as.string)
    return fsError(error, "TypeError", "fsbase.append() expects (path, content) strings");

  FILE *fp = fopen(argv[0].as.string, "ab");
  if (!fp) return fsError(error, "IOError", "cannot open file for appending");
  size_t len = strlen(argv[1].as.string);
  bool ok = fwrite(argv[1].as.string, 1, len, fp) == len;
  fclose(fp);
  if (!ok) return fsError(error, "IOError", "append failed");
  return resultNormal(valueBoolean(true));
}

/* ==================== fsbase.size(path) ==================== */
static InterpreterResult fsSize(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.size() expects a string path");
  struct stat st;
  if (stat(argv[0].as.string, &st) != 0) return resultNormal(valueNumber(-1));
  /* number 64-bit: ukuran file tidak terpotong 2 GB. */
  return resultNormal(valueNumber((long long)st.st_size));
}

/* ==================== fsbase.isDir(path) ==================== */
static InterpreterResult fsIsDir(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.isDir() expects a string path");
  struct stat st;
  if (stat(argv[0].as.string, &st) != 0) return resultNormal(valueBoolean(false));
  return resultNormal(valueBoolean(S_ISDIR(st.st_mode)));
}

/* ==================== fsbase.exists(path) ==================== */
static InterpreterResult fsExists(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.exists() expects a string path");
  struct stat st;
  return resultNormal(valueBoolean(stat(argv[0].as.string, &st) == 0));
}

/* ==================== fsbase.mkdir(path) ==================== */
/* mkdir -p: buat direktori beserta induknya. Path yang sudah ada dan
 * memang direktori dianggap berhasil (idempoten, aman dipanggil ulang). */
static int fsMkdirAll(const char *path) {
  char buf[4096];
  size_t len = strlen(path);
  if (len == 0 || len >= sizeof(buf)) return -1;
  memcpy(buf, path, len + 1);

  for (size_t i = 1; i < len; i++) {
    if (buf[i] != '/') continue;
    buf[i] = '\0';
    if (mkdir(buf, 0777) != 0 && errno != EEXIST) return -1;
    buf[i] = '/';
  }
  if (mkdir(buf, 0777) != 0 && errno != EEXIST) return -1;

  struct stat st;
  if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
  return 0;
}

static InterpreterResult fsMkdir(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.mkdir() expects a string path");
  if (fsMkdirAll(argv[0].as.string) != 0)
    return fsError(error, "IOError", "cannot create directory");
  return resultNormal(valueBoolean(true));
}

/* ==================== fsbase.remove(path) ==================== */
static InterpreterResult fsRemove(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return fsError(error, "TypeError", "fsbase.remove() expects a string path");
  if (remove(argv[0].as.string) != 0) return fsError(error, "IOError", "cannot remove file");
  return resultNormal(valueBoolean(true));
}

/* ==================== Method handle (f.read()) ==================== */
/* Handle file bisa dipanggil sebagai method supaya bentuk Python
 * `open(path).read()` jalan: f.read(), f.readline() → readLine,
 * f.seek(n), f.write(text), f.close(). Implementasi tetap fungsi
 * fsbase yang sama — method hanya alias terikat receiver. */

bool fsIsFileHandle(RuntimeValue value) {
  FILE *fp = NULL;
  return fsHandleOf(value, &fp);
}

NativeFn fsFileMethodFn(const char *name) {
  if (!name) return NULL;
  if (!strcmp(name, "read")) return fsRead;
  if (!strcmp(name, "readLine") || !strcmp(name, "readline")) return fsReadLine;
  if (!strcmp(name, "seek")) return fsSeek;
  if (!strcmp(name, "write")) return fsWrite;
  if (!strcmp(name, "close")) return fsClose;
  return NULL;
}

/* ==================== Module init ==================== */
static void addEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                     int paramCount) {
  struct RuntimeObjectEntry *e = gccalloc(1, sizeof(*e));
  if (!e) return;
  e->key = gcstrdup(name);
  e->value = valueNativeFunction(name, fn, paramCount);
  e->next = *head;
  *head = e;
}

InterpreterResult stdFsbaseInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  (void)id;
  (void)node;
  struct RuntimeObjectEntry *entries = NULL;

  addEntry(&entries, "open", fsOpen, 2);
  addEntry(&entries, "close", fsClose, 1);
  addEntry(&entries, "seek", fsSeek, 2);
  addEntry(&entries, "readLine", fsReadLine, 1);
  addEntry(&entries, "read", fsRead, 2);
  addEntry(&entries, "write", fsWrite, 2);
  addEntry(&entries, "append", fsAppend, 2);
  addEntry(&entries, "size", fsSize, 1);
  addEntry(&entries, "isDir", fsIsDir, 1);
  addEntry(&entries, "exists", fsExists, 1);
  addEntry(&entries, "remove", fsRemove, 1);
  addEntry(&entries, "mkdir", fsMkdir, 1);

  return resultNormal(valueObject(entries));
}
