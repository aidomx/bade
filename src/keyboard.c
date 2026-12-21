#include <bade.h>
#include <unistd.h>

/* rupa.keyboard — baca tombol langsung dari terminal (raw mode).
 * Dalam raw mode ISIG mati, jadi Ctrl+C diterima sebagai byte 0x03 (bukan
 * SIGINT) dan bisa dipakai untuk keluar dari program. Bila stdin bukan
 * terminal, enableRawMode gagal dan fungsi mengembalikan null. */

static void kbdAddEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                        int paramCount) {
  struct RuntimeObjectEntry *e = gccalloc(1, sizeof(*e));
  e->key = gcstrdup(name);
  e->value = valueNativeFunction(name, fn, paramCount);
  e->next = *head;
  *head = e;
}

/* key(): tunggu satu tombol. Mengembalikan kode byte (Ctrl+C = 3), null bila EOF. */
static InterpreterResult kbdKey(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;
  if (enableRawMode() == -1) return resultNormal(valueNull());
  unsigned char c = 0;
  ssize_t n = read(STDIN_FILENO, &c, 1);
  disableRawMode();
  if (n != 1) return resultNormal(valueNull());
  return resultNormal(valueNumber((long long)c));
}

/* readLine(prompt?): baca satu baris dengan echo sendiri. Enter menyelesaikan
 * baris, Backspace menghapus, Ctrl+C membatalkan. Mengembalikan null bila
 * dibatalkan (Ctrl+C) atau EOF. Escape sequence (panah, dll.) diabaikan. */
static InterpreterResult kbdReadLine(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc >= 1 && argv[0].type == VALUE_STRING && argv[0].as.string) {
    printf("%s", argv[0].as.string);
    fflush(stdout);
  }
  if (enableRawMode() == -1) return resultNormal(valueNull());

  char buf[4096];
  size_t len = 0;
  bool done = false;
  for (;;) {
    unsigned char c = 0;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n != 1) break; /* EOF */
    if (c == 3) break; /* Ctrl+C: batal */
    if (c == '\r' || c == '\n') {
      done = true;
      break;
    }
    if (c == 127 || c == 8) {
      if (len > 0) {
        len--;
        printf("\b \b");
        fflush(stdout);
      }
      continue;
    }
    if (c == 27) continue; /* ESC: abaikan */
    if (c >= 32 && c < 127 && len + 1 < sizeof(buf)) {
      buf[len++] = (char)c;
      putchar(c);
      fflush(stdout);
    }
  }
  disableRawMode();
  printf("\r\n");
  fflush(stdout);
  if (!done) return resultNormal(valueNull());
  buf[len] = '\0';
  return resultNormal(valueString(buf));
}

InterpreterResult stdKeyboardInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;
  struct RuntimeObjectEntry *entries = NULL;
  kbdAddEntry(&entries, "readLine", kbdReadLine, 1);
  kbdAddEntry(&entries, "key", kbdKey, 0);
  return resultNormal(valueObject(entries));
}
