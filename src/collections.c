#include <bade.h>

/*
 * collections — modul bawaan native.
 *
 * Sebelumnya fungsi-fungsi ini ditulis dalam Rupa di
 * rupamod/collections. Versi native ini memakai interpretCallValue()
 * untuk memanggil callback (fungsi Rupa bernama maupun anonymous
 * `(x) => ...`, juga native function), lalu mengembalikan array baru.
 *
 * Import tetap sama:
 *   import collections from rupa
 *   collections.map([1,2], (x) => x * 2)
 */

static InterpreterResult collError(Error *error, const char *message) {
  if (error)
    addError(error, (ErrorInfo){.code = "TypeError",
                                .message = (char *)message,
                                .line = 0,
                                .row = 0,
                                .type = ERR_TYPE_MISMATCH});
  return resultFlow(FLOW_ERROR, valueNull());
}

static bool collIsFunction(RuntimeValue v) {
  return v.type == VALUE_FUNCTION || v.type == VALUE_NATIVE_FUNCTION;
}

static RuntimeValue *collAlloc(int count) {
  return gccalloc((size_t)(count > 0 ? count : 1), sizeof(RuntimeValue));
}

/* Panggil callback; FLOW_ERROR diteruskan, hasil lain jadi value. */
static bool collCall(RuntimeValue fn, RuntimeValue *args, int argc, RuntimeEnv *env,
                     Error *error, RuntimeValue *out) {
  InterpreterResult r = interpretCallValue(fn, args, argc, env, error);
  if (r.flow == FLOW_ERROR)
    return false;
  if (out) *out = r.value;
  return true;
}

/* ==================== map(arr, fn) ==================== */

static InterpreterResult collMap(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                 Error *error) {
  if (argc < 2 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.map() expects (array, function)");
  if (!collIsFunction(argv[1]))
    return collError(error, "collections.map() second argument must be a function");

  RuntimeValue array = argv[0];
  RuntimeValue *out = collAlloc(array.as.array.length);
  if (!out) return collError(error, "collections.map() out of memory");

  for (int i = 0; i < array.as.array.length; i++) {
    RuntimeValue arg = array.as.array.items[i];
    if (!collCall(argv[1], &arg, 1, env, error, &out[i]))
      return resultFlow(FLOW_ERROR, valueNull());
  }
  return resultNormal(valueArray(out, array.as.array.length));
}

/* ==================== filter(arr, fn) ==================== */

static InterpreterResult collFilter(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                    Error *error) {
  if (argc < 2 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.filter() expects (array, function)");
  if (!collIsFunction(argv[1]))
    return collError(error, "collections.filter() second argument must be a function");

  RuntimeValue array = argv[0];
  RuntimeValue *out = collAlloc(array.as.array.length);
  if (!out) return collError(error, "collections.filter() out of memory");

  int count = 0;
  for (int i = 0; i < array.as.array.length; i++) {
    RuntimeValue arg = array.as.array.items[i];
    RuntimeValue keep = valueNull();
    if (!collCall(argv[1], &arg, 1, env, error, &keep))
      return resultFlow(FLOW_ERROR, valueNull());
    if (valueTruthy(keep)) out[count++] = arg;
  }
  return resultNormal(valueArray(out, count));
}

/* ==================== reduce(arr, fn, initial) ==================== */

static InterpreterResult collReduce(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                    Error *error) {
  if (argc < 2 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.reduce() expects (array, function, initial)");
  if (!collIsFunction(argv[1]))
    return collError(error, "collections.reduce() second argument must be a function");

  RuntimeValue array = argv[0];
  RuntimeValue acc = argc >= 3 ? argv[2] : valueNull();
  int start = argc >= 3 ? 0 : 1;
  if (argc < 3 && array.as.array.length > 0) acc = array.as.array.items[0];

  for (int i = start; i < array.as.array.length; i++) {
    RuntimeValue args[2] = {acc, array.as.array.items[i]};
    if (!collCall(argv[1], args, 2, env, error, &acc))
      return resultFlow(FLOW_ERROR, valueNull());
  }
  return resultNormal(acc);
}

/* ==================== find / some / every ==================== */

static InterpreterResult collFind(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  if (argc < 2 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.find() expects (array, function)");
  if (!collIsFunction(argv[1]))
    return collError(error, "collections.find() second argument must be a function");

  RuntimeValue array = argv[0];
  for (int i = 0; i < array.as.array.length; i++) {
    RuntimeValue arg = array.as.array.items[i];
    RuntimeValue hit = valueNull();
    if (!collCall(argv[1], &arg, 1, env, error, &hit))
      return resultFlow(FLOW_ERROR, valueNull());
    if (valueTruthy(hit)) return resultNormal(arg);
  }
  return resultNormal(valueNull());
}

static InterpreterResult collSome(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  if (argc < 2 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.some() expects (array, function)");
  if (!collIsFunction(argv[1]))
    return collError(error, "collections.some() second argument must be a function");

  RuntimeValue array = argv[0];
  for (int i = 0; i < array.as.array.length; i++) {
    RuntimeValue arg = array.as.array.items[i];
    RuntimeValue hit = valueNull();
    if (!collCall(argv[1], &arg, 1, env, error, &hit))
      return resultFlow(FLOW_ERROR, valueNull());
    if (valueTruthy(hit)) return resultNormal(valueBoolean(true));
  }
  return resultNormal(valueBoolean(false));
}

static InterpreterResult collEvery(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                   Error *error) {
  if (argc < 2 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.every() expects (array, function)");
  if (!collIsFunction(argv[1]))
    return collError(error, "collections.every() second argument must be a function");

  RuntimeValue array = argv[0];
  for (int i = 0; i < array.as.array.length; i++) {
    RuntimeValue arg = array.as.array.items[i];
    RuntimeValue hit = valueNull();
    if (!collCall(argv[1], &arg, 1, env, error, &hit))
      return resultFlow(FLOW_ERROR, valueNull());
    if (!valueTruthy(hit)) return resultNormal(valueBoolean(false));
  }
  return resultNormal(valueBoolean(true));
}

/* ==================== sum(arr) ==================== */

static InterpreterResult collSum(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                 Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.sum() expects an array");

  RuntimeValue array = argv[0];
  long long total = 0;
  double decimalTotal = 0;
  bool hasDecimal = false;

  for (int i = 0; i < array.as.array.length; i++) {
    RuntimeValue v = array.as.array.items[i];
    if (v.type == VALUE_NUMBER) {
      total += v.as.number;
      if (hasDecimal) decimalTotal += (double)v.as.number;
    } else if (v.type == VALUE_DECIMAL) {
      if (!hasDecimal) {
        decimalTotal = (double)total;
        hasDecimal = true;
      }
      decimalTotal += v.as.decimal;
    } else {
      return collError(error, "collections.sum() expects an array of numbers");
    }
  }
  return resultNormal(hasDecimal ? valueDecimal(decimalTotal) : valueNumber(total));
}

/* ==================== unique(arr) ==================== */

static InterpreterResult collUnique(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                    Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_ARRAY)
    return collError(error, "collections.unique() expects an array");

  RuntimeValue array = argv[0];
  RuntimeValue *out = collAlloc(array.as.array.length);
  if (!out) return collError(error, "collections.unique() out of memory");

  int count = 0;
  for (int i = 0; i < array.as.array.length; i++) {
    bool found = false;
    for (int j = 0; j < count && !found; j++)
      found = valueEquals(out[j], array.as.array.items[i]);
    if (!found) out[count++] = array.as.array.items[i];
  }
  return resultNormal(valueArray(out, count));
}

/* ==================== sort(arr, order?) ==================== */

static int collCompare(RuntimeValue a, RuntimeValue b) {
  if (a.type == VALUE_NUMBER && b.type == VALUE_NUMBER)
    return a.as.number < b.as.number ? -1 : (a.as.number > b.as.number ? 1 : 0);
  if ((a.type == VALUE_NUMBER || a.type == VALUE_DECIMAL) &&
      (b.type == VALUE_NUMBER || b.type == VALUE_DECIMAL)) {
    double x = a.type == VALUE_NUMBER ? (double)a.as.number : a.as.decimal;
    double y = b.type == VALUE_NUMBER ? (double)b.as.number : b.as.decimal;
    return x < y ? -1 : (x > y ? 1 : 0);
  }
  if (a.type == VALUE_STRING && b.type == VALUE_STRING)
    return strcmp(a.as.string ? a.as.string : "", b.as.string ? b.as.string : "");
  if (a.type == VALUE_BOOLEAN && b.type == VALUE_BOOLEAN)
    return (int)a.as.boolean - (int)b.as.boolean;
  return 0;
}

/* order: "asc" (default bila argumen tidak ada/null) atau "desc". */
static bool collSortDescending(int argc, RuntimeValue *argv, bool *desc) {
  *desc = false;
  if (argc < 2 || argv[1].type == VALUE_NULL) return true;
  if (argv[1].type != VALUE_STRING || !argv[1].as.string) return false;
  if (!strcmp(argv[1].as.string, "asc")) return true;
  if (!strcmp(argv[1].as.string, "desc")) {
    *desc = true;
    return true;
  }
  return false;
}

/* Dipakai collections.sort dan builtin global sort(arr, order?). */
InterpreterResult collectionsSort(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                  Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_ARRAY)
    return collError(error, "sort() expects an array");
  bool desc = false;
  if (!collSortDescending(argc, argv, &desc))
    return collError(error, "sort() order must be \"asc\" or \"desc\"");

  RuntimeValue array = argv[0];
  int n = array.as.array.length;
  RuntimeValue *out = collAlloc(n);
  if (!out) return collError(error, "sort() out of memory");
  for (int i = 0; i < n; i++) out[i] = array.as.array.items[i];

  for (int i = 0; i < n; i++) {
    for (int j = 0; j < n - 1 - i; j++) {
      int cmp = collCompare(out[j], out[j + 1]);
      if ((!desc && cmp > 0) || (desc && cmp < 0)) {
        RuntimeValue tmp = out[j];
        out[j] = out[j + 1];
        out[j + 1] = tmp;
      }
    }
  }
  return resultNormal(valueArray(out, n));
}

/* ==================== chunk(arr, size) ==================== */

static InterpreterResult collChunk(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                   Error *error) {
  (void)env;
  if (argc < 2 || argv[0].type != VALUE_ARRAY || argv[1].type != VALUE_NUMBER ||
      argv[1].as.number <= 0)
    return collError(error, "collections.chunk() expects (array, positive size)");

  RuntimeValue array = argv[0];
  int size = (int)argv[1].as.number;
  int n = array.as.array.length;
  int groups = (n + size - 1) / size;
  RuntimeValue *out = collAlloc(groups);
  if (!out) return collError(error, "collections.chunk() out of memory");

  for (int g = 0; g < groups; g++) {
    int start = g * size;
    int len = start + size <= n ? size : n - start;
    RuntimeValue *items = collAlloc(len);
    if (!items) return collError(error, "collections.chunk() out of memory");
    for (int i = 0; i < len; i++) items[i] = array.as.array.items[start + i];
    out[g] = valueArray(items, len);
  }
  return resultNormal(valueArray(out, groups));
}

/* ==================== Module init ==================== */

static void addEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                     int paramCount) {
  struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
  if (!entry) return;
  entry->key = gcstrdup(name);
  entry->value = valueNativeFunction(name, fn, paramCount);
  entry->next = *head;
  *head = entry;
}

InterpreterResult stdCollectionsInit(Node *node, int id, RuntimeEnv *env,
                                     Error *error) {
  struct RuntimeObjectEntry *entries = NULL;
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  addEntry(&entries, "map", collMap, 2);
  addEntry(&entries, "filter", collFilter, 2);
  addEntry(&entries, "reduce", collReduce, 3);
  addEntry(&entries, "find", collFind, 2);
  addEntry(&entries, "some", collSome, 2);
  addEntry(&entries, "every", collEvery, 2);
  addEntry(&entries, "sum", collSum, 1);
  addEntry(&entries, "unique", collUnique, 1);
  addEntry(&entries, "sort", collectionsSort, 2);
  addEntry(&entries, "chunk", collChunk, 2);

  return resultNormal(valueObject(entries));
}
