#include "jsmin.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Minifier token-aware untuk runtime browser (dan aset JS lain yang
 * didaftarkan lewat httpRegisterScriptAsset):
 *  - buang komentar baris dan blok tanpa menyentuh string, regex, atau
 *    template literal,
 *  - rapatkan spasi/operator di dalam baris,
 *  - baris baru hanya dipertahankan bila diperlukan aturan ASI (mis. setelah
 *    return/throw/break/continue/yield, atau batas dua token yang bisa
 *    memulai statement baru). Baris baru jelas aman (setelah ; { , operator,
 *    atau sebelum operator lanjutan . ? ( [ dll.) dihapus.
 * Algoritma ini sejalan dengan minifier bridge di host/src/host.cpp. */

typedef enum {
  TOK_WORD,
  TOK_NUMBER,
  TOK_STRING,
  TOK_REGEX,
  TOK_TEMPLATE,
  TOK_PUNCT
} TokKind;

typedef struct {
  TokKind kind;
  const char *start;
  size_t len;
  bool newline_before;
} Tok;

typedef struct {
  Tok *items;
  size_t len;
  size_t cap;
} TokVec;

static bool tok_is(const Tok *t, const char *lit) {
  size_t len = strlen(lit);
  return t->len == len && memcmp(t->start, lit, len) == 0;
}

static bool is_ident_start(unsigned char c) {
  return isalpha(c) || c == '_' || c == '$' || c >= 0x80;
}

static bool is_ident_part(unsigned char c) {
  return isalnum(c) || c == '_' || c == '$' || c >= 0x80;
}

static size_t scan_quoted(const char *s, size_t n, size_t i, char quote) {
  i++;
  while (i < n) {
    if (s[i] == '\\') {
      i += 2;
      continue;
    }
    if (s[i] == quote) return i + 1;
    i++;
  }
  return n;
}

static size_t scan_template(const char *s, size_t n, size_t i);

static size_t scan_template_expr(const char *s, size_t n, size_t i) {
  int depth = 1;
  while (i < n && depth > 0) {
    char c = s[i];
    if (c == '\\') {
      i += 2;
      continue;
    }
    if (c == '`') {
      i = scan_template(s, n, i);
      continue;
    }
    if (c == '"' || c == '\'') {
      i = scan_quoted(s, n, i, c);
      continue;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '/') {
      i += 2;
      while (i < n && s[i] != '\n' && s[i] != '\r') i++;
      continue;
    }
    if (c == '/' && i + 1 < n && s[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
      if (i + 1 < n)
        i += 2;
      else
        i = n;
      continue;
    }
    if (c == '{')
      depth++;
    else if (c == '}')
      depth--;
    i++;
  }
  return i;
}

static size_t scan_template(const char *s, size_t n, size_t i) {
  i++;
  while (i < n) {
    char c = s[i];
    if (c == '\\') {
      i += 2;
      continue;
    }
    if (c == '`') return i + 1;
    if (c == '$' && i + 1 < n && s[i + 1] == '{') {
      i = scan_template_expr(s, n, i + 2);
      continue;
    }
    i++;
  }
  return n;
}

static size_t scan_regex(const char *s, size_t n, size_t i) {
  bool in_class = false;
  i++;
  while (i < n) {
    char c = s[i];
    if (c == '\\') {
      i += 2;
      continue;
    }
    if (c == '[')
      in_class = true;
    else if (c == ']')
      in_class = false;
    else if (c == '/' && !in_class) {
      i++;
      while (i < n && isalpha((unsigned char)s[i])) i++;
      return i;
    } else if (c == '\n' || c == '\r') {
      break;
    }
    i++;
  }
  return i > n ? n : i;
}

static const char *const kPuncts[] = {
    ">>>=", "===",  "!==", "**=", "<<=", ">>=", ">>>", "&&=", "||=",
    "?" "?" "=", "...", "=>", "==", "!=", "<=", ">=", "++", "--",
    "&&",   "||",   "?" "?", "+=", "-=", "*=", "/=", "%=", "&=",
    "|=",   "^=",   "**", "<<", ">>", "?.",
};

static size_t match_punct(const char *s, size_t n, size_t i) {
  for (size_t k = 0; k < sizeof(kPuncts) / sizeof(kPuncts[0]); k++) {
    size_t len = strlen(kPuncts[k]);
    if (i + len <= n && memcmp(s + i, kPuncts[k], len) == 0) return len;
  }
  return 1;
}

static bool is_regex_keyword(const char *s, size_t len) {
  static const char *const kws[] = {
      "return", "throw", "case", "delete", "void", "typeof", "new",
      "in",     "of",    "instanceof", "yield", "await", "else", "do",
  };
  for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
    if (strlen(kws[i]) == len && memcmp(s, kws[i], len) == 0) return true;
  }
  return false;
}

static bool tok_push(TokVec *v, Tok t) {
  if (v->len == v->cap) {
    size_t cap = v->cap ? v->cap * 2 : 256;
    if (cap < v->cap || cap > SIZE_MAX / sizeof(Tok)) return false;
    Tok *items = (Tok *)realloc(v->items, cap * sizeof(Tok));
    if (!items) return false;
    v->items = items;
    v->cap = cap;
  }
  v->items[v->len++] = t;
  return true;
}

static bool tokenize_js(const char *src, size_t n, TokVec *out) {
  size_t i = 0;
  bool newline = false;
  bool regex_allowed = true;
  while (i < n) {
    unsigned char c = (unsigned char)src[i];
    if (c == '\n' || c == '\r') {
      newline = true;
      if (c == '\r' && i + 1 < n && src[i + 1] == '\n') i++;
      i++;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
      i++;
      continue;
    }
    if (c == 0xE2 && i + 2 < n && (unsigned char)src[i + 1] == 0x80 &&
        ((unsigned char)src[i + 2] == 0xA8 ||
         (unsigned char)src[i + 2] == 0xA9)) {
      newline = true;
      i += 3;
      continue;
    }
    if (c == '/' && i + 1 < n && src[i + 1] == '/') {
      i += 2;
      while (i < n && src[i] != '\n' && src[i] != '\r') i++;
      continue;
    }
    if (c == '/' && i + 1 < n && src[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) {
        if (src[i] == '\n' || src[i] == '\r') newline = true;
        i++;
      }
      if (i + 1 < n)
        i += 2;
      else
        i = n;
      continue;
    }

    Tok t;
    t.newline_before = newline;
    size_t start = i;
    if (is_ident_start(c)) {
      i++;
      while (i < n && is_ident_part((unsigned char)src[i])) i++;
      t.kind = TOK_WORD;
    } else if (isdigit(c) ||
               (c == '.' && i + 1 < n &&
                isdigit((unsigned char)src[i + 1]))) {
      t.kind = TOK_NUMBER;
      if (c == '0' && i + 1 < n &&
          (src[i + 1] == 'x' || src[i + 1] == 'X' ||
           src[i + 1] == 'b' || src[i + 1] == 'B' ||
           src[i + 1] == 'o' || src[i + 1] == 'O')) {
        i += 2;
        while (i < n && (isxdigit((unsigned char)src[i]) || src[i] == '_'))
          i++;
      } else {
        while (i < n && (isdigit((unsigned char)src[i]) || src[i] == '_'))
          i++;
        if (i < n && src[i] == '.') {
          i++;
          while (i < n &&
                 (isdigit((unsigned char)src[i]) || src[i] == '_'))
            i++;
        }
        if (i < n && (src[i] == 'e' || src[i] == 'E')) {
          i++;
          if (i < n && (src[i] == '+' || src[i] == '-')) i++;
          while (i < n &&
                 (isdigit((unsigned char)src[i]) || src[i] == '_'))
            i++;
        }
      }
      if (i < n && src[i] == 'n') i++;
    } else if (c == '"' || c == '\'') {
      i = scan_quoted(src, n, i, (char)c);
      t.kind = TOK_STRING;
    } else if (c == '`') {
      i = scan_template(src, n, i);
      t.kind = TOK_TEMPLATE;
    } else if (c == '/' && regex_allowed) {
      i = scan_regex(src, n, i);
      t.kind = TOK_REGEX;
    } else {
      i += match_punct(src, n, i);
      t.kind = TOK_PUNCT;
    }
    t.start = src + start;
    t.len = i - start;

    if (t.kind == TOK_PUNCT) {
      regex_allowed = !(tok_is(&t, ")") || tok_is(&t, "]") ||
                       tok_is(&t, "++") || tok_is(&t, "--"));
    } else if (t.kind == TOK_WORD) {
      regex_allowed = is_regex_keyword(t.start, t.len);
    } else {
      regex_allowed = false;
    }
    if (!tok_push(out, t)) return false;
    newline = false;
  }
  return true;
}

static bool is_restricted_keyword(const Tok *t) {
  return tok_is(t, "return") || tok_is(t, "throw") || tok_is(t, "break") ||
         tok_is(t, "continue") || tok_is(t, "yield") || tok_is(t, "await") ||
         tok_is(t, "async");
}

static bool can_end_statement(const Tok *t) {
  if (t->kind == TOK_PUNCT) {
    return tok_is(t, ")") || tok_is(t, "]") || tok_is(t, "}") ||
           tok_is(t, "++") || tok_is(t, "--");
  }
  return true;
}

static bool is_continuation_punct(const Tok *t) {
  if (t->kind != TOK_PUNCT) return false;
  static const char *const cont[] = {
      ".",    "?.",  "(",    "[",    "?",    ":",    ",",    ";",
      ")",    "+",   "-",    "*",    "/",    "%",    "**",   "==",
      "!=",   "===", "!==",  "<",    ">",    "<=",   ">=",   "&&",
      "||",   "?" "?", "&",  "|",    "^",    "<<",   ">>",   ">>>",
      "=",    "+=",  "-=",   "*=",   "/=",   "%=",   "**=",  "<<=",
      ">>=",  ">>>=", "&=",  "|=",   "^=",   "&&=",  "||=",  "?" "?" "=",
      "=>",
  };
  for (size_t i = 0; i < sizeof(cont) / sizeof(cont[0]); i++) {
    if (tok_is(t, cont[i])) return true;
  }
  return false;
}

static bool needs_space(const Tok *prev, const Tok *cur) {
  if (!prev->len || !cur->len) return false;
  bool prev_wordish = prev->kind == TOK_WORD || prev->kind == TOK_NUMBER;
  bool cur_wordish = cur->kind == TOK_WORD || cur->kind == TOK_NUMBER;
  if (prev_wordish && cur_wordish) return true;
  if (prev->kind == TOK_NUMBER && cur->start[0] == '.') return true;
  if (prev->kind == TOK_REGEX && cur->kind == TOK_WORD) return true;
  char a = prev->start[prev->len - 1];
  char b = cur->start[0];
  static const char *const pairs[] = {
      "++", "--", "+=", "-=", "*=", "/=", "%=", "**", "==", "!=",
      "<=", ">=", "&&", "||", "?" "?", "=>", "?.", "<<", ">>", "&=",
      "|=", "^=", "//", "/*",
  };
  for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
    if (a == pairs[i][0] && b == pairs[i][1]) return true;
  }
  return false;
}

static bool buf_reserve(char **buf, size_t *cap, size_t need) {
  if (need <= *cap) return true;
  size_t ncap = *cap ? *cap : 64;
  while (ncap < need) {
    if (ncap > SIZE_MAX / 2) {
      ncap = need;
      break;
    }
    ncap *= 2;
  }
  char *p = (char *)realloc(*buf, ncap);
  if (!p) return false;
  *buf = p;
  *cap = ncap;
  return true;
}

static bool buf_append(char **buf, size_t *len, size_t *cap, const char *s,
                       size_t n) {
  if (!buf_reserve(buf, cap, *len + n + 1)) return false;
  memcpy(*buf + *len, s, n);
  *len += n;
  return true;
}

static bool buf_append_char(char **buf, size_t *len, size_t *cap, char c) {
  if (!buf_reserve(buf, cap, *len + 2)) return false;
  (*buf)[(*len)++] = c;
  return true;
}

char *jsMinify(const char *source) {
  if (!source) return NULL;
  size_t n = strlen(source);
  TokVec toks = {0};
  if (!tokenize_js(source, n, &toks)) {
    free(toks.items);
    return NULL;
  }

  char *out = NULL;
  size_t len = 0, cap = 0;
  const Tok *prev = NULL;
  bool ok = true;
  for (size_t i = 0; i < toks.len && ok; i++) {
    const Tok *t = &toks.items[i];
    bool emit_newline = false;
    if (prev && t->newline_before) {
      bool restricted =
          prev->kind == TOK_WORD && is_restricted_keyword(prev);
      if (restricted)
        emit_newline = true;
      else if (can_end_statement(prev) && !is_continuation_punct(t))
        emit_newline = true;
    }
    if (emit_newline)
      ok = buf_append_char(&out, &len, &cap, '\n');
    else if (prev && needs_space(prev, t))
      ok = buf_append_char(&out, &len, &cap, ' ');
    if (ok) ok = buf_append(&out, &len, &cap, t->start, t->len);
    prev = t;
  }
  if (ok && len > 0 && out[len - 1] != '\n')
    ok = buf_append_char(&out, &len, &cap, '\n');
  if (!ok) {
    free(out);
    free(toks.items);
    return NULL;
  }
  if (!buf_reserve(&out, &cap, len + 1)) {
    free(out);
    free(toks.items);
    return NULL;
  }
  out[len] = '\0';
  free(toks.items);
  return out;
}
