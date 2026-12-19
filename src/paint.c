#include <bade.h>

#include "graphic.h"

/* ==========================================================================
 * paint — modul raster 2D native. Implementasi gambar ada di library C++
 * `multimedia` (multimedia/src/graphic/graphic.cpp), dibungkus C ABI lewat graphic.h.
 *
 *   import paint from rupa
 *   img = paint.image(320, 240)
 *   paint.fill(img, "#ffffff")
 *   paint.rect(img, 10, 10, 100, 60, "#e11d48")
 *   paint.savePng(img, "out.png")
 *
 * Handle gambar = object bertag "__paint" (pointer sebagai number), pola
 * sama dengan handle fs ("__file"). Field width/height ikut di object.
 * ========================================================================== */

static InterpreterResult paintError(Error *error, const char *code, const char *msg) {
  if (error)
    addError(error, (ErrorInfo){.code = (char *)code,
                                .message = (char *)msg,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INTERNAL});
  return resultFlow(FLOW_ERROR, valueNull());
}

static bool paintArgNumber(RuntimeValue v, long long *out) {
  if (v.type == VALUE_NUMBER) {
    *out = v.as.number;
    return true;
  }
  if (v.type == VALUE_DECIMAL) {
    *out = (long long)v.as.decimal;
    return true;
  }
  return false;
}

static bool paintArgString(RuntimeValue v, const char **out) {
  if (v.type != VALUE_STRING || !v.as.string) return false;
  *out = v.as.string;
  return true;
}

/* Warna: "#rgb", "#rrggbb", atau "#rrggbbaa" → 0xRRGGBBAA. */
static bool paintParseColor(const char *s, uint32_t *out) {
  if (!s || s[0] != '#') return false;
  size_t n = strlen(s + 1);
  unsigned int r, g, b, a = 255;
  if (n == 3) {
    char buf[3] = {s[1], s[1], 0};
    if (sscanf(buf, "%x", &r) != 1) return false;
    buf[0] = s[2];
    buf[1] = s[2];
    if (sscanf(buf, "%x", &g) != 1) return false;
    buf[0] = s[3];
    buf[1] = s[3];
    if (sscanf(buf, "%x", &b) != 1) return false;
  } else if (n == 6 || n == 8) {
    unsigned int v = 0;
    for (size_t i = 0; i < n; i++) {
      char c = s[1 + i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
        return false;
      v = (v << 4) | (unsigned int)(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
    }
    if (n == 6) {
      r = (v >> 16) & 0xFF;
      g = (v >> 8) & 0xFF;
      b = v & 0xFF;
    } else {
      r = (v >> 24) & 0xFF;
      g = (v >> 16) & 0xFF;
      b = (v >> 8) & 0xFF;
      a = v & 0xFF;
    }
  } else {
    return false;
  }
  *out = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
  return true;
}

static bool paintHandleOf(RuntimeValue value, GraphicImage **out) {
  if (value.type != VALUE_OBJECT) return false;
  RuntimeValue handle;
  if (!valueObjectGet(value, "__paint", &handle)) return false;
  if (handle.type != VALUE_NUMBER || handle.as.number == 0) return false;
  *out = (GraphicImage *)(intptr_t)handle.as.number;
  return true;
}

static InterpreterResult paintImage(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  long long w = 0, h = 0;
  if (argc < 2 || !paintArgNumber(argv[0], &w) || !paintArgNumber(argv[1], &h))
    return paintError(error, "TypeError", "paint.image() expects (width, height)");
  if (w <= 0 || h <= 0) return paintError(error, "RangeError", "paint.image() size must be > 0");
  if (w > 100000 || h > 100000) return paintError(error, "RangeError", "paint.image() size too large");
  GraphicImage *img = graphic_image_new((int)w, (int)h);
  if (!img) return paintError(error, "PaintError", "cannot allocate image");
  RuntimeValue handle = valueObject(NULL);
  valueObjectSet(&handle, "__paint", valueNumber((long long)(intptr_t)img));
  valueObjectSet(&handle, "width", valueNumber((long long)graphic_width(img)));
  valueObjectSet(&handle, "height", valueNumber((long long)graphic_height(img)));
  return resultNormal(handle);
}

static InterpreterResult paintFill(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  if (argc < 2 || !paintHandleOf(argv[0], &img) || !paintArgString(argv[1], &color) ||
      !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.fill() expects (image, color)");
  graphic_fill(img, rgba);
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintPixel(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  long long x = 0, y = 0;
  if (argc < 4 || !paintHandleOf(argv[0], &img) || !paintArgNumber(argv[1], &x) ||
      !paintArgNumber(argv[2], &y) || !paintArgString(argv[3], &color) ||
      !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.pixel() expects (image, x, y, color)");
  graphic_pixel(img, (int)x, (int)y, rgba);
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintLine(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  long long x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  if (argc < 6 || !paintHandleOf(argv[0], &img) || !paintArgNumber(argv[1], &x0) ||
      !paintArgNumber(argv[2], &y0) || !paintArgNumber(argv[3], &x1) ||
      !paintArgNumber(argv[4], &y1) || !paintArgString(argv[5], &color) ||
      !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.line() expects (image, x0, y0, x1, y1, color)");
  graphic_line(img, (int)x0, (int)y0, (int)x1, (int)y1, rgba);
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintRect(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  long long x = 0, y = 0, w = 0, h = 0;
  if (argc < 6 || !paintHandleOf(argv[0], &img) || !paintArgNumber(argv[1], &x) ||
      !paintArgNumber(argv[2], &y) || !paintArgNumber(argv[3], &w) ||
      !paintArgNumber(argv[4], &h) || !paintArgString(argv[5], &color) ||
      !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.rect() expects (image, x, y, width, height, color)");
  graphic_rect(img, (int)x, (int)y, (int)w, (int)h, rgba, 1);
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintFrame(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  long long x = 0, y = 0, w = 0, h = 0;
  if (argc < 6 || !paintHandleOf(argv[0], &img) || !paintArgNumber(argv[1], &x) ||
      !paintArgNumber(argv[2], &y) || !paintArgNumber(argv[3], &w) ||
      !paintArgNumber(argv[4], &h) || !paintArgString(argv[5], &color) ||
      !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.frame() expects (image, x, y, width, height, color)");
  graphic_rect(img, (int)x, (int)y, (int)w, (int)h, rgba, 0);
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintCircle(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  long long cx = 0, cy = 0, r = 0;
  if (argc < 5 || !paintHandleOf(argv[0], &img) || !paintArgNumber(argv[1], &cx) ||
      !paintArgNumber(argv[2], &cy) || !paintArgNumber(argv[3], &r) ||
      !paintArgString(argv[4], &color) || !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.circle() expects (image, cx, cy, radius, color)");
  if (r < 0) return paintError(error, "RangeError", "paint.circle() radius must be >= 0");
  graphic_circle(img, (int)cx, (int)cy, (int)r, rgba, 1);
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintRing(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *color = NULL;
  uint32_t rgba = 0;
  long long cx = 0, cy = 0, r = 0;
  if (argc < 5 || !paintHandleOf(argv[0], &img) || !paintArgNumber(argv[1], &cx) ||
      !paintArgNumber(argv[2], &cy) || !paintArgNumber(argv[3], &r) ||
      !paintArgString(argv[4], &color) || !paintParseColor(color, &rgba))
    return paintError(error, "TypeError", "paint.ring() expects (image, cx, cy, radius, color)");
  if (r < 0) return paintError(error, "RangeError", "paint.ring() radius must be >= 0");
  graphic_circle(img, (int)cx, (int)cy, (int)r, rgba, 0);
  return resultNormal(valueBoolean(true));
}

static bool paintEndsWith(const char *s, const char *suffix) {
  size_t ls = strlen(s), lf = strlen(suffix);
  if (ls < lf) return false;
  for (size_t i = 0; i < lf; i++) {
    char a = s[ls - lf + i];
    if (a >= 'A' && a <= 'Z') a = (char)(a | 32);
    if (a != suffix[i]) return false;
  }
  return true;
}

static InterpreterResult paintSavePng(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *path = NULL;
  if (argc < 2 || !paintHandleOf(argv[0], &img) || !paintArgString(argv[1], &path))
    return paintError(error, "TypeError", "paint.savePng() expects (image, path)");
  if (!graphic_save_png(img, path))
    return paintError(error, "IOError", "paint.savePng() cannot write file");
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintSaveBmp(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *path = NULL;
  if (argc < 2 || !paintHandleOf(argv[0], &img) || !paintArgString(argv[1], &path))
    return paintError(error, "TypeError", "paint.saveBmp() expects (image, path)");
  if (!graphic_save_bmp(img, path))
    return paintError(error, "IOError", "paint.saveBmp() cannot write file");
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintSave(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  const char *path = NULL;
  if (argc < 2 || !paintHandleOf(argv[0], &img) || !paintArgString(argv[1], &path))
    return paintError(error, "TypeError", "paint.save() expects (image, path)");
  int ok = paintEndsWith(path, ".bmp") ? graphic_save_bmp(img, path) : graphic_save_png(img, path);
  if (!ok) return paintError(error, "IOError", "paint.save() cannot write file");
  return resultNormal(valueBoolean(true));
}

static InterpreterResult paintFree(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  GraphicImage *img = NULL;
  if (argc < 1 || !paintHandleOf(argv[0], &img))
    return paintError(error, "TypeError", "paint.free() expects (image)");
  graphic_image_free(img);
  valueObjectSet(&argv[0], "__paint", valueNumber(0));
  return resultNormal(valueBoolean(true));
}

static void paintAddEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                          int paramCount) {
  struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
  if (!entry) return;
  entry->key = gcstrdup(name);
  entry->value = valueNativeFunction(name, fn, paramCount);
  entry->next = *head;
  *head = entry;
}

InterpreterResult stdPaintInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  struct RuntimeObjectEntry *entries = NULL;
  paintAddEntry(&entries, "image", paintImage, 2);
  paintAddEntry(&entries, "fill", paintFill, 2);
  paintAddEntry(&entries, "pixel", paintPixel, 4);
  paintAddEntry(&entries, "line", paintLine, 6);
  paintAddEntry(&entries, "rect", paintRect, 6);
  paintAddEntry(&entries, "frame", paintFrame, 6);
  paintAddEntry(&entries, "circle", paintCircle, 5);
  paintAddEntry(&entries, "ring", paintRing, 5);
  paintAddEntry(&entries, "savePng", paintSavePng, 2);
  paintAddEntry(&entries, "saveBmp", paintSaveBmp, 2);
  paintAddEntry(&entries, "save", paintSave, 2);
  paintAddEntry(&entries, "free", paintFree, 1);
  return resultNormal(valueObject(entries));
}
