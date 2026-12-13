#include <bade.h>

/* ==========================================================================
 * markdown — renderer markdown native (C).
 *
 * Sebelumnya renderer ditulis murni di Rupa (rupamod/markdown), tetapi
 * biayanya didominasi panggilan fungsi/method interpreter (~5-7 us per
 * panggilan). Di sini seluruh penguraian dan penyusunan HTML dilakukan
 * dalam C; hanya string hasil yang masuk arena GC.
 *
 * Modul ini diekspor langsung sebagai `rupa.markdown` — `import markdown
 * from rupa` mengikat object ini. Tidak ada lagi paket Rupa bernama
 * markdown.
 *
 * Semantik yang dipertahankan (harus sama persis dengan versi Rupa):
 *   inline : code span, strong (bintang/garis bawah ganda), em (tunggal),
 *            del (tilde ganda), link, image, backslash escape,
 *            dua spasi + newline = br, escape HTML pada teks biasa
 *   block  : heading, fence (backtick/tilde), hr, blockquote, tabel GFM,
 *            list (-, bintang, plus dan angka), paragraf
 * ========================================================================== */

/* ---------------------------- buffer dinamis ---------------------------- */

typedef struct {
  char *p;
  size_t len;
  size_t cap;
} MdBuf;

static void mdGrow(MdBuf *b, size_t extra) {
  if (b->len + extra + 1 <= b->cap) return;
  size_t cap = b->cap ? b->cap : 256;
  while (cap < b->len + extra + 1) cap *= 2;
  char *grown = realloc(b->p, cap);
  if (!grown) return; /* OOM: biarkan buffer lama (best effort) */
  b->p = grown;
  b->cap = cap;
}

static void mdPutN(MdBuf *b, const char *s, size_t n) {
  if (n == 0) return;
  mdGrow(b, n);
  if (!b->p) return;
  memcpy(b->p + b->len, s, n);
  b->len += n;
  b->p[b->len] = '\0';
}

static void mdPut(MdBuf *b, const char *s) { mdPutN(b, s, strlen(s)); }

static void mdPutC(MdBuf *b, char c) { mdPutN(b, &c, 1); }

static void mdFree(MdBuf *b) {
  free(b->p);
  b->p = NULL;
  b->len = 0;
  b->cap = 0;
}

/* ------------------------------- escape -------------------------------- */

static void mdEscapeTo(MdBuf *out, const char *s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    switch (s[i]) {
      case '&': mdPut(out, "&amp;"); break;
      case '<': mdPut(out, "&lt;"); break;
      case '>': mdPut(out, "&gt;"); break;
      case '"': mdPut(out, "&quot;"); break;
      case '\'': mdPut(out, "&#39;"); break;
      default: mdPutC(out, s[i]); break;
    }
  }
}

/* ------------------------------ utilitas -------------------------------- */

static int mdIsWordChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* Index kemunculan pertama `m` mulai `from`; -1 bila tidak ada. */
static long mdFind(const char *s, size_t n, size_t from, const char *m, size_t mlen) {
  if (mlen == 0 || n < mlen) return -1;
  for (size_t i = from; i + mlen <= n; i++) {
    if (memcmp(s + i, m, mlen) == 0) return (long)i;
  }
  return -1;
}

static void mdLtrim(const char **s, size_t *n) {
  while (*n > 0 && (**s == ' ' || **s == '\t')) {
    (*s)++;
    (*n)--;
  }
}

static void mdTrim(const char **s, size_t *n) {
  mdLtrim(s, n);
  while (*n > 0 && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t')) (*n)--;
}

/* ------------------------------ inline ---------------------------------- */

/* Penutup marker: bukan tepat setelah pembuka, tidak didahului spasi, dan
 * (untuk "_") tidak diikuti huruf/angka supaya snake_case aman. */
static long mdCloseMarker(const char *s, size_t n, const char *marker, size_t mlen,
                          size_t start, int underscore) {
  long pos = mdFind(s, n, start, marker, mlen);
  while (pos >= 0) {
    int ok = pos > (long)start;
    size_t p = (size_t)pos;
    if (ok && p > 0 && s[p - 1] == ' ') ok = 0;
    size_t after = p + mlen;
    if (ok && mlen == 2 && after < n && s[after] == marker[0]) ok = 0;
    if (ok && underscore && after < n && mdIsWordChar(s[after])) ok = 0;
    if (ok) return pos;
    pos = mdFind(s, n, p + 1, marker, mlen);
  }
  return -1;
}

/* [teks](url) mulai dari posisi "["; 1 bila valid. */
static int mdParseLink(const char *s, size_t n, size_t open, size_t *tStart, size_t *tLen,
                       size_t *uStart, size_t *uLen, size_t *next) {
  long close = mdFind(s, n, open + 1, "]", 1);
  if (close < 0) return 0;
  size_t after = (size_t)close + 1;
  if (after >= n || s[after] != '(') return 0;
  long end = mdFind(s, n, after + 1, ")", 1);
  if (end < 0) return 0;
  *tStart = open + 1;
  *tLen = (size_t)close - (open + 1);
  *uStart = after + 1;
  *uLen = (size_t)end - (after + 1);
  *next = (size_t)end + 1;
  return 1;
}

static void mdInlineTo(MdBuf *out, const char *s, size_t n) {
  size_t i = 0;

  while (i < n) {
    char c = s[i];

    if (c == '\\' && i + 1 < n) {
      mdEscapeTo(out, s + i + 1, 1);
      i += 2;
      continue;
    }

    if (c == '\n') {
      if (out->len >= 2 && out->p[out->len - 1] == ' ' && out->p[out->len - 2] == ' ') {
        out->len -= 2;
        if (out->p) out->p[out->len] = '\0';
        mdPut(out, "<br>\n");
      } else {
        mdPut(out, "\n");
      }
      i++;
      continue;
    }

    if (c == '`') {
      long close = mdFind(s, n, i + 1, "`", 1);
      if (close > (long)i) {
        mdPut(out, "<code>");
        mdEscapeTo(out, s + i + 1, (size_t)close - (i + 1));
        mdPut(out, "</code>");
        i = (size_t)close + 1;
      } else {
        mdPutC(out, '`');
        i++;
      }
      continue;
    }

    if (c == '!' && i + 1 < n && s[i + 1] == '[') {
      size_t ts, tl, us, ul, nx;
      if (mdParseLink(s, n, i + 1, &ts, &tl, &us, &ul, &nx)) {
        mdPut(out, "<img src=\"");
        mdEscapeTo(out, s + us, ul);
        mdPut(out, "\" alt=\"");
        mdEscapeTo(out, s + ts, tl);
        mdPut(out, "\">");
        i = nx;
      } else {
        mdPutC(out, '!');
        i++;
      }
      continue;
    }

    if (c == '[') {
      size_t ts, tl, us, ul, nx;
      if (mdParseLink(s, n, i, &ts, &tl, &us, &ul, &nx)) {
        mdPut(out, "<a href=\"");
        mdEscapeTo(out, s + us, ul);
        mdPut(out, "\">");
        mdInlineTo(out, s + ts, tl);
        mdPut(out, "</a>");
        i = nx;
      } else {
        mdPutC(out, '[');
        i++;
      }
      continue;
    }

    if (c == '~' && i + 1 < n && s[i + 1] == '~') {
      long close = mdCloseMarker(s, n, "~~", 2, i + 2, 0);
      if (close > 0) {
        mdPut(out, "<del>");
        mdInlineTo(out, s + i + 2, (size_t)close - (i + 2));
        mdPut(out, "</del>");
        i = (size_t)close + 2;
      } else {
        mdPutC(out, '~');
        i++;
      }
      continue;
    }

    if (c == '*' || c == '_') {
      int canOpen = 1;
      if (c == '_' && i > 0 && mdIsWordChar(s[i - 1])) canOpen = 0;

      if (canOpen && i + 1 < n && s[i + 1] == c) {
        char marker[2] = {c, c};
        long close = mdCloseMarker(s, n, marker, 2, i + 2, c == '_');
        if (close > 0) {
          mdPut(out, "<strong>");
          mdInlineTo(out, s + i + 2, (size_t)close - (i + 2));
          mdPut(out, "</strong>");
          i = (size_t)close + 2;
        } else {
          mdPutC(out, c);
          i++;
        }
      } else if (canOpen) {
        char marker[1] = {c};
        long close = mdCloseMarker(s, n, marker, 1, i + 1, c == '_');
        if (close > 0) {
          mdPut(out, "<em>");
          mdInlineTo(out, s + i + 1, (size_t)close - (i + 1));
          mdPut(out, "</em>");
          i = (size_t)close + 1;
        } else {
          mdPutC(out, c);
          i++;
        }
      } else {
        mdPutC(out, c);
        i++;
      }
      continue;
    }

    if (c == '&' || c == '<' || c == '>' || c == '"' || c == '\'') {
      mdEscapeTo(out, s + i, 1);
      i++;
      continue;
    }

    mdPutC(out, c);
    i++;
  }
}

/* ------------------------------- block ---------------------------------- */

typedef struct {
  const char *s;
  size_t n;
} MdLine;

static int mdHeadingLevel(const char *s, size_t n) {
  size_t k = 0;
  while (k < n && k < 6 && s[k] == '#') k++;
  if (k == 0) return 0;
  if (k >= n) return 0;
  if (s[k] != ' ') return 0;
  return (int)k;
}

/* Fence: hasil marker + lang. 1 bila baris adalah fence. */
static int mdFenceInfo(const char *s, size_t n, const char **marker, size_t *markerLen,
                       const char **lang, size_t *langLen) {
  if (n >= 3 && memcmp(s, "```", 3) == 0) {
    *marker = "```";
    *markerLen = 3;
  } else if (n >= 3 && memcmp(s, "~~~", 3) == 0) {
    *marker = "~~~";
    *markerLen = 3;
  } else {
    return 0;
  }
  const char *l = s + 3;
  size_t ln = n - 3;
  mdTrim(&l, &ln);
  *lang = l;
  *langLen = ln;
  return 1;
}

static int mdIsHr(const char *s, size_t n) {
  mdTrim(&s, &n);
  if (n < 3) return 0;
  char ch = s[0];
  if (ch != '-' && ch != '*' && ch != '_') return 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] != ch && s[i] != ' ') return 0;
  }
  return 1;
}

/* Item list: 1 bila baris item, ordered/isi diisi. */
static int mdListItem(const char *s, size_t n, int *ordered, const char **text,
                      size_t *textLen) {
  mdLtrim(&s, &n);
  if (n < 2) return 0;
  char first = s[0];
  if ((first == '-' || first == '*' || first == '+') && s[1] == ' ') {
    *ordered = 0;
    *text = s + 2;
    *textLen = n - 2;
    return 1;
  }
  size_t k = 0;
  while (k < n && s[k] >= '0' && s[k] <= '9') k++;
  if (k > 0 && k + 1 < n && s[k] == '.' && s[k + 1] == ' ') {
    *ordered = 1;
    *text = s + k + 2;
    *textLen = n - (k + 2);
    return 1;
  }
  return 0;
}

static int mdIsTableRow(const char *s, size_t n) {
  mdLtrim(&s, &n);
  return n > 0 && s[0] == '|';
}

static int mdIsTableSep(const char *s, size_t n) {
  mdTrim(&s, &n);
  if (n == 0 || s[0] != '|') return 0;
  int hasDash = 0;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (c == '-') hasDash = 1;
    if (c != '|' && c != '-' && c != ':' && c != ' ') return 0;
  }
  return hasDash;
}

static int mdStartsBlock(const char *s, size_t n) {
  const char *t = s;
  size_t tn = n;
  mdLtrim(&t, &tn);

  if (mdHeadingLevel(t, tn) > 0) return 1;

  const char *marker, *lang;
  size_t markerLen, langLen;
  if (mdFenceInfo(t, tn, &marker, &markerLen, &lang, &langLen)) return 1;
  if (mdIsHr(s, n)) return 1;

  int ordered;
  const char *item;
  size_t itemLen;
  if (mdListItem(s, n, &ordered, &item, &itemLen)) return 1;
  return tn > 0 && t[0] == '>';
}

/* Alignment kolom ke-`index` dari baris pemisah. */
static const char *mdTableAlign(const char *sep, size_t sepLen, size_t index) {
  mdTrim(&sep, &sepLen);
  if (sepLen > 0 && sep[0] == '|') {
    sep++;
    sepLen--;
  }
  if (sepLen > 0 && sep[sepLen - 1] == '|') sepLen--;

  size_t col = 0, start = 0;
  for (size_t i = 0; i <= sepLen; i++) {
    if (i < sepLen && sep[i] != '|') continue;
    if (col == index) {
      const char *cell = sep + start;
      size_t cellLen = i - start;
      mdTrim(&cell, &cellLen);
      int left = cellLen > 0 && cell[0] == ':';
      int right = cellLen > 0 && cell[cellLen - 1] == ':';
      if (left && right) return "center";
      if (left) return "left";
      if (right) return "right";
      return "";
    }
    col++;
    start = i + 1;
  }
  return "";
}

/* sel tabel: "| a | **b** |" -> inline tiap sel, plus align dari baris
 * pemisah (":---", ":---:", "---:"). */
static void mdTableCells(MdBuf *out, const char *s, size_t n, const char *sep, size_t sepLen,
                         const char *openTag, const char *closeTag) {
  mdTrim(&s, &n);
  if (n > 0 && s[0] == '|') {
    s++;
    n--;
  }
  if (n > 0 && s[n - 1] == '|') n--;

  size_t start = 0, col = 0;
  for (size_t i = 0; i <= n; i++) {
    if (i < n && s[i] != '|') continue;
    const char *cell = s + start;
    size_t cellLen = i - start;
    mdTrim(&cell, &cellLen);
    const char *align = mdTableAlign(sep, sepLen, col);
    mdPut(out, openTag);
    if (align[0]) {
      mdPut(out, " align=\"");
      mdPut(out, align);
      mdPutC(out, '"');
    }
    mdPutC(out, '>');
    mdInlineTo(out, cell, cellLen);
    mdPut(out, closeTag);
    col++;
    start = i + 1;
  }
}

static void mdRenderTo(MdBuf *out, const char *text, size_t n);

/* Bangun HTML tabel mulai baris `start`; kembalikan index baris setelah tabel. */
static size_t mdRenderTable(MdBuf *out, MdLine *lines, size_t nlines, size_t start) {
  const char *sep = lines[start + 1].s;
  size_t sepLen = lines[start + 1].n;

  mdPut(out, "<table>\n<thead><tr>");
  mdTableCells(out, lines[start].s, lines[start].n, sep, sepLen, "<th", "</th>");
  mdPut(out, "</tr></thead>\n<tbody>\n");

  size_t i = start + 2;
  while (i < nlines && mdIsTableRow(lines[i].s, lines[i].n)) {
    mdPut(out, "<tr>");
    mdTableCells(out, lines[i].s, lines[i].n, sep, sepLen, "<td", "</td>");
    mdPut(out, "</tr>\n");
    i++;
  }
  mdPut(out, "</tbody>\n</table>");
  return i;
}

static void mdRenderTo(MdBuf *out, const char *text, size_t n) {
  /* Normalkan \r\n → \n (hanya bila perlu, seperti versi Rupa). */
  char *normalized = NULL;
  int hasCrlf = 0;
  for (size_t i = 0; i + 1 < n; i++) {
    if (text[i] == '\r' && text[i + 1] == '\n') {
      hasCrlf = 1;
      break;
    }
  }
  if (hasCrlf) {
    normalized = malloc(n + 1);
    if (normalized) {
      size_t j = 0;
      for (size_t i = 0; i < n; i++) {
        if (text[i] == '\r' && i + 1 < n && text[i + 1] == '\n') continue;
        normalized[j++] = text[i];
      }
      text = normalized;
      n = j;
    }
  }

  size_t cap = 16, nlines = 0;
  MdLine *lines = malloc(cap * sizeof(*lines));
  if (!lines) {
    free(normalized);
    return;
  }
  size_t lineStart = 0;
  for (size_t i = 0; i <= n; i++) {
    if (i < n && text[i] != '\n') continue;
    if (nlines == cap) {
      cap *= 2;
      MdLine *grown = realloc(lines, cap * sizeof(*lines));
      if (!grown) break;
      lines = grown;
    }
    lines[nlines].s = text + lineStart;
    lines[nlines].n = i - lineStart;
    nlines++;
    lineStart = i + 1;
  }

  int blocks = 0;
  size_t i = 0;

  while (i < nlines) {
    const char *t = lines[i].s;
    size_t tn = lines[i].n;
    mdTrim(&t, &tn);
    if (tn == 0) {
      i++;
      continue;
    }

    char c = t[0];

    /* fence */
    if (c == '`' || c == '~') {
      const char *marker, *lang;
      size_t markerLen, langLen;
      if (mdFenceInfo(t, tn, &marker, &markerLen, &lang, &langLen)) {
        size_t j = i + 1;
        MdBuf code = {0};
        int first = 1;
        while (j < nlines) {
          const char *cur = lines[j].s;
          size_t curLen = lines[j].n;
          mdLtrim(&cur, &curLen);
          if (curLen >= markerLen && memcmp(cur, marker, markerLen) == 0) break;
          if (!first) mdPut(&code, "\n");
          mdPutN(&code, lines[j].s, lines[j].n);
          first = 0;
          j++;
        }
        if (j < nlines) j++;

        if (blocks++) mdPut(out, "\n");
        if (langLen > 0) {
          mdPut(out, "<pre><code class=\"language-");
          mdEscapeTo(out, lang, langLen);
          mdPut(out, "\">");
        } else {
          mdPut(out, "<pre><code>");
        }
        mdEscapeTo(out, code.p ? code.p : "", code.len);
        mdPut(out, "</code></pre>");
        mdFree(&code);
        i = j;
        continue;
      }
    }

    /* heading */
    if (c == '#') {
      int level = mdHeadingLevel(t, tn);
      if (level > 0) {
        const char *content = t + level + 1;
        size_t contentLen = tn - (size_t)(level + 1);
        mdTrim(&content, &contentLen);
        if (blocks++) mdPut(out, "\n");
        mdPutC(out, '<');
        mdPutC(out, 'h');
        mdPutC(out, (char)('0' + level));
        mdPutC(out, '>');
        mdInlineTo(out, content, contentLen);
        mdPut(out, "</h");
        mdPutC(out, (char)('0' + level));
        mdPutC(out, '>');
        i++;
        continue;
      }
    }

    /* hr */
    if (c == '-' || c == '*' || c == '_') {
      if (mdIsHr(t, tn)) {
        if (blocks++) mdPut(out, "\n");
        mdPut(out, "<hr>");
        i++;
        continue;
      }
    }

    /* blockquote */
    if (c == '>') {
      MdBuf quoted = {0};
      int first = 1;
      while (i < nlines) {
        const char *cur = lines[i].s;
        size_t curLen = lines[i].n;
        mdLtrim(&cur, &curLen);
        if (curLen == 0 || cur[0] != '>') break;
        const char *content = cur + 1;
        size_t contentLen = curLen - 1;
        if (contentLen > 0 && content[0] == ' ') {
          content++;
          contentLen--;
        }
        if (!first) mdPut(&quoted, "\n");
        mdPutN(&quoted, content, contentLen);
        first = 0;
        i++;
      }
      MdBuf inner = {0};
      mdRenderTo(&inner, quoted.p ? quoted.p : "", quoted.len);
      if (blocks++) mdPut(out, "\n");
      mdPut(out, "<blockquote>\n");
      mdPutN(out, inner.p ? inner.p : "", inner.len);
      mdPut(out, "\n</blockquote>");
      mdFree(&inner);
      mdFree(&quoted);
      continue;
    }

    /* tabel */
    if (c == '|' && i + 1 < nlines && mdIsTableSep(lines[i + 1].s, lines[i + 1].n)) {
      if (blocks++) mdPut(out, "\n");
      i = mdRenderTable(out, lines, nlines, i);
      continue;
    }

    /* list */
    {
      int ordered;
      const char *item;
      size_t itemLen;
      if ((c == '-' || c == '*' || c == '+' || (c >= '0' && c <= '9')) &&
          mdListItem(t, tn, &ordered, &item, &itemLen)) {
        size_t cap = 8, count = 0;
        MdLine *items = malloc(cap * sizeof(*items));
        while (items && i < nlines) {
          int curOrdered;
          const char *curItem;
          size_t curLen;
          if (!mdListItem(lines[i].s, lines[i].n, &curOrdered, &curItem, &curLen)) break;
          if (curOrdered != ordered) break;
          if (count == cap) {
            cap *= 2;
            MdLine *grown = realloc(items, cap * sizeof(*items));
            if (!grown) break;
            items = grown;
          }
          items[count].s = curItem;
          items[count].n = curLen;
          count++;
          i++;
        }
        if (blocks++) mdPut(out, "\n");
        mdPut(out, ordered ? "<ol>" : "<ul>");
        for (size_t k = 0; k < count; k++) {
          mdPut(out, "<li>");
          mdInlineTo(out, items[k].s, items[k].n);
          mdPut(out, "</li>");
        }
        mdPut(out, ordered ? "</ol>" : "</ul>");
        free(items);
        continue;
      }
    }

    /* paragraf */
    {
      MdBuf para = {0};
      int first = 1;
      while (i < nlines) {
        const char *cur = lines[i].s;
        size_t curLen = lines[i].n;
        const char *trimmed = cur;
        size_t trimmedLen = curLen;
        mdTrim(&trimmed, &trimmedLen);
        if (trimmedLen == 0) break;
        if (!first && mdStartsBlock(cur, curLen)) break;
        mdLtrim(&cur, &curLen);
        if (!first) mdPut(&para, "\n");
        mdPutN(&para, cur, curLen);
        first = 0;
        i++;
      }
      if (blocks++) mdPut(out, "\n");
      mdPut(out, "<p>");
      mdInlineTo(out, para.p ? para.p : "", para.len);
      mdPut(out, "</p>");
      mdFree(&para);
      continue;
    }
  }

  free(lines);
  free(normalized);
}

/* ----------------------------- modul native ----------------------------- */

static InterpreterResult mdResultFromBuf(MdBuf *b) {
  size_t len = b->len;
  char *result = gcmall(len + 1);
  if (!result) return resultNormal(valueString(""));
  if (len > 0 && b->p) memcpy(result, b->p, len);
  result[len] = '\0';
  return resultNormal(valueString(result));
}

static int mdArgString(int argc, RuntimeValue *argv, const char **out, size_t *len) {
  if (argc < 1) return 0;
  if (argv[0].type != VALUE_STRING || !argv[0].as.string) return 0;
  *out = argv[0].as.string;
  *len = strlen(*out);
  return 1;
}

static InterpreterResult mdRenderNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error) {
  (void)env;
  (void)error;
  const char *s;
  size_t n;
  if (!mdArgString(argc, argv, &s, &n)) return resultNormal(valueString(gcstrdup("")));
  MdBuf out = {0};
  mdRenderTo(&out, s, n);
  InterpreterResult res = mdResultFromBuf(&out);
  mdFree(&out);
  return res;
}

static InterpreterResult mdInlineNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error) {
  (void)env;
  (void)error;
  const char *s;
  size_t n;
  if (!mdArgString(argc, argv, &s, &n)) return resultNormal(valueString(gcstrdup("")));
  MdBuf out = {0};
  mdInlineTo(&out, s, n);
  InterpreterResult res = mdResultFromBuf(&out);
  mdFree(&out);
  return res;
}

static InterpreterResult mdEscapeNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error) {
  (void)env;
  (void)error;
  const char *s;
  size_t n;
  if (!mdArgString(argc, argv, &s, &n)) return resultNormal(valueString(gcstrdup("")));
  MdBuf out = {0};
  mdEscapeTo(&out, s, n);
  InterpreterResult res = mdResultFromBuf(&out);
  mdFree(&out);
  return res;
}

static void mdAddEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                       int paramCount) {
  struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
  if (!entry) return;
  entry->key = gcstrdup(name);
  entry->value = valueNativeFunction(name, fn, paramCount);
  entry->next = *head;
  *head = entry;
}

InterpreterResult stdMarkdownInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  struct RuntimeObjectEntry *entries = NULL;
  mdAddEntry(&entries, "render", mdRenderNative, 1);
  mdAddEntry(&entries, "inline", mdInlineNative, 1);
  mdAddEntry(&entries, "escape", mdEscapeNative, 1);
  return resultNormal(valueObject(entries));
}
