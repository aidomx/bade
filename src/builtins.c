#include <signal.h>
#include <bade.h>

InterpreterResult rupaIoInput(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error);
/* collections.c — builtin global sort(arr, order?) satu implementasi
 * dengan collections.sort / method array .sort(). */
extern InterpreterResult collectionsSort(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error);

/* ==================== type(value) ==================== */
/* Returns the type name of a value as a string */

static InterpreterResult builtinType(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)error;
  (void)env;
  if (argc < 1) return resultNormal(valueString("undefined"));

  const char *typeName;
  switch (argv[0].type) {
  case VALUE_NULL:
    typeName = "null";
    break;
  case VALUE_NUMBER:
    typeName = "number";
    break;
  case VALUE_DECIMAL:
    typeName = "decimal";
    break;
  case VALUE_BOOLEAN:
    typeName = "boolean";
    break;
  case VALUE_STRING:
    typeName = "string";
    break;
  case VALUE_ARRAY:
    typeName = "array";
    break;
  case VALUE_OBJECT:
    typeName = "object";
    break;
  case VALUE_FUNCTION:
    typeName = "function";
    break;
  case VALUE_NATIVE_FUNCTION:
    typeName = "native";
    break;
  case VALUE_PTR:
    typeName = "ptr";
    break;
  default:
    typeName = "unknown";
    break;
  }

  return resultNormal(valueString(gcstrdup(typeName)));
}

/* ==================== len(value) ==================== */
/* Returns length of string, array, or object */

static InterpreterResult builtinLen(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)error;
  (void)env;
  if (argc < 1) return resultFlow(FLOW_ERROR, valueNull());

  switch (argv[0].type) {
  case VALUE_STRING:
    if (argv[0].as.string) return resultNormal(valueNumber((int)strlen(argv[0].as.string)));
    return resultNormal(valueNumber(0));
  case VALUE_ARRAY:
    return resultNormal(valueNumber(argv[0].as.array.length));
  case VALUE_OBJECT: {
    int count = 0;
    for (struct RuntimeObjectEntry *e = argv[0].as.object.entries; e; e = e->next)
      count++;
    return resultNormal(valueNumber(count));
  }
  default:
    return resultFlow(FLOW_ERROR, valueNull());
  }
}

/* ==================== isNull(value) ==================== */

static InterpreterResult builtinIsNull(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                       Error *error) {
  (void)error;
  (void)env;
  if (argc < 1) return resultNormal(valueBoolean(true));
  return resultNormal(valueBoolean(argv[0].type == VALUE_NULL));
}

/* ==================== toNumber(value) ==================== */

static InterpreterResult builtinToNumber(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                         Error *error) {
  (void)error;
  (void)env;
  if (argc < 1) return resultNormal(valueNumber(0));

  switch (argv[0].type) {
  case VALUE_NUMBER:
  case VALUE_DECIMAL:
    return resultNormal(argv[0]);
  case VALUE_STRING:
    /* Sama dengan rupa.io toNumber: seluruh string harus valid. Bilangan bulat
     * dulu, lalu desimal; selain itu null (bukan 0), supaya bisa dicek isNull. */
    if (argv[0].as.string) {
      const char *str = argv[0].as.string;
      char *end;
      long long iv = strtoll(str, &end, 10);
      if (end != str && *end == '\0') return resultNormal(valueNumber(iv));
      double dv = strtod(str, &end);
      if (end != str && *end == '\0') return resultNormal(valueDecimal(dv));
    }
    return resultNormal(valueNull());
  case VALUE_BOOLEAN:
    return resultNormal(valueNumber(argv[0].as.boolean ? 1 : 0));
  default:
    return resultNormal(valueNumber(0));
  }
}

/* ==================== toString(value) ==================== */

static InterpreterResult builtinToString(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                         Error *error) {
  (void)error;
  (void)env;
  if (argc < 1) return resultNormal(valueString(""));

  /* If already string, return as-is */
  if (argv[0].type == VALUE_STRING) return resultNormal(argv[0]);

  /* Use textOf-like conversion */
  char buf[256];
  switch (argv[0].type) {
  case VALUE_NULL:
    return resultNormal(valueString(gcstrdup("null")));
  case VALUE_NUMBER:
    snprintf(buf, sizeof(buf), "%lld", argv[0].as.number);
    return resultNormal(valueString(gcstrdup(buf)));
  case VALUE_DECIMAL:
    snprintf(buf, sizeof(buf), "%g", argv[0].as.decimal);
    return resultNormal(valueString(gcstrdup(buf)));
  case VALUE_BOOLEAN:
    return resultNormal(valueString(gcstrdup(argv[0].as.boolean ? "true" : "false")));
  default:
    return resultNormal(valueString(gcstrdup("[object]")));
  }
}

/* ==================== random() ==================== */
/* Angka acak decimal 0 <= x < 1. Ambil 53 bit dari /dev/urandom supaya
 * unpredictabel; fallback ke rand() bila sumber OS tidak tersedia. */

static InterpreterResult builtinRandom(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                       Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;

  uint64_t bits = 0;
  bool ok = false;

  FILE *fp = fopen("/dev/urandom", "rb");
  if (fp) {
    ok = fread(&bits, 1, sizeof(bits), fp) == sizeof(bits);
    fclose(fp);
  }

  if (!ok) {
    static bool seeded = false;
    if (!seeded) {
      srand((unsigned int)(time(NULL) ^ (uintptr_t)&bits));
      seeded = true;
    }
    bits = ((uint64_t)(unsigned int)rand() << 32) | (unsigned int)rand();
  }

  double value = (double)(bits >> 11) * (1.0 / 9007199254740992.0);
  return resultNormal(valueDecimal(value));
}

/* ==================== _runtimeScript(body) ==================== */
/* Daftarkan runtime browser untuk GET /__rupa/dom.js; kembalikan versi hash. */
extern const char *httpRegisterScriptAsset(const char *body);

static InterpreterResult builtinRuntimeScript(int argc, RuntimeValue *argv,
                                              RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  const char *body = (argc > 0 && argv[0].type == VALUE_STRING && argv[0].as.string)
                         ? argv[0].as.string
                         : "";
  const char *version = httpRegisterScriptAsset(body);
  return resultNormal(valueString(gcstrdup(version ? version : "")));
}

/* ==================== Register builtins ==================== */

/* print_format.c — println (print + newline otomatis) */
extern void printBuiltinsInit(RuntimeEnv *env);

/* rupamemory.c — sizeof, view type check, operasi blok (ccpy/cmove/cset) */
extern void rupaMemoryInit(RuntimeEnv *env);

/* ==================== _events() ==================== */
/* Internal untuk `rupa.dom`: handler dari marker `@event:target`
 * (mis. `@onclick:abc`) sebagai array {marker, event, handler}. */

static InterpreterResult builtinEvents(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                       Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;

  int count = eventRegistryCount();
  if (count <= 0) return resultNormal(valueArray(NULL, 0));

  RuntimeValue *items = gccalloc((size_t)count, sizeof(*items));
  if (!items) return resultNormal(valueArray(NULL, 0));

  int used = 0;
  for (int i = 0; i < count; i++) {
    const char *marker = NULL;
    const char *event = NULL;
    RuntimeValue handler = valueNull();
    bool css = false;
    if (!eventRegistryGet(i, &marker, &event, &handler, &css)) continue;

    RuntimeValue item = valueObject(NULL);
    valueObjectSet(&item, "marker", valueString(gcstrdup(marker)));
    valueObjectSet(&item, "event", valueString(gcstrdup(event)));
    valueObjectSet(&item, "css", valueBoolean(css));
    valueObjectSet(&item, "handler", handler);
    items[used++] = item;
  }

  return resultNormal(valueArray(items, used));
}

/* memory.c — sistem memori type-driven (new/del/typed, dupl/compare) */
extern void memoryInit(RuntimeEnv *env);

/* modhelp.c — introspeksi modul stdlib (JSON pretty/compact) */
extern InterpreterResult builtinModhelp(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error);

/* ctrl(ch): kode kontrol ASCII untuk satu karakter, contoh ctrl('C') = 3.
 * Berlaku untuk huruf A-Z/a-z dan simbol @ [ \\ ] ^ _ (rentang 0x40-0x5F).
 * Input lain mengembalikan null. */
static InterpreterResult builtinCtrl(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string ||
      argv[0].as.string[0] == '\0' || argv[0].as.string[1] != '\0')
    return resultNormal(valueNull());
  unsigned char c = (unsigned char)argv[0].as.string[0];
  bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
  bool symbol = c == '@' || (c >= '[' && c <= '_');
  if (!letter && !symbol) return resultNormal(valueNull());
  return resultNormal(valueNumber(c & 0x1f));
}

void builtinsInit(RuntimeEnv *env) {
  if (!env) return;

  semSet(env, "type", valueNativeFunction("type", builtinType, 1));
  semSet(env, "len", valueNativeFunction("len", builtinLen, 1));
  semSet(env, "isNull", valueNativeFunction("isNull", builtinIsNull, 1));
  semSet(env, "toNumber", valueNativeFunction("toNumber", builtinToNumber, 1));
  semSet(env, "sort", valueNativeFunction("sort", collectionsSort, 2));
  /* io sebagai builtin global: tersedia tanpa import (rupa.io tetap ada untuk kode lama). */
  semSet(env, "input", valueNativeFunction("input", rupaIoInput, 0));
  semSet(env, "ctrl", valueNativeFunction("ctrl", builtinCtrl, 1));
  /* Nomor sinyal POSIX sebagai konstanta builtin (bukan handler; nama `signal`
   * tetap milik rupa.reactive). */
  semSet(env, "SIGINT", valueNumber(SIGINT));
  semSet(env, "SIGHUP", valueNumber(SIGHUP));
  semSet(env, "SIGTERM", valueNumber(SIGTERM));
  semSet(env, "SIGQUIT", valueNumber(SIGQUIT));
  semSet(env, "toString", valueNativeFunction("toString", builtinToString, 1));
  semSet(env, "random", valueNativeFunction("random", builtinRandom, 0));
  /* modhelp(module?, NO_PRETTY?) — info ekspor modul stdlib sebagai JSON. */
  semSet(env, "modhelp", valueNativeFunction("modhelp", builtinModhelp, 1));
  /* Internal: handler marker @event:target untuk rupa.dom. */
  semSet(env, "_events", valueNativeFunction("_events", builtinEvents, 0));
  semSet(env, "_runtimeScript", valueNativeFunction("_runtimeScript", builtinRuntimeScript, 1));
  semSet(env, "NO_PRETTY", valueBoolean(true));
  /* `_` — placeholder "tanpa nilai": dipakai `new Object(_, {...})` dan
   * `app.get('/', _)` (rute halaman otomatis). Sengaja null, bukan fungsi. */
  semSet(env, "_", valueNull());
  /* println(...) — print + newline otomatis (print_format.c). Native
   * function variadic, jadi pola print (format/stream/color) ikut. */
  printBuiltinsInit(env);

  /* Pola 4 (design/next_print.txt): stream target print — handle FILE*
   * dibungkus VALUE_PTR; printStreamOf() memvalidasi hanya stdout/
   * stderr asli yang diterima (handle memori tidak mungkin lolos). */
  semSet(env, "stdout", valuePtr(stdout));
  semSet(env, "stderr", valuePtr(stderr));

  /* Color print bawaan (design/next_print.txt): print(U_RED, "%s", ...)
   * — dibungkus valueColor() (sejajar enum member bertipe color),
   * print engine (print_format.c) menerapkan ANSI truecolor + reset.
   * Palet standar 24-bit; warna custom lewat enum: <n>: color = #hex. */
  semSet(env, "U_BLACK", valueColor(0x000000));
  semSet(env, "U_RED", valueColor(0xFF0000));
  semSet(env, "U_GREEN", valueColor(0x00FF00));
  semSet(env, "U_YELLOW", valueColor(0xFFFF00));
  semSet(env, "U_BLUE", valueColor(0x0000FF));
  semSet(env, "U_MAGENTA", valueColor(0xFF00FF));
  semSet(env, "U_CYAN", valueColor(0x00FFFF));
  semSet(env, "U_WHITE", valueColor(0xFFFFFF));
  // memory management (pin family) — global, tanpa import
  rupaMemoryInit(env);
  // memory management type-driven (new/del/typed, dupl/compare)
  memoryInit(env);
}
