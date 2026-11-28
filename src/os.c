#include <bade.h>

/* Helper: create error */
static InterpreterResult osError(Error *error, const char *code,
                                 const char *msg) {
  if (error)
    addError(error, (ErrorInfo){.code = (char *)code,
                                .message = (char *)msg,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INTERNAL});
  return resultFlow(FLOW_ERROR, valueNull());
}

/* ==================== os.exec(cmd, callback?) ==================== */

/* Nama parameter dari AST — termasuk parameter beranotasi (`line: string`). */
static const char *osParamName(Node *node, int id) {
  if (!node || id < 0 || id >= node->length)
    return NULL;
  AstNode *a = &node->ast[id];
  if (a->type == NODE_IDENTIFIER)
    return a->identifier.name;
  if (a->type == NODE_LITERAL_ID)
    return a->string.value;
  if (a->type == NODE_ANNOTATION && a->annotation.name >= 0 &&
      a->annotation.name < node->length &&
      node->ast[a->annotation.name].type == NODE_IDENTIFIER)
    return node->ast[a->annotation.name].identifier.name;
  return NULL;
}

/* Panggil callback (fungsi rupa maupun native) dengan satu argumen. */
static InterpreterResult osCallCallback(RuntimeValue fn, RuntimeValue arg,
                                        Error *error) {
  if (fn.type == VALUE_NATIVE_FUNCTION && fn.as.nativeFunc)
    return fn.as.nativeFunc->func(1, &arg, NULL, error);

  if (fn.type == VALUE_FUNCTION && fn.as.function) {
    RuntimeFunction *f = fn.as.function;
    RuntimeEnv *local = semCreateEnv(f->closure);
    if (!local)
      return osError(error, "InternalError", "os.exec() failed to create callback env");

    if (f->paramLength > 0) {
      const char *name = osParamName(f->node, f->params[0]);
      if (name)
        semSet(local, name, arg);
    }

    InterpreterResult r = interpretNode(f->node, f->body, local, error);
    if (r.flow == FLOW_RETURN)
      r = resultNormal(r.value);
    return r;
  }

  return osError(error, "TypeError", "os.exec() expects a function callback");
}

/* Tambah data ke buffer dinamis (realloc, selalu NUL-terminated). */
static bool osBufAppend(char **buf, size_t *len, size_t *cap, const char *data,
                        size_t n) {
  if (*len + n + 1 > *cap) {
    size_t next = (*cap) ? (*cap) * 2 : 4096;
    while (next < *len + n + 1)
      next *= 2;
    char *tmp = realloc(*buf, next);
    if (!tmp)
      return false;
    *buf = tmp;
    *cap = next;
  }
  memcpy(*buf + *len, data, n);
  *len += n;
  (*buf)[*len] = '\0';
  return true;
}

static InterpreterResult osExec(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING)
    return osError(error, "TypeError", "os.exec() expects a string argument");

  /* Callback opsional: output dikirim per baris selagi command berjalan. */
  bool hasCallback = false;
  RuntimeValue callback = valueNull();
  if (argc >= 2 && argv[1].type != VALUE_NULL) {
    if (argv[1].type != VALUE_FUNCTION && argv[1].type != VALUE_NATIVE_FUNCTION)
      return osError(error, "TypeError", "os.exec() callback must be a function");
    callback = argv[1];
    hasCallback = true;
  }

  /* Gabungkan stderr ke stdout supaya pesan error ikut tersalurkan ke
   * callback dan ke nilai balik. Command dibungkus `( ... )` agar
   * redirect berlaku untuk seluruh rangkaian (`a; b`), bukan hanya
   * perintah terakhir. */
  size_t cmdLen = strlen(argv[0].as.string);
  char *fullCmd = malloc(cmdLen + 10);
  if (!fullCmd)
    return osError(error, "IOError", "out of memory");
  snprintf(fullCmd, cmdLen + 10, "( %s ) 2>&1", argv[0].as.string);

  FILE *fp = popen(fullCmd, "r");
  free(fullCmd);
  if (!fp)
    return osError(error, "IOError", "failed to execute command");

  char buf[4096];
  char *out = NULL;
  size_t total = 0, outCap = 0;
  char *line = NULL;
  size_t lineLen = 0, lineCap = 0;
  bool failed = false;

  while (fgets(buf, sizeof(buf), fp)) {
    size_t len = strlen(buf);
    if (!osBufAppend(&out, &total, &outCap, buf, len)) {
      failed = true;
      break;
    }
    if (!hasCallback)
      continue;

    /* Pecah per baris; newline ikut dikirim supaya callback `print`
     * mereproduksi output command apa adanya (print tidak menambah \n). */
    char *p = buf;
    while (*p) {
      char *nl = strchr(p, '\n');
      if (!nl) {
        if (!osBufAppend(&line, &lineLen, &lineCap, p, strlen(p))) {
          failed = true;
          break;
        }
        break;
      }
      if (!osBufAppend(&line, &lineLen, &lineCap, p, (size_t)(nl - p)) ||
          !osBufAppend(&line, &lineLen, &lineCap, "\n", 1)) {
        failed = true;
        break;
      }

      RuntimeValue lineVal = valueString(line ? line : "");
      InterpreterResult cr = osCallCallback(callback, lineVal, error);
      lineLen = 0;
      if (line)
        line[0] = '\0';
      /* Streaming: pastikan output callback langsung terlihat juga saat
       * stdout di-pipe/redirect (bukan hanya mode line-buffered tty). */
      if (cr.flow == FLOW_NORMAL)
        fflush(stdout);
      if (cr.flow == FLOW_ERROR) {
        pclose(fp);
        free(out);
        free(line);
        return cr;
      }
      p = nl + 1;
    }
    if (failed)
      break;
  }

  /* Baris terakhir tanpa newline tetap dikirim. */
  if (hasCallback && !failed && lineLen > 0) {
    InterpreterResult cr = osCallCallback(callback, valueString(line), error);
    if (cr.flow == FLOW_NORMAL)
      fflush(stdout);
    if (cr.flow == FLOW_ERROR) {
      pclose(fp);
      free(out);
      free(line);
      return cr;
    }
  }

  pclose(fp);
  free(line);
  if (failed) {
    free(out);
    return resultFlow(FLOW_ERROR, valueNull());
  }
  if (!out)
    out = strdup("");
  RuntimeValue result = valueString(out);
  free(out);
  return resultNormal(result);
}

/* ==================== os.getcwd() ==================== */
static InterpreterResult osGetcwd(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  char cwd[1024];
  if (getcwd(cwd, sizeof(cwd)) == NULL)
    return osError(error, "IOError", "failed to get current directory");
  return resultNormal(valueString(cwd));
}

/* ==================== os.scriptpath() / os.scriptdir() ====================
 * Path skrip entry point — path aset harus dihitung relatif terhadap
 * file skrip, bukan cwd proses (mis. load("res") di rpx_engine).
 * Keduanya null saat REPL (tidak ada file entry). */
static InterpreterResult osScriptpath(int argc, RuntimeValue *argv,
                                      RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;
  const char *path = getMainScriptPath();
  if (!path)
    return resultNormal(valueNull());
  return resultNormal(valueString(path));
}

static InterpreterResult osScriptdir(int argc, RuntimeValue *argv,
                                     RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  const char *path = getMainScriptPath();
  if (!path)
    return resultNormal(valueNull());

  const char *slash = strrchr(path, '/');
  if (!slash)
    return resultNormal(valueString(".")); /* skrip di cwd */

  size_t len = (size_t)(slash - path);
  if (len == 0)
    return resultNormal(valueString("/")); /* "/x.rp" → root */

  char *dir = malloc(len + 1);
  if (!dir)
    return osError(error, "IOError", "out of memory");
  memcpy(dir, path, len);
  dir[len] = '\0';

  RuntimeValue result = valueString(dir);
  free(dir);
  return resultNormal(result);
}

/* ==================== os.exit(code) ==================== */
static InterpreterResult osExit(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                Error *error) {
  (void)env;
  (void)error;
  int code = 0;
  if (argc >= 1 && argv[0].type == VALUE_NUMBER)
    code = (int)argv[0].as.number;
  exit(code);
  return resultNormal(valueNull());
}

/* ==================== os.getenv(key) ==================== */
static InterpreterResult osGetenv(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING)
    return osError(error, "TypeError", "os.getenv() expects a string argument");
  const char *val = getenv(argv[0].as.string);
  return resultNormal(val ? valueString(val) : valueNull());
}

/* ==================== os.chdir(path) ==================== */
static InterpreterResult osChdir(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                 Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING)
    return osError(error, "TypeError", "os.chdir() expects a string argument");
  if (chdir(argv[0].as.string) != 0)
    return osError(error, "IOError", "failed to change directory");
  return resultNormal(valueBoolean(true));
}

/* ==================== os.mkdir(path) ==================== */
static InterpreterResult osMkdir(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                 Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING)
    return osError(error, "TypeError", "os.mkdir() expects a string argument");
  if (mkdir(argv[0].as.string, 0755) != 0)
    return osError(error, "IOError", "failed to create directory");
  return resultNormal(valueBoolean(true));
}

/* ==================== os.remove(path) ==================== */
static InterpreterResult osRemove(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING)
    return osError(error, "TypeError", "os.remove() expects a string argument");
  if (remove(argv[0].as.string) != 0)
    return osError(error, "IOError", "failed to remove file");
  return resultNormal(valueBoolean(true));
}

/* ==================== os.rename(old, new) ==================== */
static InterpreterResult osRename(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  (void)env;
  if (argc < 2 || argv[0].type != VALUE_STRING || argv[1].type != VALUE_STRING)
    return osError(error, "TypeError",
                   "os.rename() expects two string arguments");
  if (rename(argv[0].as.string, argv[1].as.string) != 0)
    return osError(error, "IOError", "failed to rename file");
  return resultNormal(valueBoolean(true));
}

/* ==================== os.listdir(path) ==================== */
static InterpreterResult osListdir(int argc, RuntimeValue *argv,
                                   RuntimeEnv *env, Error *error) {
  (void)env;
  const char *path = ".";
  if (argc >= 1 && argv[0].type == VALUE_STRING)
    path = argv[0].as.string;

  DIR *d = opendir(path);
  if (!d)
    return osError(error, "IOError", "failed to open directory");

  int capacity = 16, count = 0;
  RuntimeValue *items = gccalloc(capacity, sizeof(RuntimeValue));
  struct dirent *entry;
  while ((entry = readdir(d)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
      continue;
    if (count >= capacity) {
      capacity *= 2;
      items = gcrealloc(items, capacity * sizeof(RuntimeValue));
    }
    items[count++] = valueString(entry->d_name);
  }
  closedir(d);

  RuntimeValue result = valueArray(items, count);
  return resultNormal(result);
}

/* ==================== os.path.exists(path) ==================== */
static InterpreterResult osPathExists(int argc, RuntimeValue *argv,
                                      RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING)
    return osError(error, "TypeError", "os.path.exists() expects a string");
  struct stat st;
  bool exists = (stat(argv[0].as.string, &st) == 0);
  return resultNormal(valueBoolean(exists));
}

/* Create os.path object */
static RuntimeValue createPathObject(void) {
  struct RuntimeObjectEntry *entries = NULL;

  struct RuntimeObjectEntry *e = gccalloc(1, sizeof(*e));
  e->key = gcstrdup("exists");
  e->value = valueNativeFunction("exists", osPathExists, 1);
  e->next = entries;
  entries = e;

  return valueObject(entries);
}

/* ==================== os.info(optional key) ==================== */
static InterpreterResult osInfo(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                Error *error) {
  (void)env;
  struct utsname uts;
  if (uname(&uts) != 0)
    return osError(error, "IOError", "failed to get system info");

  /* If no argument, return full info object */
  if (argc < 1 || argv[0].type == VALUE_NULL) {
    struct RuntimeObjectEntry *entries = NULL;

/* Helper macro to add entry */
#define ADD_ENTRY(k, v)                                                        \
  do {                                                                         \
    struct RuntimeObjectEntry *_e = gccalloc(1, sizeof(*_e));                    \
    _e->key = gcstrdup(k);                                                       \
    _e->value = valueString(v);                                                \
    _e->next = entries;                                                        \
    entries = _e;                                                              \
  } while (0)

    ADD_ENTRY("sysname", uts.sysname);
    ADD_ENTRY("nodename", uts.nodename);
    ADD_ENTRY("release", uts.release);
    ADD_ENTRY("version", uts.version);
    ADD_ENTRY("machine", uts.machine);

    /* Get username */
    const char *user = getenv("USER");
    if (!user)
      user = getenv("LOGNAME");
    if (user)
      ADD_ENTRY("user", user);

    /* Get hostname */
    char hostname[256];
    if (gethostname(hostname, sizeof(hostname)) == 0)
      ADD_ENTRY("hostname", hostname);

#undef ADD_ENTRY
    return resultNormal(valueObject(entries));
  }

  /* If string argument, return specific field */
  if (argv[0].type != VALUE_STRING)
    return osError(error, "TypeError",
                   "os.info() expects a string or no argument");

  const char *key = argv[0].as.string;
  if (strcmp(key, "sysname") == 0)
    return resultNormal(valueString(uts.sysname));
  if (strcmp(key, "nodename") == 0)
    return resultNormal(valueString(uts.nodename));
  if (strcmp(key, "release") == 0)
    return resultNormal(valueString(uts.release));
  if (strcmp(key, "version") == 0)
    return resultNormal(valueString(uts.version));
  if (strcmp(key, "machine") == 0)
    return resultNormal(valueString(uts.machine));
  if (strcmp(key, "user") == 0) {
    const char *u = getenv("USER");
    if (!u)
      u = getenv("LOGNAME");
    return resultNormal(u ? valueString(u) : valueNull());
  }
  if (strcmp(key, "hostname") == 0) {
    char h[256];
    if (gethostname(h, sizeof(h)) == 0)
      return resultNormal(valueString(h));
    return resultNormal(valueNull());
  }

  return resultNormal(valueNull());
}

/* ==================== Module init ==================== */
static void addEntry(struct RuntimeObjectEntry **head, const char *name,
                     NativeFn fn, int paramCount) {
  struct RuntimeObjectEntry *e = gccalloc(1, sizeof(*e));
  e->key = gcstrdup(name);
  e->value = valueNativeFunction(name, fn, paramCount);
  e->next = *head;
  *head = e;
}

InterpreterResult stdOsInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  (void)id;
  (void)node;
  struct RuntimeObjectEntry *entries = NULL;

  addEntry(&entries, "exec", osExec, 2);
  addEntry(&entries, "getcwd", osGetcwd, 0);
  addEntry(&entries, "scriptpath", osScriptpath, 0);
  addEntry(&entries, "scriptdir", osScriptdir, 0);
  addEntry(&entries, "exit", osExit, 1);
  addEntry(&entries, "getenv", osGetenv, 1);
  addEntry(&entries, "chdir", osChdir, 1);
  addEntry(&entries, "mkdir", osMkdir, 1);
  addEntry(&entries, "remove", osRemove, 1);
  addEntry(&entries, "rename", osRename, 2);
  addEntry(&entries, "listdir", osListdir, 1);
  addEntry(&entries, "info", osInfo, 1);

  /* Add path sub-object */
  struct RuntimeObjectEntry *path_entry = gccalloc(1, sizeof(*path_entry));
  path_entry->key = gcstrdup("path");
  path_entry->value = createPathObject();
  path_entry->next = entries;
  entries = path_entry;

  return resultNormal(valueObject(entries));
}
