#include <bade.h>

/* Modul html — escape teks untuk disisipkan ke markup.
 *
 * Rupa tidak punya tipe khusus HTML: template halaman biasanya dibangun
 * dari string. Tanpa escape, nilai dari input pengguna bisa merusak
 * struktur atau menjadi celah XSS. Modul ini menyediakan helper minimal
 * yang deterministik untuk lima karakter berbahaya. */

static InterpreterResult htmlTypeError(Error *error, const char *message) {
  if (error)
    addError(error, (ErrorInfo){.code = (char *)"TypeError",
                                .message = (char *)message,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INTERNAL});
  return resultFlow(FLOW_ERROR, valueNull());
}

/* html.escape(text) → text dengan & < > " ' di-escape. */
static InterpreterResult htmlEscape(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                    Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return htmlTypeError(error, "html.escape() expects a string");

  const char *text = argv[0].as.string;
  size_t length = strlen(text);

  /* Entitas terpanjang 6 byte (`&quot;` / `&#39;`); satu karakter sumber
   * selalu 1 byte. Alokasi konservatif ini tidak perlu realloc. */
  char *result = malloc(length * 6 + 1);
  if (!result)
    return resultNormal(valueNull());

  char *out = result;
  for (size_t i = 0; i < length; i++) {
    switch (text[i]) {
    case '&':
      memcpy(out, "&amp;", 5);
      out += 5;
      break;
    case '<':
      memcpy(out, "&lt;", 4);
      out += 4;
      break;
    case '>':
      memcpy(out, "&gt;", 4);
      out += 4;
      break;
    case '"':
      memcpy(out, "&quot;", 6);
      out += 6;
      break;
    case '\'':
      memcpy(out, "&#39;", 5);
      out += 5;
      break;
    default:
      *out++ = text[i];
      break;
    }
  }
  *out = '\0';

  RuntimeValue escaped = valueString(result);
  free(result);
  return resultNormal(escaped);
}

static void addEntry(struct RuntimeObjectEntry **head, const char *name,
                     NativeFn fn, int paramCount) {
  struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
  if (!entry)
    return;
  entry->key = gcstrdup(name);
  entry->value = valueNativeFunction(name, fn, paramCount);
  entry->next = *head;
  *head = entry;
}

InterpreterResult stdHtmlInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  struct RuntimeObjectEntry *entries = NULL;
  (void)node;
  (void)id;
  (void)env;
  (void)error;
  addEntry(&entries, "escape", htmlEscape, 1);
  return resultNormal(valueObject(entries));
}
