#include <bade.h>

/* Loader helpers (bade/src/loader.c) untuk modul Rupamod package. */
const char *stdlibModuleName(int index);
RuntimeValue stdlibLoadModule(const char *name, Error *error);

/* modhelp(module?, NO_PRETTY?) — introspeksi modul stdlib bawaan.
 *
 *   modhelp()                     daftar nama modul (JSON)
 *   modhelp("http")               info ekspor http (JSON pretty)
 *   modhelp("http", NO_PRETTY)    info yang sama dalam satu baris
 *
 * Info diambil dari object modul hasil stdlibGetModule(): nama ekspor,
 * arity native/runtime function, dan tipe/ukuran konstanta. Tidak
 * mengubah modul; output hanya dibangun di buffer sementara. */

/* ==================== JSON buffer ==================== */

typedef struct {
  char *data;
  size_t len;
  size_t cap;
  bool ok;
} HelpBuf;

static void hbNeed(HelpBuf *b, size_t extra) {
  if (!b->ok) return;
  if (b->len + extra + 1 <= b->cap) return;
  size_t cap = b->cap ? b->cap : 256;
  while (cap < b->len + extra + 1) cap *= 2;
  char *grown = realloc(b->data, cap);
  if (!grown) {
    b->ok = false;
    return;
  }
  b->data = grown;
  b->cap = cap;
}

static void hbPut(HelpBuf *b, const char *s) {
  if (!b->ok || !s) return;
  size_t n = strlen(s);
  hbNeed(b, n);
  if (!b->ok) return;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static void hbPutChar(HelpBuf *b, char c) {
  hbNeed(b, 1);
  if (!b->ok) return;
  b->data[b->len++] = c;
  b->data[b->len] = '\0';
}

static void hbNumber(HelpBuf *b, long long value) {
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%lld", value);
  hbPut(b, tmp);
}

/* String JSON dengan escape minimal (nama/tipe selalu ASCII aman,
 * escape tetap ditangani untuk modul yang namanya tak terduga). */
static void hbJsonString(HelpBuf *b, const char *s) {
  hbPutChar(b, '"');
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    switch (*p) {
    case '"': hbPut(b, "\\\""); break;
    case '\\': hbPut(b, "\\\\"); break;
    case '\n': hbPut(b, "\\n"); break;
    case '\r': hbPut(b, "\\r"); break;
    case '\t': hbPut(b, "\\t"); break;
    default:
      if (*p < 0x20) {
        char esc[8];
        snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)*p);
        hbPut(b, esc);
      } else {
        hbPutChar(b, (char)*p);
      }
      break;
    }
  }
  hbPutChar(b, '"');
}

static void hbIndent(HelpBuf *b, int depth, bool pretty) {
  if (!pretty) return;
  for (int i = 0; i < depth; i++) hbPut(b, "  ");
}

/* ==================== introspeksi modul ==================== */

static int exportCount(RuntimeValue module) {
  int n = 0;
  if (module.type != VALUE_OBJECT) return 0;
  for (struct RuntimeObjectEntry *e = module.as.object.entries; e; e = e->next)
    if (e->key && e->key[0] != '\0') n++;
  return n;
}

/* Urutan ekspor alfabetis agar output stabil (entry list modul terbalik
 * dari urutan registrasi). */
static int cmpEntry(const void *a, const void *b) {
  const struct RuntimeObjectEntry *ea = *(const struct RuntimeObjectEntry *const *)a;
  const struct RuntimeObjectEntry *eb = *(const struct RuntimeObjectEntry *const *)b;
  return strcmp(ea->key ? ea->key : "", eb->key ? eb->key : "");
}

static int cmpName(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool entryIsFunction(const struct RuntimeObjectEntry *e) {
  return e->value.type == VALUE_NATIVE_FUNCTION || e->value.type == VALUE_FUNCTION;
}

static int entryParams(const struct RuntimeObjectEntry *e) {
  if (e->value.type == VALUE_NATIVE_FUNCTION && e->value.as.nativeFunc)
    return e->value.as.nativeFunc->paramCount;
  if (e->value.type == VALUE_FUNCTION && e->value.as.function)
    return e->value.as.function->paramLength;
  return 0;
}

static void writeConstants(HelpBuf *b, struct RuntimeObjectEntry **items, int n, bool pretty) {
  int written = 0;
  hbPut(b, "[");
  for (int i = 0; i < n; i++) {
    if (entryIsFunction(items[i])) continue;
    hbPut(b, written ? "," : "");
    if (pretty) hbPut(b, "\n");
    hbIndent(b, 2, pretty);
    hbPut(b, "{\"name\": ");
    hbJsonString(b, items[i]->key);
    hbPut(b, ", \"type\": ");
    hbJsonString(b, valueTypeName(items[i]->value.type));
    if (items[i]->value.type == VALUE_ARRAY) {
      hbPut(b, ", \"size\": ");
      hbNumber(b, items[i]->value.as.array.length);
    } else if (items[i]->value.type == VALUE_OBJECT) {
      hbPut(b, ", \"size\": ");
      hbNumber(b, exportCount(items[i]->value));
    } else if (items[i]->value.type == VALUE_STRING) {
      hbPut(b, ", \"length\": ");
      hbNumber(b, items[i]->value.as.string ? (long long)strlen(items[i]->value.as.string) : 0);
    } else if (items[i]->value.type == VALUE_NUMBER) {
      hbPut(b, ", \"value\": ");
      hbNumber(b, items[i]->value.as.number);
    } else if (items[i]->value.type == VALUE_BOOLEAN) {
      hbPut(b, ", \"value\": ");
      hbPut(b, items[i]->value.as.boolean ? "true" : "false");
    }
    hbPut(b, "}");
    written++;
  }
  if (pretty && written) hbPut(b, "\n  ");
  hbPut(b, "]");
}

static void writeFunctions(HelpBuf *b, struct RuntimeObjectEntry **items, int n, bool pretty) {
  int written = 0;
  hbPut(b, "[");
  for (int i = 0; i < n; i++) {
    if (!entryIsFunction(items[i])) continue;
    hbPut(b, written ? "," : "");
    if (pretty) hbPut(b, "\n");
    hbIndent(b, 2, pretty);
    hbPut(b, "{\"name\": ");
    hbJsonString(b, items[i]->key);
    hbPut(b, ", \"params\": ");
    hbNumber(b, entryParams(items[i]));
    hbPut(b, "}");
    written++;
  }
  if (pretty && written) hbPut(b, "\n  ");
  hbPut(b, "]");
}

static void writeModuleInfo(HelpBuf *b, const char *name, RuntimeValue module, bool pretty) {
  int total = exportCount(module);
  struct RuntimeObjectEntry **items = NULL;
  if (total > 0) {
    items = malloc(sizeof(*items) * (size_t)total);
    if (!items) {
      b->ok = false;
      return;
    }
    int n = 0;
    for (struct RuntimeObjectEntry *e = module.as.object.entries; e; e = e->next)
      if (e->key && e->key[0] != '\0') items[n++] = e;
    qsort(items, (size_t)n, sizeof(*items), cmpEntry);
  }

  hbPut(b, "{");
  if (pretty) hbPut(b, "\n  ");
  hbPut(b, "\"module\": ");
  hbJsonString(b, name);
  hbPut(b, ",");
  if (pretty) hbPut(b, "\n  ");
  hbPut(b, "\"exports\": ");
  hbNumber(b, total);
  hbPut(b, ",");
  if (pretty) hbPut(b, "\n  ");
  hbPut(b, "\"functions\": ");
  writeFunctions(b, items, total, pretty);
  hbPut(b, ",");
  if (pretty) hbPut(b, "\n  ");
  hbPut(b, "\"constants\": ");
  writeConstants(b, items, total, pretty);
  if (pretty) hbPut(b, "\n");
  hbPut(b, "}");

  free(items);
}

static void writeModuleList(HelpBuf *b, bool pretty) {
  int builtinCount = stdlibBuiltinModuleCount();
  int packageCount = stdlibModuleCount();
  int total = builtinCount + packageCount;
  const char **names = NULL;
  if (total > 0) {
    names = malloc(sizeof(*names) * (size_t)total);
    if (!names) {
      b->ok = false;
      return;
    }
    int n = 0;
    for (int i = 0; i < builtinCount; i++) names[n++] = stdlibBuiltinModuleName(i);
    for (int i = 0; i < packageCount; i++) {
      const char *name = stdlibModuleName(i);
      if (name) names[n++] = name;
    }
    total = n;
    qsort(names, (size_t)total, sizeof(*names), cmpName);
  }

  hbPut(b, "{");
  if (pretty) hbPut(b, "\n  ");
  hbPut(b, "\"modules\": [");
  int written = 0;
  for (int i = 0; i < total; i++) {
    if (i > 0 && strcmp(names[i], names[i - 1]) == 0) continue;
    if (written) hbPut(b, ",");
    if (pretty) hbPut(b, "\n    ");
    hbJsonString(b, names[i]);
    written++;
  }
  if (pretty && written) hbPut(b, "\n  ");
  hbPut(b, "]");
  if (pretty) hbPut(b, "\n");
  hbPut(b, "}");

  free(names);
}

/* ==================== builtin ==================== */

InterpreterResult builtinModhelp(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;

  /* Arg ke-2 opsional: truthy = satu baris (NO_PRETTY). */
  bool pretty = !(argc >= 2 && valueTruthy(argv[1]));

  HelpBuf out = {0};
  out.ok = true;

  if (argc < 1 || argv[0].type == VALUE_NULL) {
    writeModuleList(&out, pretty);
  } else {
    if (argv[0].type != VALUE_STRING || !argv[0].as.string) {
      static const char msg[] = "modhelp() expects a module name string";
      if (error)
        addError(error, (ErrorInfo){.code = "TypeError",
                                    .message = (char *)msg,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_TYPE_MISMATCH});
      return resultFlow(FLOW_ERROR, valueString(msg));
    }

    const char *name = argv[0].as.string;
    RuntimeValue module = valueNull();

    /* Modul native dulu, lalu Rupamod package (fs, math, view, ...). */
    bool found = stdlibGetModule(name, &module);
    if (!found) {
      module = stdlibLoadModule(name, error);
      found = module.type == VALUE_OBJECT;
    }

    if (!found) {
      char msg[256];
      snprintf(msg, sizeof(msg), "modhelp: module '%s' not found (try modhelp())", name);
      if (error)
        addError(error, (ErrorInfo){.code = "ModuleError",
                                    .message = msg,
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_UNDEFINED_VAR});
      return resultFlow(FLOW_ERROR, valueString(msg));
    }

    writeModuleInfo(&out, name, module, pretty);
  }

  if (!out.ok) {
    free(out.data);
    return resultFlow(FLOW_ERROR, valueString("modhelp: out of memory"));
  }

  printf("%s\n", out.data);
  fflush(stdout);
  free(out.data);
  return resultNormal(valueNull());
}
