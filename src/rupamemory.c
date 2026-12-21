#include <bade.h>

/* rupamemory.c — operasi memori rupa (global, tanpa import).
 *
 * SUNSET pin/elpin/repin/repins (design/new_memory.txt keputusan #4:
 * Replace + deprecated; design/str_memory.txt — "new Contract() sudah
 * sangat cocok"): satu-satunya API alokasi kini new/del/Contract
 * (src/stdlib/memory.c). File ini kini hanya menampung OPERASI BLOK
 * (batch 2): cset/cmove/ccpy (lapisan rendah di atas
 * handle Contract). Dup family pindah ke memory_builtin.c: dupl (dupin/
 * maxdupin) dan compare (pincmp).
 */

/* ==================== sizeof ==================== */

/* Ukuran representasi tipe rupa. Menerima nama scalar ("number"),
 * struct terdaftar, dan bentuk array "T[]" (array = {items, length}).
 * Return false bila tipe tidak dikenal. */
bool rupaMemorySizeOf(const char *type, int *outSize) {
  if (!type || !outSize) return false;

  /* Array: representasi = struct RuntimeArray (items + length). */
  size_t len = strlen(type);
  if (len >= 2 && strcmp(type + len - 2, "[]") == 0) {
    char elem[256];
    if (len - 2 >= sizeof(elem)) return false;
    memcpy(elem, type, len - 2);
    elem[len - 2] = '\0';
    int elemSize = 0;
    if (!rupaMemorySizeOf(elem, &elemSize)) return false;
    *outSize = (int)sizeof(struct RuntimeArray);
    return true;
  }

  if (!strcmp(type, "number")) {
    /* number 64-bit: VALUE_NUMBER = long long. */
    *outSize = (int)sizeof(long long);
    return true;
  }
  if (!strcmp(type, "decimal")) {
    *outSize = (int)sizeof(double);
    return true;
  }
  if (!strcmp(type, "boolean")) {
    *outSize = 1;
    return true;
  }
  if (!strcmp(type, "string")) {
    *outSize = (int)sizeof(char *);
    return true;
  }
  if (!strcmp(type, "ptr")) {
    *outSize = (int)sizeof(void *);
    return true;
  }

  /* Struct terdaftar: total ukuran field scalar-nya. */
  int structSize = 0;
  if (analyzerStructSizeOf(type, &structSize)) {
    *outSize = structSize;
    return true;
  }
  return false;
}
/* ==================== view type check handle ==================== */

/* Handle mentah mc/mcc/remc belum punya tipe elemen. Anotasi `T[]`
 * memasang tipe itu ke registry (sekali), sehingga indeks dan member
 * struct memakai ukuran elemen T. Handle dupl punya elemen 0 dan tidak
 * ikut diadopsi — dupl tetap hanya untuk "string"/"ptr". */
static bool memoryAdoptArrayType(void *ptr, const char *type) {
  size_t len = strlen(type);
  if (len < 2 || strcmp(type + len - 2, "[]") != 0) return false;

  char element[256];
  if (len - 2 >= sizeof(element)) return false;
  memcpy(element, type, len - 2);
  element[len - 2] = '\0';
  if (!element[0]) return false;

  if (gcelem(ptr) == 0) return false;
  /* Hanya elemen yang didukung indeks handle: number/decimal dan struct
   * terdaftar (view). Tipe lain ditolak agar tidak lolos cek anotasi
   * lalu gagal saat x[i] ditulis. */
  if (strcmp(element, "number") != 0 && strcmp(element, "decimal") != 0 &&
      !analyzerFindStruct(element))
    return false;
  int elemSize = 0;
  if (!rupaMemorySizeOf(element, &elemSize) || elemSize <= 0) return false;
  size_t bytes = gcsize(ptr);
  if (bytes == 0 || bytes % (size_t)elemSize != 0) return false;

  if (!gcregsettype(ptr, element)) return false;
  gcsetelem(ptr, bytes / (size_t)elemSize);
  return true;
}

/* View type check handle VALUE_PTR — SEKARANG berbasis registry v3
 * (design/new_memory.txt C4: "view check jadi lookup; provenance sizeof
 * pin jadi legacy"). Tipe handle tercatat saat alokasi:
 *   - new T() / Contract: gcregsettype(handle, T) — lookup langsung
 *   - dupl: ptr TANPA tipe — sesuai design string-slot, hanya
 *     boleh masuk variable bertipe "ptr" atau "string" (handle slot
 *     read/write-through sebagai string).
 * Return true bila value bukan handle GC (bukan urusan check ini). */
bool memoryHandleTypeCheck(RuntimeValue value, const char *type, Error *error) {
  if (!type || !*type) return true;

  if (value.type != VALUE_PTR || !value.as.ptr) return true;

  const char *have = gcregtype(value.as.ptr);
  if (have) {
    /* Anotasi bentuk elemen `T[]`: cocokkan elemen-nya (raw block). */
    const char *expected = type;
    char element[256];
    size_t len = strlen(type);
    if (len >= 2 && !strcmp(type + len - 2, "[]") && len - 2 < sizeof(element)) {
      memcpy(element, type, len - 2);
      element[len - 2] = '\0';
      expected = element;
    }
    if (!strcmp(expected, have) || !strcmp(expected, "ptr")) return true;
    if (error)
      addRuntimeError(error, ERR_TYPE_MISMATCH, type, have);
    return false;
  }

  /* Handle tanpa tipe dari mc/mcc/remc: `T[]` memberi tipe elemen. */
  if (memoryAdoptArrayType(value.as.ptr, type)) return true;

  /* Handle tanpa tipe (dupl): design str_memory.txt — slot string
   * transparan; masuk variable "string"/"ptr" OK, selain itu tolak. */
  if (!strcmp(type, "string") || !strcmp(type, "ptr")) return true;
  if (error)
    addRuntimeError(error, ERR_TYPE_MISMATCH, type,
                    "untyped handle (dupl or raw mc/mcc) — use new T() or a byte count multiple of sizeof(T)");
  return false;
}

/* ==================== operasi blok (batch 2) ==================== */

/* Validasi posisi tulis: wajib VALUE_PTR milik registry GC.
 * Posisi baca: ptr GC atau string biasa (read-only). Return NULL bila
 * valid (mengisi *out), selain itu pesan error sudah ditulis. */
static const void *memArgRead(RuntimeValue v, bool write, const char *fn, Error *error,
                              const void **out) {
  (void)fn;
  if (v.type == VALUE_PTR) {
    if (v.as.ptr && gcfind(v.as.ptr) < 0) {
      if (error)
        addError(error, (ErrorInfo){.code = "MemoryError",
                                    .message = "pointer not owned by GC",
                                    .line = 0,
                                    .row = 0,
                                    .type = ERR_MEMORY});
      return NULL;
    }
    *out = v.as.ptr;
    return *out;
  }
  if (!write && v.type == VALUE_STRING) {
    *out = v.as.string;
    return *out;
  }
  if (error)
    addError(error, (ErrorInfo){.code = "TypeError",
                                .message = write ? "expects a ptr (GC-owned)"
                                                 : "expects a ptr (GC-owned) or string",
                                .line = 0,
                                .row = 0,
                                .type = ERR_TYPE_MISMATCH});
  return NULL;
}

static int memArgSize(RuntimeValue v, const char *fn, Error *error) {
  (void)fn;
  if (v.type != VALUE_NUMBER || v.as.number < 0) {
    if (error)
      addError(error, (ErrorInfo){.code = "TypeError",
                                  .message = "expects a byte count (number)",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_TYPE_MISMATCH});
    return -1;
  }
  return v.as.number;
}

/* ccpy(dest, src, n) — memcpy pada handle; return dest.
 * (dulu copypin — rename ke identitas contract, momen registry v3.) */
static InterpreterResult builtinCcpy(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                     Error *error) {
  (void)env;
  const void *src = NULL;
  const void *dest = NULL;
  if (argc < 3 || !memArgRead(argv[0], true, "ccpy", error, &dest) ||
      !memArgRead(argv[1], false, "ccpy", error, &src) ||
      memArgSize(argv[2], "ccpy", error) < 0)
    return resultFlow(FLOW_ERROR, valueNull());
  size_t n = (size_t)argv[2].as.number;
  gccpy((void *)dest, src, n);
  return resultNormal(valuePtr((void *)dest));
}

/* cmove(dest, src, n) — memmove (aman overlap); return dest.
 * (dulu movepin.) */
static InterpreterResult builtinCmove(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                      Error *error) {
  (void)env;
  const void *src = NULL;
  const void *dest = NULL;
  if (argc < 3 || !memArgRead(argv[0], true, "cmove", error, &dest) ||
      !memArgRead(argv[1], false, "cmove", error, &src) ||
      memArgSize(argv[2], "cmove", error) < 0)
    return resultFlow(FLOW_ERROR, valueNull());
  size_t n = (size_t)argv[2].as.number;
  gcmove((void *)dest, src, n);
  return resultNormal(valuePtr((void *)dest));
}

/* cset(ptr, value, n) — memset pada handle; return ptr.
 * (dulu setpin.) */
static InterpreterResult builtinCset(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                     Error *error) {
  (void)env;
  const void *ptr = NULL;
  if (argc < 3 || !memArgRead(argv[0], true, "cset", error, &ptr) ||
      argv[1].type != VALUE_NUMBER || memArgSize(argv[2], "cset", error) < 0)
    return resultFlow(FLOW_ERROR, valueNull());
  size_t n = (size_t)argv[2].as.number;
  gcset((void *)ptr, (int)argv[1].as.number, n);
  return resultNormal(valuePtr((void *)ptr));
}

/* Register blok ops — global, tanpa import. Nama contract:
 * cset/cmove/ccpy (dulu setpin/movepin/copypin).
 * pincmp/dupin/maxdupin sudah dipensiunkan; penggantinya compare/dupl di
 * memory_builtin.c. */
void rupaMemoryInit(RuntimeEnv *env) {
  if (!env) return;
  semSet(env, "ccpy", valueNativeFunction("ccpy", builtinCcpy, 3));
  semSet(env, "cmove", valueNativeFunction("cmove", builtinCmove, 3));
  semSet(env, "cset", valueNativeFunction("cset", builtinCset, 3));
}
