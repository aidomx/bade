#include <bade.h>

/* JSON Parser — extracted from json.c for modularity.
 * This file contains all JSON parsing logic (tokenizer + recursive descent).
 * Stringify and module registration remain in json.c. */

void skipJsonWhitespace(JsonParser *parser) {
  while (isspace((unsigned char)parser->text[parser->position]))
    parser->position++;
}

bool consume(JsonParser *parser, char expected) {
  skipJsonWhitespace(parser);
  if (parser->text[parser->position] != expected)
    return false;
  parser->position++;
  return true;
}

/* Tulis satu code point UTF-8 ke buffer; 0 bila tak bisa diwakili. */
static size_t jsonPutUtf8(char *out, unsigned int cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    return 0;
  if (cp < 0x80) {
    out[0] = (char)cp;
    return 1;
  }
  if (cp < 0x800) {
    out[0] = (char)(0xC0 | (cp >> 6));
    out[1] = (char)(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = (char)(0xF0 | (cp >> 18));
  out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
  out[3] = (char)(0x80 | (cp & 0x3F));
  return 4;
}

static bool jsonHex4(const char *text, unsigned int *out) {
  unsigned int v = 0;
  for (int i = 0; i < 4; i++) {
    char c = text[i];
    v <<= 4;
    if (c >= '0' && c <= '9')
      v |= (unsigned int)(c - '0');
    else if (c >= 'a' && c <= 'f')
      v |= (unsigned int)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      v |= (unsigned int)(c - 'A' + 10);
    else
      return false;
  }
  *out = v;
  return true;
}

RuntimeValue parseJsonString(JsonParser *parser, bool *ok) {
  if (!consume(parser, '"')) {
    *ok = false;
    return valueNull();
  }
  size_t capacity = 32, length = 0;
  char *buffer = calloc(capacity, 1);
  if (!buffer) {
    *ok = false;
    return valueNull();
  }

#define JSON_STRING_ENSURE(n)                                                  \
  do {                                                                         \
    if (length + (n) + 1 > capacity) {                                         \
      size_t next = capacity;                                                  \
      while (length + (n) + 1 > next) next *= 2;                               \
      char *grown = realloc(buffer, next);                                     \
      if (!grown) {                                                            \
        free(buffer);                                                          \
        *ok = false;                                                           \
        return valueNull();                                                    \
      }                                                                        \
      buffer = grown;                                                          \
      capacity = next;                                                         \
    }                                                                          \
  } while (0)

  while (parser->text[parser->position] &&
         parser->text[parser->position] != '"') {
    unsigned char value = (unsigned char)parser->text[parser->position++];

    if (value < 0x20) { /* kontrol mentah tidak legal di JSON */
      free(buffer);
      *ok = false;
      return valueNull();
    }

    if (value != '\\') {
      JSON_STRING_ENSURE(1);
      buffer[length++] = (char)value;
      continue;
    }

    char esc = parser->text[parser->position++];
    switch (esc) {
    case '"': case '\\': case '/':
      JSON_STRING_ENSURE(1);
      buffer[length++] = esc;
      break;
    case 'b':
      JSON_STRING_ENSURE(1);
      buffer[length++] = '\b';
      break;
    case 'f':
      JSON_STRING_ENSURE(1);
      buffer[length++] = '\f';
      break;
    case 'n':
      JSON_STRING_ENSURE(1);
      buffer[length++] = '\n';
      break;
    case 'r':
      JSON_STRING_ENSURE(1);
      buffer[length++] = '\r';
      break;
    case 't':
      JSON_STRING_ENSURE(1);
      buffer[length++] = '\t';
      break;
    case 'u': {
      unsigned int cp = 0;
      if (!jsonHex4(parser->text + parser->position, &cp)) {
        free(buffer);
        *ok = false;
        return valueNull();
      }
      parser->position += 4;
      /* Surrogate pair: \uD83D\uDE00 → satu code point. */
      if (cp >= 0xD800 && cp <= 0xDBFF &&
          parser->text[parser->position] == '\\' &&
          parser->text[parser->position + 1] == 'u') {
        unsigned int lo = 0;
        if (jsonHex4(parser->text + parser->position + 2, &lo) &&
            lo >= 0xDC00 && lo <= 0xDFFF) {
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          parser->position += 6;
        }
      }
      char utf8[4];
      size_t n = jsonPutUtf8(utf8, cp);
      if (n == 0) { /* \u0000 / lone surrogate: tak bisa jadi C string */
        free(buffer);
        *ok = false;
        return valueNull();
      }
      JSON_STRING_ENSURE(n);
      memcpy(buffer + length, utf8, n);
      length += n;
      break;
    }
    default:
      free(buffer);
      *ok = false;
      return valueNull();
    }
  }

  if (!consume(parser, '"')) {
    free(buffer);
    *ok = false;
    return valueNull();
  }
  buffer[length] = '\0';
  RuntimeValue result = valueString(buffer);
  free(buffer);
  return result;
#undef JSON_STRING_ENSURE
}

RuntimeValue parseJsonNumber(JsonParser *parser, bool *ok) {
  char *end;
  errno = 0;
  double value = strtod(parser->text + parser->position, &end);
  if (end == parser->text + parser->position || errno == ERANGE) {
    *ok = false;
    return valueNull();
  }
  parser->position = (size_t)(end - parser->text);
  /* number 64-bit: bilangan bulat JSON masuk long long. */
  if (floor(value) == value && value >= -(double)LLONG_MAX && value <= (double)LLONG_MAX)
    return valueNumber((long long)value);
  return valueDecimal(value);
}

RuntimeValue parseJsonArray(JsonParser *parser, bool *ok) {
  if (!consume(parser, '[')) {
    *ok = false;
    return valueNull();
  }
  int capacity = 8, length = 0;
  RuntimeValue *items = gccalloc(capacity, sizeof(*items));
  skipJsonWhitespace(parser);
  if (parser->text[parser->position] == ']') {
    parser->position++;
    return valueArray(items, 0);
  }
  while (*ok) {
    if (length >= capacity) {
      capacity *= 2;
      items = gcrealloc(items, capacity * sizeof(*items));
    }
    items[length++] = parseJsonValue(parser, ok);
    skipJsonWhitespace(parser);
    if (parser->text[parser->position] == ']') {
      parser->position++;
      break;
    }
    if (!consume(parser, ',')) {
      *ok = false;
      break;
    }
  }
  if (!*ok) {
    return valueNull();
  }
  return valueArray(items, length);
}

RuntimeValue parseJsonObject(JsonParser *parser, bool *ok) {
  if (!consume(parser, '{')) {
    *ok = false;
    return valueNull();
  }
  struct RuntimeObjectEntry *entries = NULL, **tail = &entries;
  skipJsonWhitespace(parser);
  if (parser->text[parser->position] == '}') {
    parser->position++;
    return valueObject(entries);
  }
  while (*ok) {
    RuntimeValue key = parseJsonString(parser, ok);
    if (!*ok || !consume(parser, ':')) {
      *ok = false;
      break;
    }
    RuntimeValue value = parseJsonValue(parser, ok);
    if (!*ok || key.type != VALUE_STRING) {
      *ok = false;
      break;
    }
    struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
    if (!entry) {
      *ok = false;
      break;
    }
    entry->key = gcstrdup(key.as.string ? key.as.string : "");
    entry->value = value;
    *tail = entry;
    tail = &entry->next;
    skipJsonWhitespace(parser);
    if (parser->text[parser->position] == '}') {
      parser->position++;
      break;
    }
    if (!consume(parser, ',')) {
      *ok = false;
      break;
    }
  }
  if (!*ok)
    return valueNull();
  return valueObject(entries);
}

RuntimeValue parseJsonValue(JsonParser *parser, bool *ok) {
  skipJsonWhitespace(parser);
  char first = parser->text[parser->position];
  if (first == '"')
    return parseJsonString(parser, ok);
  if (first == '[')
    return parseJsonArray(parser, ok);
  if (first == '{')
    return parseJsonObject(parser, ok);
  if (!strncmp(parser->text + parser->position, "true", 4)) {
    parser->position += 4;
    return valueBoolean(true);
  }
  if (!strncmp(parser->text + parser->position, "false", 5)) {
    parser->position += 5;
    return valueBoolean(false);
  }
  if (!strncmp(parser->text + parser->position, "null", 4)) {
    parser->position += 4;
    return valueNull();
  }
  if (first == '-' || isdigit((unsigned char)first))
    return parseJsonNumber(parser, ok);
  *ok = false;
  return valueNull();
}
