#include <bade.h>

/* ============================================================
 * print_format.c — format engine print (design/next_print.txt)
 *
 * Pola 3 — printf-style: print("%s\n", "hello")
 * Pola 4 — stream target:   print(stderr, "err\n")
 *
 * Modul ini sengaja terpisah dari value.c (render nilai + pola 1)
 * dan statement.c (eksekusi NODE_PRINT, pola 2) supaya tiap file
 * tetap kecil dan tugasnya tunggal (rules.md: modular).
 *
 * Satu pintu output: printRenderArgs() merender seluruh args ke
 * satu buffer lalu menulis ke stream tujuan — dipakai interpreter
 * (statement.c), mesin IR (execute.c), dan REPL.
 * ============================================================ */

/* ==================== Pola 4: stream target ==================== */

/* Binding `stdout` / `stderr` (registered di builtins.c) membawa
 * VALUE_PTR ke FILE*. VALUE_PTR juga dipakai handle memori (pin/
 * Contract) — jadi hanya pointer identik dengan stream C asli yang
 * diterima; handle memori tidak mungkin lolos, tanpa fileno
 * (portable, tanpa asumsi layout FILE). */
FILE *printStreamOf(RuntimeValue v) {
  if (v.type != VALUE_PTR || !v.as.ptr) return NULL;
  if (v.as.ptr == (void *)stdout) return stdout;
  if (v.as.ptr == (void *)stderr) return stderr;
  return NULL;
}

/* ==================== Pola 3: printf-style ==================== */

static bool isSpecChar(char c) {
  switch (c) {
  case 's': case 'd': case 'i': case 'u': case 'x': case 'X': case 'o':
  case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'c':
  case 'p': case '%':
    return true;
  default:
    return false;
  }
}

/* Hitung konversi valid %[flags][width][.prec]spec (%% tidak dihitung).
 * >0 berarti string layak dipakai sebagai format (pola 3); string
 * polos seperti "50%" atau "a%b" menghasilkan 0 — dicetak apa adanya. */
static int countSpecs(const char *s) {
  int n = 0;
  for (const char *p = s; *p; p++) {
    if (*p != '%') continue;
    const char *q = p + 1;
    while (*q == '-' || *q == '+' || *q == '0' || (*q >= '0' && *q <= '9') || *q == '.')
      q++;
    if (!*q) break;
    if (isSpecChar(*q) && *q != '%') n++;
    p = q;
  }
  return n;
}

/* Konsumsi satu konversi %[flags][width][.prec]spec pada fmt dan
 * render hasilnya. Return jumlah karakter yang dikonsumsi (0 bila
 * bukan konversi valid — '%' dicetak literal oleh caller). */
static int formatOneSpec(char **out, size_t *len, size_t *cap, const char *fmt,
                         RuntimeValue arg, Error *error, bool *argUsed) {
  const char *q = fmt + 1;
  while (*q == '-' || *q == '+' || *q == '0' || (*q >= '0' && *q <= '9') || *q == '.')
    q++;
  if (!*q || !isSpecChar(*q)) return 0;
  char spec = *q;
  int consumed = (int)(q - fmt) + 1;

  if (spec == '%') {
    printBufAppend(out, len, cap, "%");
    return consumed;
  }

  /* %s — semua tipe di-render sejajar pola 2 (meta "__*" disembunyikan,
   * print(spec) ditolak). String dicetak mentah: format dan interpolasi
   * adalah pola terpisah (design/next_print.txt). Handle string juga
   * dibaca isinya (sejajar %s C pada char*): `new String()` lewat slot,
   * `dupl`/handle tanpa tipe sebagai NUL-terminated string GC. */
  if (spec == 's') {
    if (valueSpecRejected(arg, error)) return consumed;
    if (arg.type == VALUE_PTR && arg.as.ptr && gcfind(arg.as.ptr) >= 0) {
      RuntimeValue slot = valueNull();
      if (memoryStringSlotRead(arg.as.ptr, &slot, error)) {
        valuePrintTo(out, len, cap, slot);
        *argUsed = true;
        return consumed;
      }
      if (!gcregtype(arg.as.ptr)) {
        size_t limit = gcsize(arg.as.ptr);
        const char *s = (const char *)arg.as.ptr;
        size_t n = 0;
        while (n < limit && s[n]) n++;
        if (limit > 0 && n < limit) {
          char *tmp = malloc(n + 1);
          if (tmp) {
            memcpy(tmp, s, n);
            tmp[n] = '\0';
            printBufAppend(out, len, cap, tmp);
            free(tmp);
            *argUsed = true;
            return consumed;
          }
        }
      }
    }
    valuePrintTo(out, len, cap, arg);
    *argUsed = true;
    return consumed;
  }

  /* Konversi C dari body rupa: '%' + body + spec (semua spec yang
   * dikenali rupa valid juga sebagai konversi C untuk kind terkait). */
  /* Nilai rupa disimpan sebagai long long (64-bit). Spesifier integer harus
   * memakai modifier `ll`, kalau tidak printf membaca 32-bit dan memotong
   * angka besar (mis. "%d" untuk 499999500000 menjadi 1783293664). */
  bool integral = spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' ||
                  spec == 'X' || spec == 'o';
  size_t plen = (size_t)(q - fmt);
  char conv[64];
  if (plen + (integral ? 2 : 0) + 2 > sizeof(conv)) return 0;
  memcpy(conv, fmt, plen);
  size_t k = plen;
  if (integral) {
    conv[k++] = 'l';
    conv[k++] = 'l';
  }
  conv[k++] = spec;
  conv[k] = '\0';

  enum { K_CHR, K_DBL, K_INT, K_UINT, K_PTR } kind;
  char ch = 0;
  double d = 0;
  long long ll = 0;
  unsigned long long ull = 0;
  void *ptr = NULL;

  switch (spec) {
  case 'c':
    kind = K_CHR;
    if (arg.type == VALUE_NUMBER)
      ch = (char)arg.as.number;
    else if (arg.type == VALUE_STRING && arg.as.string && arg.as.string[0])
      ch = arg.as.string[0];
    break;
  case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
    kind = K_DBL;
    d = arg.type == VALUE_DECIMAL  ? arg.as.decimal
        : arg.type == VALUE_NUMBER ? (double)arg.as.number
                                   : 0.0;
    break;
  case 'd': case 'i':
    kind = K_INT;
    ll = arg.type == VALUE_NUMBER    ? arg.as.number
         : arg.type == VALUE_DECIMAL ? (long long)arg.as.decimal
         : arg.type == VALUE_BOOLEAN ? (arg.as.boolean ? 1 : 0)
                                     : 0;
    break;
  default: /* u x X o */
    kind = K_UINT;
    ull = arg.type == VALUE_NUMBER ? (unsigned long long)arg.as.number : 0;
    break;
  case 'p':
    kind = K_PTR;
    ptr = arg.type == VALUE_PTR ? arg.as.ptr : NULL;
    break;
  }

  char stackbuf[256];
  int n;
  switch (kind) {
  case K_CHR: n = snprintf(stackbuf, sizeof(stackbuf), conv, ch); break;
  case K_DBL: n = snprintf(stackbuf, sizeof(stackbuf), conv, d); break;
  case K_INT: n = snprintf(stackbuf, sizeof(stackbuf), conv, ll); break;
  case K_PTR: n = snprintf(stackbuf, sizeof(stackbuf), conv, ptr); break;
  default: n = snprintf(stackbuf, sizeof(stackbuf), conv, ull); break;
  }
  if (n < 0) return 0;
  if ((size_t)n < sizeof(stackbuf)) {
    printBufAppend(out, len, cap, stackbuf);
  } else {
    /* Width besar / %f presisi tinggi: format ulang ke heap. */
    char *big = malloc((size_t)n + 1);
    if (!big) return 0;
    switch (kind) {
    case K_CHR: snprintf(big, (size_t)n + 1, conv, ch); break;
    case K_DBL: snprintf(big, (size_t)n + 1, conv, d); break;
    case K_INT: snprintf(big, (size_t)n + 1, conv, ll); break;
    case K_PTR: snprintf(big, (size_t)n + 1, conv, ptr); break;
    default: snprintf(big, (size_t)n + 1, conv, ull); break;
    }
    printBufAppend(out, len, cap, big);
    free(big);
  }
  *argUsed = true;
  return consumed;
}

/* Render string format + args ke buffer (pola 3). Tanpa konversi
 * valid, semua karakter dicetak apa adanya — string biasa aman. */
static void formatPrintString(char **out, size_t *len, size_t *cap, const char *fmt,
                              RuntimeValue *args, int argc, Error *error) {
  const char *p = fmt;
  int next = 0;
  while (*p) {
    if (*p != '%') {
      char c[2] = {*p, 0};
      printBufAppend(out, len, cap, c);
      p++;
      continue;
    }
    bool used = false;
    int consumed =
        formatOneSpec(out, len, cap, p, next < argc ? args[next] : valueNull(),
                      error, &used);
    if (consumed > 0) {
      if (used) next++;
      p += consumed;
    } else {
      /* '%' + spec tak dikenal: cetak '%' apa adanya, lanjut char. */
      printBufAppend(out, len, cap, "%");
      p++;
    }
  }
}

/* ==================== Color print ==================== */

/* Bungkus rentang args yang dirender dengan escape ANSI truecolor
 * (design/next_print.txt Color print): arg color (U_RED bawaan atau
 * enum custom bertipe color) menyusul stream opsional, reset "\x1b[0m"
 * ditulis di akhir. valueColorOf() sejajar printStreamOf() — keduanya
 * mengintip args[0..] tanpa mengubah kontrak argc/argv print(). */
static void printBufAppendColor(char **out, size_t *len, size_t *cap, long long rgb) {
  char seq[32];
  int r = (int)((rgb >> 16) & 0xFF);
  int g = (int)((rgb >> 8) & 0xFF);
  int b = (int)(rgb & 0xFF);
  snprintf(seq, sizeof(seq), "\x1b[38;2;%d;%d;%dm", r, g, b);
  printBufAppend(out, len, cap, seq);
}

/* ==================== Dev request output capture ==================== */

/* Output print()/println() ke stdout selama satu request dev ditampung
 * sementara supaya access log (yang butuh status/ukuran/durasi) bisa
 * dicetak lebih dulu, lalu output handler muncul di bawahnya. Thread-local
 * karena tiap server punya thread request sendiri. */
static _Thread_local bool printCapActive = false;
static _Thread_local char *printCapBuf = NULL;
static _Thread_local size_t printCapLen = 0;
static _Thread_local size_t printCapCap = 0;

void printCaptureBegin(void) {
  printCapLen = 0;
  printCapActive = true;
}

char *printCaptureEnd(size_t *lenOut) {
  printCapActive = false;
  if (lenOut) *lenOut = printCapLen;
  char *out = printCapBuf;
  printCapBuf = NULL;
  printCapLen = 0;
  printCapCap = 0;
  return out;
}

static bool printCaptureWrite(const char *data, size_t n) {
  if (!printCapActive) return false;
  if (printCapLen + n + 1 > printCapCap) {
    size_t next = printCapCap ? printCapCap : 256;
    while (next < printCapLen + n + 1) next *= 2;
    char *grown = realloc(printCapBuf, next);
    if (!grown) return false;
    printCapBuf = grown;
    printCapCap = next;
  }
  if (n) memcpy(printCapBuf + printCapLen, data, n);
  printCapLen += n;
  printCapBuf[printCapLen] = '\0';
  return true;
}

/* ==================== Render args print ==================== */

/* Pola 1 & 2 per arg: string lewat interpolasi (bila interp), tipe
 * lain lewat valuePrintTo. print(spec) ditolak sejajar interpreter. */
static void renderOneArg(char **out, size_t *len, size_t *cap, RuntimeValue v,
                         RuntimeEnv *env, Error *error, bool interp) {
  if (valueSpecRejected(v, error)) return;
  if (v.type == VALUE_STRING) {
    if (interp)
      printStringInterpTo(out, len, cap, v.as.string, env, error);
    else
      printBufAppend(out, len, cap, v.as.string ? v.as.string : "");
    return;
  }
  valuePrintTo(out, len, cap, v);
}

/* Render satu string format + args (pola 3 + arg berlebih). Dipakai
 * print (lewat printRenderArgs, hanya saat countSpecs > 0) dan snprint
 * (selalu, paritas C: "100%%" -> "100%"). Tanpa konversi valid, fmt
 * disalin apa adanya; arg berlebih dirender dengan pemisah spasi. */
static void renderFormatArgs(char **out, size_t *len, size_t *cap, const char *fmt,
                             RuntimeValue *args, int argc, RuntimeEnv *env, Error *error,
                             bool interp) {
  int specs = countSpecs(fmt);
  formatPrintString(out, len, cap, fmt, args, argc, error);
  /* Arg lebih banyak dari konversi: sambung dengan spasi (pola 2). */
  int used = argc < specs ? argc : specs;
  for (int i = used; i < argc; i++) {
    printBufAppend(out, len, cap, " ");
    renderOneArg(out, len, cap, args[i], env, error, interp);
  }
}

/* Render argumen print ke buffer: pola 2 (multi-arg) dan pola 3
 * (printf-style). Dipakai printRenderArgs (setelah stream/color
 * ditangani) dan printlog (tanpa stream/color). */
static void renderArgsCore(char **out, size_t *len, size_t *cap, RuntimeValue *args, int argc,
                           RuntimeEnv *env, Error *error, bool interp) {
  if (argc <= 0 || !args) return;

  /* Pola 3: arg pertama string ber-format + ada sisa arg. String polos
   * tidak terpengaruh (countSpecs == 0). */
  const char *fmt = NULL;
  int specs = 0;
  if (args[0].type == VALUE_STRING && args[0].as.string && argc > 1) {
    specs = countSpecs(args[0].as.string);
    if (specs > 0) fmt = args[0].as.string;
  }

  if (fmt) {
    renderFormatArgs(out, len, cap, fmt, args + 1, argc - 1, env, error, interp);
  } else {
    for (int i = 0; i < argc; i++) {
      if (i > 0) printBufAppend(out, len, cap, " ");
      renderOneArg(out, len, cap, args[i], env, error, interp);
    }
  }
}

int printRenderArgs(RuntimeValue *args, int argc, RuntimeEnv *env, Error *error,
                    FILE *fallback, bool interp, bool *streamed) {
  *streamed = false;
  if (argc <= 0 || !args) return 0;

  /* Pola 4: arg pertama stdout/stderr = stream target (design: "karena
   * print sudah bisa membaca banyak args, jadi jika ketemu stderr atau
   * stdout ini sudah masuk jalur stdin"). */
  FILE *out = printStreamOf(args[0]);
  int first = out ? 1 : 0;
  if (!out) out = fallback;
  if (first >= argc) return first; /* print(stderr) tanpa sisa arg */

  /* Color print: arg berikutnya (setelah stream opsional) boleh berupa
   * color (U_RED bawaan / enum custom bertipe color) — sisanya
   * dirender lalu dibungkus ANSI truecolor + reset. */
  long long rgb = 0;
  bool isColor = valueColorOf(args[first], &rgb);
  if (isColor) first++;
  if (first >= argc) return first; /* print(U_RED) tanpa sisa arg */

  char *buf = NULL;
  size_t len = 0, cap = 0;
  if (isColor) printBufAppendColor(&buf, &len, &cap, rgb);

  renderArgsCore(&buf, &len, &cap, args + first, argc - first, env, error, interp);

  if (isColor) printBufAppend(&buf, &len, &cap, "\x1b[0m");

  if (buf) {
    if (out == stdout && printCapActive && printCaptureWrite(buf, len)) {
      /* Ditampung; flush setelah access log dev dicetak. */
    } else {
      fwrite(buf, 1, len, out);
    }
    free(buf);
  }
  if (out == stderr) fflush(stderr);
  *streamed = (out == stderr); /* stdout ikut buffering standar */
  return first;
}

/* ==================== println ==================== */

/* println(...) — print + tepat satu '\n' di stream yang sama.
 * Native function variadic (bukan keyword) supaya otomatis tersedia di
 * interpreter, mesin IR, dan backend C lewat jalur native call biasa.
 * interp = false: render mentah, sama dengan jalur IR dan -o, sehingga
 * output ketiga mesin identik. Newline tetap ditulis walau render
 * menghasilkan error (SpecError), sejajar print yang sudah menulis
 * sebagian output sebelum error. */
static InterpreterResult builtinPrintln(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error) {
  FILE *out = stdout;
  if (argc > 0 && argv) {
    FILE *stream = printStreamOf(argv[0]);
    if (stream) out = stream;
  }

  bool streamed = false;
  printRenderArgs(argv, argc, env, error, stdout, false, &streamed);

  if (out == stdout && printCapActive) {
    if (!printCaptureWrite("\n", 1)) fputc('\n', out);
  } else {
    fputc('\n', out);
    if (out == stderr) fflush(stderr);
  }
  return resultNormal(valueNull());
}

/* ==================== snprint ==================== */

/* snprint(dest, size, fmt, ...) — paritas snprintf C: tulis hasil
 * render ke blok GC `dest`, selalu NUL-terminated bila size > 0, dan
 * return jumlah karakter yang seharusnya ditulis (tanpa NUL) sehingga
 * bisa > size-1 saat terpotong. Tanpa interpolasi (interp = false),
 * sama seperti jalur IR/-o. `snprint(null, 0, fmt, ...)` = mode hitung
 * panjang. Semua validasi dilakukan sebelum dest disentuh. */
static InterpreterResult builtinSnprint(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error) {
  if (argc < 3) {
    addRuntimeError(error, ERR_TYPE_MISMATCH, "snprint(dest, size, fmt, ...)",
                    "expects at least 3 arguments");
    return resultFlow(FLOW_ERROR, valueNull());
  }
  if (argv[1].type != VALUE_NUMBER || argv[1].as.number < 0) {
    addRuntimeError(error, ERR_TYPE_MISMATCH, "snprint(dest, size, fmt, ...)",
                    "size must be a non-negative number");
    return resultFlow(FLOW_ERROR, valueNull());
  }
  long long size = argv[1].as.number;

  void *dest = NULL;
  if (argv[0].type == VALUE_NULL || (argv[0].type == VALUE_PTR && !argv[0].as.ptr)) {
    /* dest null hanya sah untuk mode hitung (size 0). */
    if (size > 0) {
      addRuntimeError(error, ERR_TYPE_MISMATCH, "snprint(dest, size, fmt, ...)",
                      "dest must be a GC-owned ptr when size > 0");
      return resultFlow(FLOW_ERROR, valueNull());
    }
  } else if (argv[0].type != VALUE_PTR) {
    addRuntimeError(error, ERR_TYPE_MISMATCH, "snprint(dest, size, fmt, ...)",
                    "dest must be a GC-owned ptr");
    return resultFlow(FLOW_ERROR, valueNull());
  } else {
    dest = argv[0].as.ptr;
  }

  if (dest) {
    if (gcregisview(dest)) {
      addError(error, (ErrorInfo){.code = "MemoryError",
                                  .message = "snprint: handle is a view into a struct block "
                                             "— snprint the owner block instead",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_MEMORY});
      return resultFlow(FLOW_ERROR, valueNull());
    }
    if (gcfind(dest) < 0) {
      addRuntimeError(error, ERR_MEMORY, "snprint(dest, size, fmt, ...)",
                      "dest not owned by GC");
      return resultFlow(FLOW_ERROR, valueNull());
    }
    size_t block = gcsize(dest);
    if ((size_t)size > block) {
      char message[128];
      snprintf(message, sizeof(message),
               "size %lld exceeds dest block size %zu — refusing to overflow", size, block);
      addError(error, (ErrorInfo){.code = "RangeError",
                                  .message = message,
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_INDEX_OUT_OF_BOUNDS});
      return resultFlow(FLOW_ERROR, valueNull());
    }
  }

  if (argv[2].type != VALUE_STRING) {
    addRuntimeError(error, ERR_TYPE_MISMATCH, "snprint(dest, size, fmt, ...)",
                    "fmt must be a string");
    return resultFlow(FLOW_ERROR, valueNull());
  }
  const char *fmt = argv[2].as.string ? argv[2].as.string : "";

  /* Render penuh ke buffer sementara supaya truncation tidak memotong
   * konversi di tengah; len = nilai return snprintf. */
  char *buf = NULL;
  size_t len = 0, cap = 0;
  renderFormatArgs(&buf, &len, &cap, fmt, argv + 3, argc - 3, env, error, false);

  if (dest && size > 0) {
    size_t limit = (size_t)size - 1;
    size_t copy = len < limit ? len : limit;
    if (copy > 0) memcpy(dest, buf, copy);
    ((char *)dest)[copy] = '\0';
  }
  free(buf);
  return resultNormal(valueNumber((long long)len));
}

/* ==================== printlog ==================== */

/* Antrean log untuk console browser. printlog() merender argumen dengan
 * mesin print yang sama (pola 2/3, tanpa newline) lalu menyimpannya di
 * antrean ini. rupamod/dom/dom.rp mengambilnya lewat _takeLogs() dan
 * mengirimnya ke browser sebagai script `log` (console.log). Jadi log
 * tidak ditulis ke stdout server. */
static char **printLogQueue = NULL;
static int printLogCount = 0;
static int printLogCap = 0;

static void printLogPush(const char *text) {
  if (printLogCount >= printLogCap) {
    int next = printLogCap ? printLogCap * 2 : 8;
    char **grown = realloc(printLogQueue, (size_t)next * sizeof(*grown));
    if (!grown) return;
    printLogQueue = grown;
    printLogCap = next;
  }
  size_t n = strlen(text);
  char *copy = malloc(n + 1);
  if (!copy) return;
  memcpy(copy, text, n + 1);
  printLogQueue[printLogCount++] = copy;
}

/* printlog(...) — kirim log ke console browser (console.log). Variadic,
 * pola argumen sama dengan println tanpa newline. Return null. */
static InterpreterResult builtinPrintlog(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                         Error *error) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  renderArgsCore(&buf, &len, &cap, argv, argc, env, error, false);
  printLogPush(buf ? buf : "");
  free(buf);
  return resultNormal(valueNull());
}

/* _takeLogs() — ambil dan kosongkan antrean log printlog() (internal,
 * dipakai rupa.dom untuk mengirim log ke browser). */
static InterpreterResult builtinTakeLogs(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                         Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;
  int count = printLogCount;
  if (count <= 0) return resultNormal(valueArray(NULL, 0));

  RuntimeValue *items = gccalloc((size_t)count, sizeof(*items));
  if (!items) return resultNormal(valueArray(NULL, 0));
  for (int i = 0; i < count; i++) {
    items[i] = valueString(gcstrdup(printLogQueue[i] ? printLogQueue[i] : ""));
    free(printLogQueue[i]);
  }
  free(printLogQueue);
  printLogQueue = NULL;
  printLogCount = 0;
  printLogCap = 0;
  return resultNormal(valueArray(items, count));
}

void printBuiltinsInit(RuntimeEnv *env) {
  if (!env) return;
  /* paramCount = 0 hanya metadata; native function tidak menegakkan
   * arity (interpretCall memakai ast->call.length), jadi variadic aman. */
  semSet(env, "println", valueNativeFunction("println", builtinPrintln, 0));
  semSet(env, "printlog", valueNativeFunction("printlog", builtinPrintlog, 0));
  semSet(env, "_takeLogs", valueNativeFunction("_takeLogs", builtinTakeLogs, 0));
  semSet(env, "snprint", valueNativeFunction("snprint", builtinSnprint, 3));
}
