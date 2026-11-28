#include <bade.h>

/* memory_new.c — sistem memori type-driven: new (design/new_memory.txt).
 *
 * Layer di atas gc.c yang MEMANFAATKAN pengetahuan tipe:
 *   new Number()        — 1 elemen, ukuran otomatis sizeof(number) (zeroed)
 *   new Number(n)       — n elemen, zeroed
 *   new Number(src, n)  — realloc ke n elemen (handle lama dangling)
 *
 * Kapitalisasi PENTING: bentuknya `new Number()`, bukan `new number()`
 * — `new number()` bentrok dengan `x: number` (penanda tipe). Argument
 * new SELALU nama tipe (Number/String/Struct), tidak pernah dievaluasi.
 *
 * `n` = jumlah ELEMEN, bukan byte — byte tidak pernah muncul di API.
 * Zeroed (calloc-style): tidak ada state uninitialized.
 *
 * Unit lain hasil split memory.c:
 *   memory_index.c   — indexing VALUE_PTR (get/set interpreter+IR)
 *   memory_member.c  — member access struct + string slot
 *   memory_builtin.c — del/dupl/compare + memoryInit
 */

/* ==================== new ==================== */

/* Nama tipe dari node argumen `new`: identifier/literal, bentuk `T[]`
 * (NODE_SUBSCRIPT kosong di konteks ekspresi), atau NODE_ARRAY_TYPE. */
static bool newTypeArgName(Node *node, int id, char *buffer, size_t capacity) {
  if (!node || id < 0 || id >= node->length || !buffer || capacity == 0) return false;
  AstNode *a = &node->ast[id];
  if (a->type == NODE_IDENTIFIER) {
    int written = snprintf(buffer, capacity, "%s", a->identifier.name);
    return written > 0 && (size_t)written < capacity;
  }
  if (a->type == NODE_LITERAL_ID) {
    int written = snprintf(buffer, capacity, "%s", a->string.value);
    return written > 0 && (size_t)written < capacity;
  }
  if (a->type == NODE_SUBSCRIPT && a->subscript.index < 0) {
    AstNode *base = &node->ast[a->subscript.posId];
    const char *name = base->type == NODE_IDENTIFIER   ? base->identifier.name
                       : base->type == NODE_LITERAL_ID ? base->string.value
                                                       : NULL;
    if (!name) return false;
    int written = snprintf(buffer, capacity, "%s[]", name);
    return written > 0 && (size_t)written < capacity;
  }
  return formatAstTypeName(node, id, buffer, capacity);
}

/* Normalisasi nama tipe bentuk type-driven:
 *   "Number" -> "number", "String" -> "string", "Boolean" -> "boolean",
 *   "Decimal" -> "decimal", "Ptr" -> "ptr", lainnya verbatim
 * (struct pakai nama asli: "People", "Monster"). */
static void newTypeNormalize(const char *in, char *out, size_t capacity) {
  static const struct {
    const char *typeName;
    const char *alias;
  } aliases[] = {
      {"Number", "number"},   {"String", "string"}, {"Boolean", "boolean"},
      {"Decimal", "decimal"}, {"Ptr", "ptr"},
  };
  for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
    if (!strcmp(in, aliases[i].typeName)) {
      snprintf(out, capacity, "%s", aliases[i].alias);
      return;
    }
  }
  snprintf(out, capacity, "%s", in);
}

InterpreterResult memoryNewCall(Node *node, AstNode *ast, RuntimeEnv *env, Error *error,
                                bool *handled) {
  *handled = false;
  if (!node || !ast || ast->type != NODE_CALL) return resultNormal(valueNull());

  AstNode *calleeAst = &node->ast[ast->call.callee];
  const char *name = NULL;
  if (calleeAst->type == NODE_IDENTIFIER)
    name = calleeAst->identifier.name;
  else if (calleeAst->type == NODE_LITERAL_ID)
    name = calleeAst->string.value;
  if (!name || strcmp(name, "new") != 0) return resultNormal(valueNull());

  *handled = true;
  if (ast->call.length < 1 || ast->call.args[0] < 0 || ast->call.args[0] >= node->length)
    return resultNormal(valueNull());

  /* Arg[0] = nama tipe, tidak dievaluasi. */
  char typeRaw[256];
  if (!newTypeArgName(node, ast->call.args[0], typeRaw, sizeof(typeRaw)))
    return resultNormal(valueNull());
  char type[256];
  newTypeNormalize(typeRaw, type, sizeof(type));

  int elemSize = 0;
  bool typed = rupaMemorySizeOf(type, &elemSize) && elemSize > 0;

  if (!typed) {
    char message[512];
    snprintf(message, sizeof(message), "unknown type '%s' in new T()", type);
    addRuntimeError(error, ERR_UNDEFINED_VAR, type, message);
    return resultFlow(FLOW_ERROR, valueNull());
  }

  /* args[1..] = angka: [n] atau [src, n]. */
  RuntimeValue vals[2];
  int nvals = 0;
  for (int i = 1; i < ast->call.length; i++) {
    if (nvals >= 2) {
      addRuntimeError(error, ERR_TYPE_MISMATCH, "new T()", "expects at most 2 numbers (src, n)");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    InterpreterResult r = interpretNode(node, ast->call.args[i], env, error);
    if (r.flow != FLOW_NORMAL) return r;
    vals[nvals++] = r.value;
  }

  void *handle = NULL;
  size_t count = 1;

  if (nvals == 0) {
    /* new T() — 1 elemen, zeroed. */
    handle = gccalloc(1, (size_t)elemSize);
  } else if (nvals == 1) {
    /* new T(n) — n elemen, zeroed. */
    if (vals[0].type != VALUE_NUMBER || vals[0].as.number <= 0) {
      addRuntimeError(error, ERR_TYPE_MISMATCH, "new T(n)", "count must be a positive number");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    count = (size_t)vals[0].as.number;
    handle = gccalloc(count, (size_t)elemSize);
  } else {
    /* new T(src, n) — realloc ke n elemen. */
    if (vals[0].type != VALUE_PTR || !vals[0].as.ptr) {
      addRuntimeError(error, ERR_TYPE_MISMATCH, "new T(src, n)", "src must be a ptr");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    if (vals[1].type != VALUE_NUMBER || vals[1].as.number <= 0) {
      addRuntimeError(error, ERR_TYPE_MISMATCH, "new T(src, n)", "count must be a positive number");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    if (gcfind(vals[0].as.ptr) < 0) {
      addRuntimeError(error, ERR_MEMORY, "new T(src, n)", "pointer not owned by GC");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    count = (size_t)vals[1].as.number;
    handle = gcarray(vals[0].as.ptr, count, (size_t)elemSize);
  }

  if (!handle) {
    addRuntimeError(error, ERR_INTERNAL, "new T()", "out of memory");
    return resultFlow(FLOW_ERROR, valueNull());
  }
  /* Registry v3: tipe elemen tercatat → view/annotation check berbasis
   * lookup (sama seperti Contract dulu). */
  if (type[0]) gcregsettype(handle, type);
  return resultNormal(valuePtr(handle));
}

/* ==================== register ==================== */

/* Nama tipe bila node adalah panggilan `new T(...)` — dipakai
 * NODE_ASSIGN/IR untuk kontrak type permanen: binding `x = new Number()`
 * mencatat declared type `number` sehingga `x = "str"` ditolak. */
bool memoryNewTypeName(Node *node, int valueId, char *buffer, size_t capacity) {
  if (!node || valueId < 0 || valueId >= node->length) return false;
  /* buffer boleh NULL — mode probe (hanya deteksi, tanpa tulis nama). */
  if (buffer && capacity == 0) return false;
  AstNode *call = &node->ast[valueId];
  if (call->type != NODE_CALL || call->call.length < 1) return false;
  AstNode *callee = &node->ast[call->call.callee];
  const char *fn = callee->type == NODE_IDENTIFIER   ? callee->identifier.name
                   : callee->type == NODE_LITERAL_ID ? callee->string.value
                                                     : NULL;
  if (!fn || strcmp(fn, "new") != 0) return false;
  char raw[256];
  if (!newTypeArgName(node, call->call.args[0], raw, sizeof(raw))) return false;
  if (buffer) newTypeNormalize(raw, buffer, capacity);
  return true;
}
