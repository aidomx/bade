#include <bade.h>

/* ==========================================================================
 * rpx — render engine native (C), diakses sebagai `rupa.rpx`.
 *
 * Modul Rupa `rupamod/view` tetap memegang resource scanning (dipanggil
 * sekali saat modul dimuat), tetapi seluruh hot path render dipindah ke
 * sini. Alasan utamanya bukan sekadar kecepatan: arena GC Rupa tidak
 * mengembalikan memori selama proses hidup, jadi render berulang dengan
 * `parts.push` / object scope per item menumpuk alokasi sampai proses
 * dibunuh. Di sini semua buffer antara memakai malloc/realloc/free dan
 * hanya string hasil akhir yang masuk arena GC.
 *
 * Semantik mengikuti rupamod/view/render.rp:
 *   {{path}}        teks, auto-escape
 *   {{{path}}}      HTML mentah
 *   repeat="slot"   gandakan elemen per item (scope item + @index/...)
 *   if="path"       buang elemen bila falsy; if="!path" negasi
 *   marker id="@x"  elemen dengan nama slot; bila slot string, body
 *                   diganti isi slot (dipakai layout @page).
 * ========================================================================== */

typedef struct ViewNode ViewNode;
typedef struct ViewSeg ViewSeg;

enum {
  VIEW_SEG_TEXT = 0,
  VIEW_SEG_BIND = 1,
  VIEW_SEG_CHILD = 2,
};

struct ViewSeg {
  int type;
  char *text;      /* TEXT: literal; BIND: path */
  bool raw;        /* BIND: {{{...}}} */
  ViewNode *child; /* CHILD */
};

struct ViewNode {
  char *name; /* nama marker tanpa '@' ("" bila bukan marker) */
  char *tag;
  char *open;
  char *body;
  char *html;
  int pos;
  int end;
  int idx; /* posisi di ViewParsed.found — dipakai saat menyusun children */
  ViewNode **children;
  int nchildren;

  /* hasil compile */
  ViewSeg *openSegs;
  int nopenSegs;
  ViewSeg *bodySegs;
  int nbodySegs;
  bool noClose;
  char *closeTag;
  bool hasIf;
  char *ifPath;
  bool negate;
  char *repeatPath;
  bool compiled;

  /* cache node dari object Rupa (key = pointer entries) */
  void *cacheKey;
  ViewNode *cacheNext;
};

typedef struct {
  char *source;
  ViewNode *root;
  ViewNode **found;
  int nfound;
  RuntimeValue array;
  bool hasArray;
} ViewParsed;

typedef struct ViewScope {
  bool hasObj;
  RuntimeValue obj;
  /* Slot cadangan (mis. `meta` otomatis): hanya dibaca bila lookup di
   * `obj` gagal/null, tanpa menyalin objek slot pada setiap render. */
  bool hasFallback;
  RuntimeValue fallback;
  bool repeat;
  bool hasItem;
  RuntimeValue item;
  int index;
  int total;
  struct ViewScope *parent;
} ViewScope;

typedef struct {
  char *data;
  size_t len;
  size_t cap;
  bool ok;
} ViewBuf;

static ViewNode *g_objCache = NULL;
static ViewParsed g_parsed = {0};

/* ==================== util string ==================== */

static char *viewStrndup(const char *s, size_t n) {
  char *out = malloc(n + 1);
  if (!out) return NULL;
  if (n) memcpy(out, s, n);
  out[n] = '\0';
  return out;
}

static char *viewStrdup(const char *s) {
  if (!s) s = "";
  return viewStrndup(s, strlen(s));
}

static char *viewTrimDup(const char *s, size_t n) {
  size_t a = 0, b = n;
  while (a < b && isspace((unsigned char)s[a]))
    a++;
  while (b > a && isspace((unsigned char)s[b - 1]))
    b--;
  return viewStrndup(s + a, b - a);
}

static bool viewEndsWith(const char *s, const char *suffix) {
  if (!s || !suffix) return false;
  size_t n = strlen(s), m = strlen(suffix);
  return n >= m && strcmp(s + n - m, suffix) == 0;
}

/* `<layout>` adalah pseudo-tag akar dokumen: di .rpx ia menjadi
 * `<!doctype html><html>…</html>`. Tanpa aturan ini tag tersebut tidak
 * ber-marker, jadi tidak pernah terdaftar dan isinya hilang dari output. */
static bool viewIsLayoutTagAt(const char *source, size_t lpos, size_t gpos) {
  if (source[lpos + 1] == '/') return false; /* </layout> */
  size_t at = lpos + 1;
  if (at + 6 > gpos) return false;
  if (strncasecmp(source + at, "layout", 6) != 0) return false;
  char next = source[at + 6];
  return next == '>' || next == ' ' || next == '\n' || next == '\t' || next == '\r' || next == '/';
}

static bool viewIsVoidTag(const char *tag) {
  static const char *const voids[] = {"area",  "base", "br",   "col",   "embed",  "hr",    "img",
                                      "input", "link", "meta", "param", "source", "track", "wbr"};
  if (!tag) return false;
  for (size_t i = 0; i < sizeof(voids) / sizeof(voids[0]); i++)
    if (strcasecmp(tag, voids[i]) == 0) return true;
  return false;
}

/* ==================== buffer ==================== */

static bool viewBufReserve(ViewBuf *b, size_t extra) {
  if (!b->ok) return false;
  if (b->len + extra + 1 <= b->cap) return true;
  size_t cap = b->cap ? b->cap : 256;
  while (cap < b->len + extra + 1)
    cap *= 2;
  char *grown = realloc(b->data, cap);
  if (!grown) {
    b->ok = false;
    return false;
  }
  b->data = grown;
  b->cap = cap;
  return true;
}

static void viewBufAppendN(ViewBuf *b, const char *s, size_t n) {
  if (!b->ok || !s || n == 0) return;
  if (!viewBufReserve(b, n)) return;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static void viewBufAppend(ViewBuf *b, const char *s) {
  if (s) viewBufAppendN(b, s, strlen(s));
}

static void viewBufAppendEscaped(ViewBuf *b, const char *s, size_t n) {
  if (!b->ok || !s) return;
  size_t start = 0;
  for (size_t i = 0; i < n; i++) {
    const char *rep = NULL;
    size_t repLen = 0;
    switch (s[i]) {
    case '&':
      rep = "&amp;";
      repLen = 5;
      break;
    case '<':
      rep = "&lt;";
      repLen = 4;
      break;
    case '>':
      rep = "&gt;";
      repLen = 4;
      break;
    case '"':
      rep = "&quot;";
      repLen = 6;
      break;
    case '\'':
      rep = "&#39;";
      repLen = 5;
      break;
    default:
      break;
    }
    if (!rep) continue;
    if (i > start) viewBufAppendN(b, s + start, i - start);
    viewBufAppendN(b, rep, repLen);
    start = i + 1;
  }
  if (start < n) viewBufAppendN(b, s + start, n - start);
}

/* ==================== atribut tag ==================== */

static char *viewMakePair(const char *name) {
  size_t n = strlen(name);
  char *pair = malloc(n + 3);
  if (!pair) return NULL;
  memcpy(pair, name, n);
  pair[n] = '=';
  pair[n + 1] = '"';
  pair[n + 2] = '\0';
  return pair;
}

static const char *viewFindAttrStart(const char *tag, const char *pair) {
  size_t plen = strlen(pair);
  char *prefixed = malloc(plen + 2);
  if (!prefixed) return NULL;
  prefixed[0] = ' ';
  memcpy(prefixed + 1, pair, plen + 1);
  const char *k = strstr(tag, prefixed);
  if (!k) {
    prefixed[0] = '\n';
    k = strstr(tag, prefixed);
  }
  free(prefixed);
  return k;
}

/* Varian tanpa alokasi dari viewAttrValue untuk potongan tag [tag, tag+n)
 * di dalam sumber. Aturan batas sama: atribut didahului spasi atau newline
 * dan berbentuk name="...". Dipakai jalur parse agar tag non-marker tidak
 * perlu disalin sama sekali. */
static bool viewSliceAttr(const char *tag, size_t n, const char *name, const char **value,
                          size_t *valueLen) {
  size_t nameLen = strlen(name);
  for (size_t i = 0; i + nameLen + 3 <= n; i++) {
    if (tag[i] != ' ' && tag[i] != '\n') continue;
    if (memcmp(tag + i + 1, name, nameLen) != 0) continue;
    size_t q = i + 1 + nameLen;
    if (q + 2 >= n || tag[q] != '=' || tag[q + 1] != '"') continue;
    size_t start = q + 2;
    const char *end = memchr(tag + start, '"', n - start);
    if (!end) return false;
    *value = tag + start;
    *valueLen = (size_t)(end - (tag + start));
    return true;
  }
  return false;
}

/* Nilai atribut name="..." ("" bila tidak ada). */
static char *viewAttrValue(const char *tag, const char *name) {
  if (!tag || !name) return viewStrdup("");
  char *pair = viewMakePair(name);
  if (!pair) return viewStrdup("");
  const char *k = viewFindAttrStart(tag, pair);
  if (!k) {
    free(pair);
    return viewStrdup("");
  }
  const char *start = k + 1 + strlen(pair);
  const char *q = strchr(start, '"');
  char *out = q ? viewStrndup(start, (size_t)(q - start)) : viewStrdup("");
  free(pair);
  return out;
}

/* Buang atribut direktif beserta whitespace di depannya. */
static char *viewStripAttr(const char *tag, const char *name) {
  if (!tag || !name) return viewStrdup(tag ? tag : "");
  char *pair = viewMakePair(name);
  if (!pair) return viewStrdup(tag);
  const char *k = viewFindAttrStart(tag, pair);
  if (!k) {
    free(pair);
    return viewStrdup(tag);
  }
  const char *start = k + 1 + strlen(pair);
  const char *q = strchr(start, '"');
  if (!q) {
    free(pair);
    return viewStrdup(tag);
  }
  size_t len = strlen(tag);
  size_t from = (size_t)(k - tag);
  size_t qpos = (size_t)(q - tag);
  size_t tail = len - qpos - 1;
  char *out = malloc(from + tail + 1);
  if (!out) {
    free(pair);
    return viewStrdup(tag);
  }
  memcpy(out, tag, from);
  memcpy(out + from, tag + qpos + 1, tail);
  out[from + tail] = '\0';
  free(pair);
  return out;
}

/* ==================== segmen {{...}} ==================== */

static void viewPushSeg(ViewSeg **segs, int *count, int *cap, ViewSeg seg) {
  if (*count >= *cap) {
    int next = *cap ? *cap * 2 : 8;
    ViewSeg *grown = realloc(*segs, sizeof(ViewSeg) * (size_t)next);
    if (!grown) return;
    *segs = grown;
    *cap = next;
  }
  (*segs)[(*count)++] = seg;
}

static void viewPushText(ViewSeg **segs, int *count, int *cap, const char *text, size_t n) {
  char *copy = viewStrndup(text, n);
  if (!copy) return;
  viewPushSeg(segs, count, cap, (ViewSeg){.type = VIEW_SEG_TEXT, .text = copy});
}

static ViewSeg *viewSegmentsN(const char *text, size_t n, int *outCount) {
  ViewSeg *segs = NULL;
  int count = 0, cap = 0;
  size_t pos = 0;

  while (pos < n) {
    size_t k = pos;
    while (k + 1 < n && !(text[k] == '{' && text[k + 1] == '{'))
      k++;
    if (k + 1 >= n) {
      viewPushText(&segs, &count, &cap, text + pos, n - pos);
      break;
    }

    /* `\{{` → literal `{{` */
    if (k > pos && text[k - 1] == '\\') {
      size_t prefix = k - 1 - pos;
      char *tmp = malloc(prefix + 3);
      if (tmp) {
        if (prefix) memcpy(tmp, text + pos, prefix);
        tmp[prefix] = '{';
        tmp[prefix + 1] = '{';
        tmp[prefix + 2] = '\0';
        viewPushSeg(&segs, &count, &cap, (ViewSeg){.type = VIEW_SEG_TEXT, .text = tmp});
      }
      pos = k + 2;
      continue;
    }

    if (k > pos) viewPushText(&segs, &count, &cap, text + pos, k - pos);

    bool raw = false;
    size_t openLen = 2;
    if (k + 2 < n && text[k] == '{' && text[k + 1] == '{' && text[k + 2] == '{') {
      raw = true;
      openLen = 3;
    }
    const char *close = raw ? "}}}" : "}}";
    size_t closeLen = raw ? 3 : 2;
    size_t e = k + openLen;
    while (e + closeLen <= n && memcmp(text + e, close, closeLen) != 0)
      e++;
    if (e + closeLen > n) {
      viewPushText(&segs, &count, &cap, text + k, n - k);
      break;
    }

    char *path = viewTrimDup(text + k + openLen, e - (k + openLen));
    viewPushSeg(&segs, &count, &cap, (ViewSeg){.type = VIEW_SEG_BIND, .text = path, .raw = raw});
    pos = e + closeLen;
  }

  *outCount = count;
  return segs;
}

static ViewSeg *viewSegments(const char *text, int *outCount) {
  if (!text) text = "";
  return viewSegmentsN(text, strlen(text), outCount);
}

static void viewFreeSegs(ViewSeg *segs, int n) {
  if (!segs) return;
  for (int i = 0; i < n; i++)
    if (segs[i].type != VIEW_SEG_CHILD) free(segs[i].text);
  free(segs);
}

/* ==================== compile ==================== */

/* "<layout …>" → "<html …>" (atribut tetap). */
static char *viewLayoutOpenAsHtml(const char *open) {
  if (!open) return viewStrdup("<html>");
  if (strncasecmp(open, "<layout", 7) != 0) return viewStrdup(open);
  size_t len = strlen(open);
  size_t restLen = len > 7 ? len - 7 : 0;
  char *out = malloc(5 + restLen + 1);
  if (!out) return viewStrdup(open);
  memcpy(out, "<html", 5);
  if (restLen) memcpy(out + 5, open + 7, restLen);
  out[5 + restLen] = '\0';
  return out;
}

static void viewCompile(ViewNode *node) {
  if (!node || node->compiled) return;
  node->compiled = true;

  char *withoutRepeat = viewStripAttr(node->open ? node->open : "", "repeat");
  char *open = viewStripAttr(withoutRepeat, "if");
  free(withoutRepeat);

  /* `<layout>` → `<html>`: pseudo-tag akar dokumen dipetakan ke elemen
   * html, atributnya dipertahankan. Doctype ditambahkan renderDocument. */
  bool layoutTag = node->tag && strcasecmp(node->tag, "layout") == 0;
  if (layoutTag) {
    char *asHtml = viewLayoutOpenAsHtml(open);
    free(open);
    open = asHtml;
    free(node->tag);
    node->tag = viewStrdup("html");
  }

  node->openSegs = viewSegments(open, &node->nopenSegs);
  free(open);

  char *ifValue = viewAttrValue(node->open ? node->open : "", "if");
  node->hasIf = ifValue && ifValue[0] != '\0';
  if (node->hasIf) {
    const char *p = ifValue;
    if (*p == '!') {
      node->negate = true;
      p++;
    }
    node->ifPath = viewTrimDup(p, strlen(p));
  } else {
    node->ifPath = viewStrdup("");
  }
  free(ifValue);

  node->repeatPath = viewAttrValue(node->open ? node->open : "", "repeat");

  node->noClose = viewEndsWith(node->open, "/>") || viewIsVoidTag(node->tag ? node->tag : "");

  const char *tag = node->tag ? node->tag : "";
  size_t tagLen = strlen(tag);
  node->closeTag = malloc(tagLen + 4);
  if (node->closeTag) {
    node->closeTag[0] = '<';
    node->closeTag[1] = '/';
    memcpy(node->closeTag + 2, tag, tagLen);
    node->closeTag[tagLen + 2] = '>';
    node->closeTag[tagLen + 3] = '\0';
  }

  /* Body: teks dan anak disusun sekali, posisi anak dicari dari html-nya
   * (sama dengan compile() versi Rupa). */
  ViewSeg *pieces = NULL;
  int pcount = 0, pcap = 0;
  const char *rest = node->body ? node->body : "";
  for (int i = 0; i < node->nchildren; i++) {
    ViewNode *child = node->children[i];
    if (!child || !child->html || !child->html[0]) continue;
    const char *found = strstr(rest, child->html);
    if (!found) continue;
    int bcount = 0;
    ViewSeg *before = viewSegmentsN(rest, (size_t)(found - rest), &bcount);
    for (int j = 0; j < bcount; j++)
      viewPushSeg(&pieces, &pcount, &pcap, before[j]);
    free(before);
    viewPushSeg(&pieces, &pcount, &pcap, (ViewSeg){.type = VIEW_SEG_CHILD, .child = child});
    rest = found + strlen(child->html);
  }
  int tcount = 0;
  ViewSeg *tail = viewSegmentsN(rest, strlen(rest), &tcount);
  for (int j = 0; j < tcount; j++)
    viewPushSeg(&pieces, &pcount, &pcap, tail[j]);
  free(tail);
  node->bodySegs = pieces;
  node->nbodySegs = pcount;

  for (int i = 0; i < node->nchildren; i++)
    viewCompile(node->children[i]);
}

/* ==================== resolve scope ==================== */

static bool viewObjectGetPath(RuntimeValue obj, const char *path, RuntimeValue *out) {
  if (obj.type != VALUE_OBJECT || !path) return false;
  RuntimeValue current = obj;
  const char *p = path;
  while (*p && current.type == VALUE_OBJECT) {
    const char *start = p;
    while (*p && *p != '.')
      p++;
    size_t segLen = (size_t)(p - start);
    bool found = false;
    for (struct RuntimeObjectEntry *e = current.as.object.entries; e; e = e->next) {
      /* Cocokkan prefiks dulu (strncmp berhenti di NUL), baru pastikan key
       * tepat sepanjang segLen — tanpa strlen penuh per entri. */
      if (e->key && strncmp(e->key, start, segLen) == 0 && e->key[segLen] == '\0') {
        current = e->value;
        found = true;
        break;
      }
    }
    if (!found) return false;
    if (*p == '.') p++;
  }
  if (out) *out = current;
  return true;
}

static RuntimeValue viewResolve(ViewScope *scope, const char *path) {
  if (!scope || !path || !path[0]) return valueNull();

  for (ViewScope *s = scope; s; s = s->parent) {
    if (s->repeat) {
      /* Nama khusus hanya mungkin diawali '@' atau '_', atau kata
       * "item"; path biasa (mis. "title") melewati semua strcmp ini. */
      const char *rest = NULL;
      if (path[0] == '@') {
        if (strcmp(path, "@value") == 0) {
          if (s->hasItem && s->item.type != VALUE_NULL) return s->item;
        } else if (strcmp(path, "@index") == 0) {
          return valueNumber(s->index);
        } else if (strcmp(path, "@first") == 0) {
          return valueBoolean(s->index == 0);
        } else if (strcmp(path, "@last") == 0) {
          return valueBoolean(s->index == s->total - 1);
        } else if (strncmp(path, "@value.", 7) == 0) {
          rest = path + 7;
        }
      } else if (path[0] == '_') {
        if (strcmp(path, "__item") == 0) {
          if (s->hasItem && s->item.type != VALUE_NULL) return s->item;
        } else if (strncmp(path, "__item.", 7) == 0) {
          rest = path + 7;
        }
      } else {
        if (strcmp(path, "item") == 0) {
          if (s->hasItem && s->item.type != VALUE_NULL) return s->item;
        } else if (strncmp(path, "item.", 5) == 0) {
          rest = path + 5;
        }
      }
      if (rest && s->hasItem) {
        RuntimeValue v;
        if (viewObjectGetPath(s->item, rest, &v) && v.type != VALUE_NULL) return v;
      }
    }

    if (s->hasObj) {
      RuntimeValue v;
      if (viewObjectGetPath(s->obj, path, &v) && v.type != VALUE_NULL) return v;
    }

    if (s->repeat && s->hasItem && s->item.type == VALUE_OBJECT) {
      RuntimeValue v;
      if (viewObjectGetPath(s->item, path, &v) && v.type != VALUE_NULL) return v;
    }

    if (s->hasFallback) {
      RuntimeValue v;
      if (viewObjectGetPath(s->fallback, path, &v) && v.type != VALUE_NULL) return v;
    }
  }
  return valueNull();
}

/* ==================== render ==================== */

static bool viewTruthy(RuntimeValue v) {
  switch (v.type) {
  case VALUE_NULL:
    return false;
  case VALUE_BOOLEAN:
    return v.as.boolean;
  case VALUE_STRING:
    return v.as.string && v.as.string[0] != '\0';
  case VALUE_NUMBER:
    return v.as.number != 0;
  case VALUE_DECIMAL:
    return v.as.decimal != 0;
  case VALUE_ARRAY:
    return v.as.array.length > 0;
  default:
    return true;
  }
}

static void viewAppendValue(ViewBuf *b, RuntimeValue v, bool escape) {
  switch (v.type) {
  case VALUE_STRING: {
    const char *s = v.as.string ? v.as.string : "";
    if (escape)
      viewBufAppendEscaped(b, s, strlen(s));
    else
      viewBufAppend(b, s);
    break;
  }
  case VALUE_NUMBER: {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", v.as.number);
    viewBufAppend(b, tmp);
    break;
  }
  case VALUE_DECIMAL: {
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%g", v.as.decimal);
    viewBufAppend(b, tmp);
    break;
  }
  case VALUE_BOOLEAN:
    viewBufAppend(b, v.as.boolean ? "true" : "false");
    break;
  default:
    /* null, array, object → "" (sama dengan scalar() versi Rupa). */
    break;
  }
}

static void viewRunSegs(ViewBuf *b, ViewSeg *segs, int n, ViewScope *scope);
static void viewRenderNode(ViewBuf *b, ViewNode *node, ViewScope *scope);
static void viewRenderOnce(ViewBuf *b, ViewNode *node, ViewScope *scope);

static void viewRunSegs(ViewBuf *b, ViewSeg *segs, int n, ViewScope *scope) {
  for (int i = 0; i < n; i++) {
    ViewSeg *seg = &segs[i];
    if (seg->type == VIEW_SEG_TEXT) {
      viewBufAppend(b, seg->text);
    } else if (seg->type == VIEW_SEG_BIND) {
      RuntimeValue v = viewResolve(scope, seg->text);
      viewAppendValue(b, v, !seg->raw);
    } else if (seg->type == VIEW_SEG_CHILD) {
      viewRenderNode(b, seg->child, scope);
    }
  }
}

static void viewRenderOnce(ViewBuf *b, ViewNode *node, ViewScope *scope) {
  viewRunSegs(b, node->openSegs, node->nopenSegs, scope);
  if (node->noClose) return;

  if (node->name && node->name[0]) {
    RuntimeValue slot = viewResolve(scope, node->name);
    if (slot.type == VALUE_STRING) {
      viewBufAppend(b, slot.as.string ? slot.as.string : "");
      viewBufAppend(b, node->closeTag);
      return;
    }
  }

  viewRunSegs(b, node->bodySegs, node->nbodySegs, scope);
  viewBufAppend(b, node->closeTag);
}

static void viewRenderNode(ViewBuf *b, ViewNode *node, ViewScope *scope) {
  if (!node) return;

  if (node->hasIf) {
    bool ok = viewTruthy(viewResolve(scope, node->ifPath));
    if (node->negate) ok = !ok;
    if (!ok) return;
  }

  if (node->repeatPath && node->repeatPath[0]) {
    RuntimeValue items = viewResolve(scope, node->repeatPath);
    if (items.type != VALUE_ARRAY) return;
    int total = items.as.array.length;
    for (int i = 0; i < total; i++) {
      ViewScope child;
      memset(&child, 0, sizeof(child));
      child.repeat = true;
      child.hasItem = true;
      child.item = items.as.array.items[i];
      child.index = i;
      child.total = total;
      child.parent = scope;
      viewRenderOnce(b, node, &child);
    }
    return;
  }

  viewRenderOnce(b, node, scope);
}

/* ==================== object Rupa → ViewNode ==================== */

static char *viewObjStr(RuntimeValue obj, const char *key, const char *fallback) {
  RuntimeValue v;
  if (valueObjectGet(obj, key, &v) && v.type == VALUE_STRING && v.as.string)
    return viewStrdup(v.as.string);
  return viewStrdup(fallback ? fallback : "");
}

static ViewNode *viewNodeFromObject(RuntimeValue obj) {
  if (obj.type != VALUE_OBJECT) return NULL;

  void *key = (void *)obj.as.object.entries;
  /* Jalur panas renderAll: elemen yang sama dipanggil berulang. */
  static _Thread_local void *lastKey;
  static _Thread_local ViewNode *lastNode;
  if (key && key == lastKey) return lastNode;

  for (ViewNode *cached = g_objCache; cached; cached = cached->cacheNext)
    if (cached->cacheKey == key) {
      lastKey = key;
      lastNode = cached;
      return cached;
    }

  RuntimeValue hidden;
  if (valueObjectGet(obj, "__view_node", &hidden) && hidden.type == VALUE_PTR && hidden.as.ptr) {
    lastKey = key;
    lastNode = (ViewNode *)hidden.as.ptr;
    return lastNode;
  }

  ViewNode *node = calloc(1, sizeof(*node));
  if (!node) return NULL;
  node->cacheKey = key;
  node->name = viewObjStr(obj, "name", "");
  node->tag = viewObjStr(obj, "tag", "");
  node->open = viewObjStr(obj, "open", "");
  node->body = viewObjStr(obj, "body", "");
  node->html = viewObjStr(obj, "html", "");

  RuntimeValue kids;
  if (valueObjectGet(obj, "children", &kids) && kids.type == VALUE_ARRAY) {
    node->nchildren = kids.as.array.length;
    if (node->nchildren > 0) {
      node->children = calloc((size_t)node->nchildren, sizeof(ViewNode *));
      if (node->children) {
        for (int i = 0; i < node->nchildren; i++)
          node->children[i] = viewNodeFromObject(kids.as.array.items[i]);
      }
    }
  }

  node->cacheNext = g_objCache;
  g_objCache = node;
  return node;
}

/* ==================== parser HTML untuk renderHtml/parse ==================== */

static void viewPushNode(ViewNode ***arr, int *count, int *cap, ViewNode *node) {
  if (*count >= *cap) {
    int next = *cap ? *cap * 2 : 8;
    ViewNode **grown = realloc(*arr, sizeof(ViewNode *) * (size_t)next);
    if (!grown) return;
    *arr = grown;
    *cap = next;
  }
  (*arr)[(*count)++] = node;
}

static char *viewExtractTagName(const char *tag) {
  size_t i = 0;
  if (tag[0] == '<') i = 1;
  size_t start = i;
  while (tag[i] && !isspace((unsigned char)tag[i]) && tag[i] != '>' && tag[i] != '/')
    i++;
  return viewStrndup(tag + start, i - start);
}

/* Cari close tag yang benar-benar menutup elemen (hitung sarang tag senama). */
static long viewMatchClose(const char *html, const char *tagName, size_t from) {
  size_t tagLen = strlen(tagName);
  char *close = malloc(tagLen + 4);
  char *open = malloc(tagLen + 2);
  if (!close || !open) {
    free(close);
    free(open);
    return -1;
  }
  close[0] = '<';
  close[1] = '/';
  memcpy(close + 2, tagName, tagLen);
  close[tagLen + 2] = '>';
  close[tagLen + 3] = '\0';
  open[0] = '<';
  memcpy(open + 1, tagName, tagLen);
  open[tagLen + 1] = '\0';

  int depth = 1;
  size_t pos = from;
  long result = -1;
  while (1) {
    const char *c = strstr(html + pos, close);
    if (!c) break;
    const char *scan = strstr(html + pos, open);
    while (scan && scan < c) {
      char next = scan[tagLen + 1];
      if (next == ' ' || next == '>' || next == '/' || next == '\n' || next == '\t') depth++;
      scan = strstr(scan + tagLen + 1, open);
    }
    depth--;
    if (depth == 0) {
      result = (long)(c - html);
      break;
    }
    pos = (size_t)(c - html) + tagLen + 3;
  }

  free(close);
  free(open);
  return result;
}

static void viewBuildChildren(ViewNode **found, int n) {
  if (n <= 0) return;
  ViewNode **stack = calloc((size_t)n, sizeof(ViewNode *));
  if (!stack) return;
  int sp = 0;
  for (int i = 0; i < n; i++) {
    ViewNode *el = found[i];
    while (sp > 0) {
      ViewNode *top = stack[sp - 1];
      if (top->pos < el->pos && el->end <= top->end) break;
      sp--;
    }
    if (sp > 0) {
      ViewNode *parent = stack[sp - 1];
      ViewNode **grown =
          realloc(parent->children, sizeof(ViewNode *) * (size_t)(parent->nchildren + 1));
      if (grown) {
        parent->children = grown;
        parent->children[parent->nchildren++] = el;
      }
    }
    stack[sp++] = el;
  }
  free(stack);
}

static void viewParsedFree(ViewParsed *p);

/* Parse `source` ke slot yang diberikan. Tidak menyentuh cache; pemanggil
 * mengatur umur slot (g_parsed untuk cache, lokal untuk parseFresh). */
static bool viewParseInto(ViewParsed *p, const char *source) {
  if (!p) return false;
  if (!source) source = "";
  memset(p, 0, sizeof(*p));
  p->source = viewStrdup(source);

  ViewNode **found = NULL;
  int nfound = 0, fcap = 0;
  size_t len = strlen(source);
  size_t pos = 0;

  while (pos < len) {
    const char *lt = memchr(source + pos, '<', len - pos);
    if (!lt) break;
    size_t lpos = (size_t)(lt - source);
    const char *gt = memchr(source + lpos, '>', len - lpos);
    if (!gt) break;
    size_t gpos = (size_t)(gt - source);

    /* Deteksi marker langsung di sumber: tag non-marker tidak perlu
     * disalin ke string sementara. */
    const char *idValue = NULL;
    size_t idLen = 0;
    bool hasMarker = viewSliceAttr(source + lpos, gpos - lpos + 1, "id", &idValue, &idLen) &&
                     idLen >= 2 && idValue[0] == '@';
    /* Akar `<layout>` terdaftar implisit sebagai marker `layout`, sehingga
     * cukup menulis `<layout></layout>` tanpa id. */
    bool layoutTag = viewIsLayoutTagAt(source, lpos, gpos);
    if (!hasMarker && !layoutTag) {
      pos = gpos + 1;
      continue;
    }

    char *tag = viewStrndup(source + lpos, gpos - lpos + 1);
    if (!tag) break;
    char *name = hasMarker ? viewStrndup(idValue + 1, idLen - 1) : viewStrdup("layout");
    char *tagName = viewExtractTagName(tag);
    bool selfClose = gpos > lpos && source[gpos - 1] == '/';
    char *body = NULL;
    size_t endPos = gpos + 1;

    if (!selfClose) {
      long cl = viewMatchClose(source, tagName, gpos + 1);
      if (cl >= 0) {
        size_t closeLen = strlen(tagName) + 3;
        body = viewStrndup(source + gpos + 1, (size_t)cl - (gpos + 1));
        endPos = (size_t)cl + closeLen;
      }
    }
    if (!body) body = viewStrdup("");

    ViewNode *node = calloc(1, sizeof(*node));
    if (node) {
      node->name = name;
      node->tag = tagName;
      node->open = tag;
      node->body = body;
      node->html = viewStrndup(source + lpos, endPos - lpos);
      node->pos = (int)lpos;
      node->end = (int)endPos;
      node->idx = nfound; /* posisi di `found` — dipakai viewBuildObjects */
      viewPushNode(&found, &nfound, &fcap, node);
    } else {
      free(name);
      free(tagName);
      free(body);
      free(tag);
    }
    pos = gpos + 1;
  }

  viewBuildChildren(found, nfound);

  ViewNode *root = calloc(1, sizeof(*root));
  if (root) {
    root->name = viewStrdup("");
    root->tag = viewStrdup("div");
    root->open = viewStrdup("<div>");
    root->body = viewStrdup(source);
    root->html = viewStrdup("");
    root->nchildren = nfound;
    if (nfound > 0) {
      root->children = calloc((size_t)nfound, sizeof(ViewNode *));
      if (root->children) memcpy(root->children, found, sizeof(ViewNode *) * (size_t)nfound);
    }
  }

  p->root = root;
  p->found = found;
  p->nfound = nfound;
  return true;
}

/* Cache parse single-entry (key = isi sumber). Dipakai parse/renderHtml. */
static ViewParsed *viewGetParsed(const char *source) {
  if (!source) source = "";
  if (g_parsed.source && strcmp(g_parsed.source, source) == 0) return &g_parsed;

  if (g_parsed.source) {
    if (!g_parsed.hasArray) {
      viewParsedFree(&g_parsed);
    } else {
      /* Objek hasil parse bisa masih dipegang user; pointer __view_node
       * harus tetap valid. Biarkan tree lama hidup. (parseFresh tersedia
       * untuk parse sekali-pakai yang tidak menahan tree.) */
      free(g_parsed.source);
      g_parsed.source = NULL;
      g_parsed.root = NULL;
      g_parsed.found = NULL;
      g_parsed.nfound = 0;
      g_parsed.hasArray = false;
      g_parsed.array = valueNull();
    }
  }

  if (!viewParseInto(&g_parsed, source)) return NULL;
  return &g_parsed;
}

static void viewNodeFreeShallow(ViewNode *n) {
  if (!n) return;
  free(n->name);
  free(n->tag);
  free(n->open);
  free(n->body);
  free(n->html);
  free(n->closeTag);
  free(n->ifPath);
  free(n->repeatPath);
  viewFreeSegs(n->openSegs, n->nopenSegs);
  viewFreeSegs(n->bodySegs, n->nbodySegs);
  free(n->children);
  free(n);
}

static void viewParsedFree(ViewParsed *p) {
  if (!p) return;
  if (p->root) {
    for (int i = 0; i < p->root->nchildren; i++)
      viewNodeFreeShallow(p->root->children[i]);
    free(p->root->children);
    ViewNode *r = p->root;
    free(r->name);
    free(r->tag);
    free(r->open);
    free(r->body);
    free(r->html);
    free(r->closeTag);
    free(r->ifPath);
    free(r->repeatPath);
    viewFreeSegs(r->openSegs, r->nopenSegs);
    viewFreeSegs(r->bodySegs, r->nbodySegs);
    free(r);
    p->root = NULL;
  }
  free(p->found);
  p->found = NULL;
  p->nfound = 0;
  free(p->source);
  p->source = NULL;
  p->array = valueNull();
  p->hasArray = false;
}

/* ==================== hasil parse → object Rupa ==================== */

/* Isi `obj` (disediakan pemanggil) dari node. Pemanggil wajib menyimpan
 * obj di lokasi yang terlihat GC (stack/array global): ViewNode sendiri
 * dialokasi dengan calloc, jadi collector tidak memindainya.
 *
 * `attachNode` menambahkan properti `__view_node` — hanya boleh dipakai
 * kalau tree node dijamin hidup selama objek dipakai (jalur cache).
 * parseFresh membangun objek tanpa properti itu lalu membebaskan tree-nya. */
static RuntimeValue *viewNodeFillObject(ViewNode *n, RuntimeValue *obj, bool attachNode) {
  static const char *const fields[] = {"name",    "tag",  "open", "body", "html", "pos",
                                       "end",     "source", "children", "__view_node"};
  if (!n || !obj) return NULL;

  /* Satu blok GC per elemen: entri object + key + string kecil (name,
   * tag, open, source) + array children. Versi lama memakai 1 blok
   * entri + 6 blok string + 1 blok children per elemen; pada parse tanpa
   * cache ribuan blok tambahan itu memicu collector jauh lebih sering.
   * `body` dan `html` tetap blok sendiri karena ukurannya bisa sepanjang
   * dokumen — menggabungkannya membuat alokasi besar menumpuk. */
  int nf = attachNode ? 10 : 9;
  const char *texts[4] = {n->name ? n->name : "", n->tag ? n->tag : "",
                          n->open ? n->open : "", "inline"};
  size_t keyBytes = 0;
  for (int i = 0; i < nf; i++) keyBytes += strlen(fields[i]) + 1;
  size_t textBytes = 0;
  for (int i = 0; i < 4; i++) textBytes += strlen(texts[i]) + 1;

  int cc = n->nchildren > 0 ? n->nchildren : 0;
  size_t entriesBytes = sizeof(struct RuntimeObjectEntry) * (size_t)nf;
  size_t textStart = entriesBytes + keyBytes;
  size_t itemsStart = (textStart + textBytes + 7u) & ~(size_t)7u;
  size_t total = itemsStart + sizeof(RuntimeValue) * (size_t)cc;

  unsigned char *block = gccalloc(1, total);
  if (!block) {
    *obj = valueObject(NULL);
    return NULL;
  }

  struct RuntimeObjectEntry *entries = (struct RuntimeObjectEntry *)block;
  char *keyData = (char *)(block + entriesBytes);
  for (int i = 0; i < nf; i++) {
    const char *key = fields[i];
    size_t len = strlen(key) + 1;
    memcpy(keyData, key, len);
    entries[i].key = keyData;
    entries[i].value = valueNull();
    entries[i].next = (i + 1 < nf) ? &entries[i + 1] : NULL;
    keyData += len;
  }

  char *textData = (char *)(block + textStart);
  RuntimeValue sv[4];
  for (int i = 0; i < 4; i++) {
    const char *text = texts[i];
    size_t len = strlen(text) + 1;
    memcpy(textData, text, len);
    sv[i] = (RuntimeValue){.type = VALUE_STRING, .as.string = textData};
    textData += len;
  }

  entries[0].value = sv[0]; /* name */
  entries[1].value = sv[1]; /* tag */
  entries[2].value = sv[2]; /* open */
  entries[3].value = valueString(n->body ? n->body : "");
  entries[4].value = valueString(n->html ? n->html : "");
  entries[5].value = valueNumber(n->pos);
  entries[6].value = valueNumber(n->end);
  entries[7].value = sv[3]; /* source */
  entries[8].value = valueArray(NULL, 0);
  if (attachNode) entries[9].value = valuePtr(n);

  *obj = valueObject(entries);
  if (cc > 0) return (RuntimeValue *)(block + itemsStart);
  return NULL;
}

static void viewBuildObjects(ViewParsed *p, bool attachNode) {
  if (!p) return;
  int n = p->nfound;
  if (n <= 0) {
    p->array = valueArray(NULL, 0);
    p->hasArray = true;
    return;
  }

  /* Array objek harus terlihat GC selama tree dibangun. Kalau objek hanya
   * disimpan di ViewNode (malloc), collector konservatif menganggapnya
   * sampah dan membebaskan entry/string-nya di tengah proses — lalu
   * valueObjectSet berikutnya melakukan strcmp pada pointer mati
   * (SEGV). `objs` adalah variabel lokal yang menunjuk blok GC, jadi
   * stack scan me-root seluruh objek + children-nya. */
  RuntimeValue *objs = gccalloc((size_t)n, sizeof(RuntimeValue));
  if (!objs) {
    p->array = valueArray(NULL, 0);
    p->hasArray = true;
    return;
  }
  for (int i = 0; i < n; i++)
    viewNodeFillObject(p->found[i], &objs[i], attachNode);

  for (int i = 0; i < n; i++) {
    ViewNode *node = p->found[i];
    int count = node->nchildren;
    if (count <= 0) continue;
    RuntimeValue children = valueNull();
    if (!valueObjectGet(objs[i], "children", &children)) continue;
    RuntimeValue *items = children.as.array.items;
    if (!items) continue;
    for (int j = 0; j < count; j++)
      items[j] = objs[node->children[j]->idx];
    valueObjectSet(&objs[i], "children", valueArray(items, count));
  }

  p->array = valueArray(objs, n);
  p->hasArray = true;
}

/* ==================== native functions ==================== */

static InterpreterResult viewTypeError(Error *error, const char *message) {
  if (error)
    addError(error, (ErrorInfo){.code = (char *)"TypeError",
                                .message = (char *)message,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INTERNAL});
  return resultFlow(FLOW_ERROR, valueNull());
}

/* `slotsIndex` = argumen objek slot; argumen sesudahnya (bila ada)
 * menjadi slot cadangan yang hanya dipakai saat slot utama tidak punya
 * nilainya. Dipakai wrapper `rupa.view` untuk menyuntikkan `meta` tanpa
 * `json.merge` per render. */
static void viewInitScope(ViewScope *scope, int argc, RuntimeValue *argv, int slotsIndex) {
  memset(scope, 0, sizeof(*scope));
  if (argc > slotsIndex && argv[slotsIndex].type == VALUE_OBJECT) {
    scope->hasObj = true;
    scope->obj = argv[slotsIndex];
  }
  int fallbackIndex = slotsIndex + 1;
  if (argc > fallbackIndex && argv[fallbackIndex].type == VALUE_OBJECT) {
    scope->hasFallback = true;
    scope->fallback = argv[fallbackIndex];
  }
}

/* Buffer kerja per-thread yang dipakai ulang antar render. Isinya hanya
 * perantara; render tidak pernah bersarang, jadi satu buffer aman. Yang
 * dialokasikan per render tinggal string hasil akhir di arena GC — bukan
 * dua blok baru (buffer + salinan) seperti sebelumnya. */
static ViewBuf *viewScratch(void) {
  static _Thread_local ViewBuf scratch;
  scratch.len = 0;
  scratch.ok = true;
  if (scratch.data) scratch.data[0] = '\0';
  return &scratch;
}

/* Salin hasil dari buffer kerja ke string GC. Buffer tidak di-free agar
 * halaman yang sudah disentuh dipakai lagi pada render berikutnya. */
static RuntimeValue viewFinish(ViewBuf *b) {
  return valueString(b->data ? b->data : "");
}

static InterpreterResult viewRenderAllNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                             Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_OBJECT)
    return viewTypeError(error, "renderAll() expects (element, slots)");

  ViewNode *node = viewNodeFromObject(argv[0]);
  if (!node) return viewTypeError(error, "renderAll() cannot read element");

  viewCompile(node);
  ViewBuf *b = viewScratch();
  ViewScope scope;
  viewInitScope(&scope, argc, argv, 1);
  viewRenderNode(b, node, &scope);
  return resultNormal(viewFinish(b));
}

static InterpreterResult viewRenderDocumentNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                                  Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_OBJECT)
    return viewTypeError(error, "renderDocument() expects (element, slots)");

  ViewNode *node = viewNodeFromObject(argv[0]);
  if (!node) return viewTypeError(error, "renderDocument() cannot read element");

  viewCompile(node);
  ViewBuf *b = viewScratch();
  viewBufAppend(b, "<!doctype html>\n");
  ViewScope scope;
  viewInitScope(&scope, argc, argv, 1);
  viewRenderNode(b, node, &scope);
  return resultNormal(viewFinish(b));
}

/* Apakah file entry menulis pragma @unsafe:html di bagian atas?
 *
 * Dicek dari file sumber (bukan dari state lexer) supaya hasil cache
 * pipeline tidak membuat izin HTML hilang. Satu file = satu pembacaan per
 * proses, jadi mengubah pragma perlu restart proses.
 */
static bool viewEntryAllowsUnsafeHtml(void) {
  const char *path = getSourceFilePath();
  if (!path || !*path) return false;

  static char cachedPath[1024];
  static bool cached = false;
  static bool cachedValue = false;
  if (cached && !strcmp(cachedPath, path)) return cachedValue;

  snprintf(cachedPath, sizeof(cachedPath), "%s", path);
  cached = true;
  cachedValue = false;

  FILE *f = fopen(path, "rb");
  if (!f) return false;
  char buf[8192];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  cachedValue = findUnsafeHtmlPragma(buf, (int)n) >= 0;
  return cachedValue;
}

/* Apakah teks berisi tag HTML (bukan pembanding `<` biasa)? Dipakai untuk
 * menolak HTML mentah di render() pada file tanpa pragma @unsafe:html. */
static bool viewLooksLikeHtml(const char *s) {
  if (!s) return false;
  for (const char *p = s; *p; p++) {
    if (*p != '<') continue;
    char c = p[1];
    bool tagish = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '/' || c == '!';
    if (tagish && strchr(p + 1, '>')) return true;
  }
  return false;
}

static InterpreterResult viewRenderNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                          Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_OBJECT)
    return viewTypeError(error, "render() expects (element, content)");

  RuntimeValue htmlValue;
  if (!valueObjectGet(argv[0], "html", &htmlValue) || htmlValue.type != VALUE_STRING ||
      !htmlValue.as.string)
    return resultNormal(valueNull());

  const char *html = htmlValue.as.string;
  const char *gt = strchr(html, '>');
  if (!gt) return resultNormal(valueString(html));

  const char *space = strchr(html, ' ');
  const char *tagStart = html + 1;
  size_t tagLen = (!space || space > gt) ? (size_t)(gt - tagStart) : (size_t)(space - tagStart);

  size_t htmlLen = strlen(html);
  size_t closeLen = tagLen + 3; /* "</" + tag + ">" */
  size_t headLen = (size_t)(gt - html) + 1;
  if (htmlLen < closeLen || htmlLen - closeLen < headLen) return resultNormal(valueString(html));

  size_t bodyEnd = htmlLen - closeLen;

  char *contentOwned = NULL;
  const char *content = "";
  if (argc >= 2) {
    if (argv[1].type == VALUE_STRING) {
      content = argv[1].as.string ? argv[1].as.string : "";
    } else {
      contentOwned = valueTextOf(argv[1]);
      content = contentOwned ? contentOwned : "";
    }
  }

  /* HTML mentah di render() hanya untuk file yang menulis pragma
   * @unsafe:html di bagian atas. Tanpa pragma, tag ditolak supaya HTML
   * tidak masuk diam-diam; jalur aman = marker {{...}} di template. */
  if (!unsafeHtmlMode() && !viewEntryAllowsUnsafeHtml() && viewLooksLikeHtml(content)) {
    free(contentOwned);
    if (error)
      addError(error, (ErrorInfo){.code = (char *)"UnsafeHtmlError",
                                  .message = (char *)"render() rejects raw HTML; add @unsafe:html "
                                                     "at the top of the file or use {{...}} markers",
                                  .line = 1,
                                  .row = 1,
                                  .type = ERR_INTERNAL});
    return resultFlow(FLOW_ERROR, valueNull());
  }

  size_t contentLen = strlen(content);
  size_t tailLen = htmlLen - bodyEnd;
  char *out = malloc(headLen + contentLen + tailLen + 1);
  if (!out) {
    free(contentOwned);
    return resultNormal(valueNull());
  }
  memcpy(out, html, headLen);
  if (contentLen) memcpy(out + headLen, content, contentLen);
  memcpy(out + headLen + contentLen, html + bodyEnd, tailLen);
  out[headLen + contentLen + tailLen] = '\0';

  RuntimeValue result = valueString(out);
  free(out);
  free(contentOwned);
  return resultNormal(result);
}

static InterpreterResult viewRenderHtmlNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                              Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return viewTypeError(error, "renderHtml() expects (source, slots)");

  ViewParsed *parsed = viewGetParsed(argv[0].as.string);
  if (!parsed || !parsed->root) return resultNormal(valueString(""));

  viewCompile(parsed->root);
  ViewBuf *b = viewScratch();
  ViewScope scope;
  viewInitScope(&scope, argc, argv, 1);
  viewRunSegs(b, parsed->root->bodySegs, parsed->root->nbodySegs, &scope);
  return resultNormal(viewFinish(b));
}

/* Padanan `renderHtml` Node: parse + render tanpa cache. Parse ke slot
 * lokal lalu bebaskan tree setelah render — tidak mengotori cache dan
 * tidak meninggalkan alokasi yang menggantung. */
static InterpreterResult viewRenderHtmlFreshNative(int argc, RuntimeValue *argv,
                                                   RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return viewTypeError(error, "renderHtmlFresh() expects (source, slots)");

  ViewParsed tmp;
  if (!viewParseInto(&tmp, argv[0].as.string) || !tmp.root) {
    viewParsedFree(&tmp);
    return resultNormal(valueString(""));
  }

  viewCompile(tmp.root);
  ViewBuf *b = viewScratch();
  ViewScope scope;
  viewInitScope(&scope, argc, argv, 1);
  viewRunSegs(b, tmp.root->bodySegs, tmp.root->nbodySegs, &scope);

  tmp.hasArray = false;
  tmp.array = valueNull();
  viewParsedFree(&tmp);
  return resultNormal(viewFinish(b));
}

static InterpreterResult viewParseNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                         Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return viewTypeError(error, "parse() expects (source)");

  ViewParsed *parsed = viewGetParsed(argv[0].as.string);
  if (!parsed) return resultNormal(valueArray(NULL, 0));
  if (!parsed->hasArray) viewBuildObjects(parsed, true);
  return resultNormal(parsed->array);
}

/* Parse baru tanpa cache. Objek dibangun sebagai salinan mandiri (tanpa
 * `__view_node`) sehingga tree ViewNode boleh langsung dibebaskan —
 * tidak ada leak dan tidak ada pointer menggantung. Cocok untuk
 * benchmark parse tanpa cache / parse sekali-pakai. */
static InterpreterResult viewParseFreshNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                              Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return viewTypeError(error, "parseFresh() expects (source)");

  ViewParsed tmp;
  if (!viewParseInto(&tmp, argv[0].as.string)) return resultNormal(valueArray(NULL, 0));
  viewBuildObjects(&tmp, false);
  RuntimeValue out = tmp.array;

  /* Objek sudah punya salinan string + children sendiri. Bebaskan tree. */
  tmp.array = valueNull();
  tmp.hasArray = false;
  viewParsedFree(&tmp);
  return resultNormal(out);
}

/* ==================== module init ==================== */

static void viewAddEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                         int paramCount) {
  struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
  if (!entry) return;
  entry->key = gcstrdup(name);
  entry->value = valueNativeFunction(name, fn, paramCount);
  entry->next = *head;
  *head = entry;
}

InterpreterResult stdRpxInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  struct RuntimeObjectEntry *entries = NULL;
  viewAddEntry(&entries, "render", viewRenderNative, 2);
  viewAddEntry(&entries, "renderAll", viewRenderAllNative, 3);
  viewAddEntry(&entries, "renderDocument", viewRenderDocumentNative, 3);
  viewAddEntry(&entries, "renderHtml", viewRenderHtmlNative, 3);
  viewAddEntry(&entries, "renderHtmlFresh", viewRenderHtmlFreshNative, 3);
  viewAddEntry(&entries, "parse", viewParseNative, 1);
  viewAddEntry(&entries, "parseFresh", viewParseFreshNative, 1);
  return resultNormal(valueObject(entries));
}
