#include <bade.h>
#include "jsmin.h"

#include <dirent.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* HTTP Server — thread-safe design.
 * Server thread: accept, recv, enqueue request, wait for response, send, close.
 * Main thread: dequeue request, call handler (interpretNode), set response.
 *
 * This avoids calling interpretNode from the server thread, which is not
 * thread-safe due to shared global state (event loop, symbol table, etc.). */

/* Server state (declared in rupa_modules.h, defined here) */
ServerEntry serverTable[MAX_SERVERS];
int serverCount = 0;
pthread_mutex_t serverMutex = PTHREAD_MUTEX_INITIALIZER;

/* ==================== STATUS_CODES (sejajar http.STATUS_CODES Node) ===== */

typedef struct {
  int code;
  const char *text;
} HttpStatusEntry;

static const HttpStatusEntry httpStatusTable[] = {
    {100, "Continue"},
    {101, "Switching Protocols"},
    {102, "Processing"},
    {103, "Early Hints"},
    {200, "OK"},
    {201, "Created"},
    {202, "Accepted"},
    {203, "Non-Authoritative Information"},
    {204, "No Content"},
    {205, "Reset Content"},
    {206, "Partial Content"},
    {207, "Multi-Status"},
    {208, "Already Reported"},
    {226, "IM Used"},
    {300, "Multiple Choices"},
    {301, "Moved Permanently"},
    {302, "Found"},
    {303, "See Other"},
    {304, "Not Modified"},
    {305, "Use Proxy"},
    {307, "Temporary Redirect"},
    {308, "Permanent Redirect"},
    {400, "Bad Request"},
    {401, "Unauthorized"},
    {402, "Payment Required"},
    {403, "Forbidden"},
    {404, "Not Found"},
    {405, "Method Not Allowed"},
    {406, "Not Acceptable"},
    {407, "Proxy Authentication Required"},
    {408, "Request Timeout"},
    {409, "Conflict"},
    {410, "Gone"},
    {411, "Length Required"},
    {412, "Precondition Failed"},
    {413, "Payload Too Large"},
    {414, "URI Too Long"},
    {415, "Unsupported Media Type"},
    {416, "Range Not Satisfiable"},
    {417, "Expectation Failed"},
    {418, "I'm a Teapot"},
    {421, "Misdirected Request"},
    {422, "Unprocessable Entity"},
    {423, "Locked"},
    {424, "Failed Dependency"},
    {425, "Too Early"},
    {426, "Upgrade Required"},
    {428, "Precondition Required"},
    {429, "Too Many Requests"},
    {431, "Request Header Fields Too Large"},
    {451, "Unavailable For Legal Reasons"},
    {500, "Internal Server Error"},
    {501, "Not Implemented"},
    {502, "Bad Gateway"},
    {503, "Service Unavailable"},
    {504, "Gateway Timeout"},
    {505, "HTTP Version Not Supported"},
    {506, "Variant Also Negotiates"},
    {507, "Insufficient Storage"},
    {508, "Loop Detected"},
    {509, "Bandwidth Limit Exceeded"},
    {510, "Not Extended"},
    {511, "Network Authentication Required"},
};

static const char *httpStatusText(int code) {
  for (size_t i = 0; i < sizeof(httpStatusTable) / sizeof(httpStatusTable[0]); i++)
    if (httpStatusTable[i].code == code) return httpStatusTable[i].text;
  return "Unknown";
}

/* http.STATUS_CODES — object code (string) → teks. */
RuntimeValue httpStatusCodesValue(void) {
  RuntimeValue codes = valueObject(NULL);
  for (size_t i = 0; i < sizeof(httpStatusTable) / sizeof(httpStatusTable[0]); i++) {
    char key[8];
    snprintf(key, sizeof(key), "%d", httpStatusTable[i].code);
    valueObjectSet(&codes, key, valueString(httpStatusTable[i].text));
  }
  return codes;
}

/* http.METHODS — metode yang dikenali router (subset Node METHOD yang
 * bisa dipetakan ke route table; sisanya tidak dipakai Rupa). */
static const char *const httpMethodNames[] = {
    "GET", "HEAD", "POST", "PUT", "DELETE", "PATCH", "OPTIONS", "TRACE", "CONNECT",
};

RuntimeValue httpMethodsValue(void) {
  size_t n = sizeof(httpMethodNames) / sizeof(httpMethodNames[0]);
  RuntimeValue *items = gccalloc(n, sizeof(RuntimeValue));
  for (size_t i = 0; i < n; i++) items[i] = valueString(httpMethodNames[i]);
  return valueArray(items, (int)n);
}

/* ==================== HTTP Request/Response types ==================== */

typedef struct {
  char method[16];
  char path[256];
  char headers[MAX_REQUEST_SIZE];
  char body[MAX_REQUEST_SIZE];
  int body_len;
} HttpRequest;

typedef struct {
  int status;
  char status_text[64];
  char *headers_buf;
  int headers_len;
  char *body;
  int body_len;
  size_t body_cap; /* kapasitas body (byte); tumbuh untuk respons besar */
} HttpResponse;

/* Body respons tidak dibatasi MAX_RESPONSE_SIZE: halaman dokumentasi
 * (markdown + layout) bisa jauh di atas 64 KiB. Buffer awal tetap
 * MAX_RESPONSE_SIZE, lalu tumbuh dua kali lipat saat diperlukan. */
static bool httpBodyReserve(HttpResponse *res, size_t need) {
  if (!res) return false;
  if (need <= res->body_cap) return true;

  size_t cap = res->body_cap ? res->body_cap : (size_t)MAX_RESPONSE_SIZE;
  while (cap < need) {
    if (cap > (size_t)INT_MAX / 2) {
      cap = need;
      break;
    }
    cap *= 2;
  }

  char *grown = realloc(res->body, cap);
  if (!grown) return false;
  res->body = grown;
  res->body_cap = cap;
  return true;
}

/* Salin body utuh; menggantikan body sebelumnya. */
static bool httpBodyAssign(HttpResponse *res, const char *data, size_t len) {
  if (!res || len > (size_t)INT_MAX - 1) return false;
  if (!httpBodyReserve(res, len + 1)) return false;
  if (data && len > 0) memcpy(res->body, data, len);
  res->body[len] = '\0';
  res->body_len = (int)len;
  return true;
}

/* ==================== Request Queue ==================== */
#define MAX_PENDING 64

typedef struct {
  int client_fd;   /* Client socket fd */
  int server_id;   /* Which server owns this request */
  char *request;   /* Raw HTTP request data */
  int request_len; /* Length of request data */

  /* Response filled by handler (main thread) */
  HttpResponse response;
  bool response_ready; /* Main thread has filled the response */
  bool in_use;         /* Slot is occupied */

  pthread_mutex_t mutex;
  pthread_cond_t response_cond; /* Server thread waits on this */
} PendingRequest;

static PendingRequest pendingQueue[MAX_PENDING];
static pthread_mutex_t queueMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t requestReadyCond = PTHREAD_COND_INITIALIZER;
static int pendingCount = 0;

/* The handler executes on the server thread. Keep the response context
 * thread-local so concurrent HTTP requests never modify each other's
 * response headers/body. */
static _Thread_local PendingRequest *currentPendingRequest = NULL;

/* Enqueue a request from the server thread */
static PendingRequest *enqueueRequest(int client_fd, int server_id, const char *data, int len) {
  pthread_mutex_lock(&queueMutex);
  for (int i = 0; i < MAX_PENDING; i++) {
    if (!pendingQueue[i].in_use) {
      PendingRequest *pr = &pendingQueue[i];
      memset(&pr->response, 0, sizeof(HttpResponse));
      pr->request = gcmall(MAX_REQUEST_SIZE);
      pr->response.headers_buf = gcmall(MAX_RESPONSE_SIZE);
      pr->response.body = malloc(MAX_RESPONSE_SIZE);

      if (!pr->request || !pr->response.headers_buf || !pr->response.body) {
        gcfree(pr->request);
        gcfree(pr->response.headers_buf);
        free(pr->response.body);
      }

      pr->in_use = true;
      pr->client_fd = client_fd;
      pr->server_id = server_id;
      pr->response_ready = false;
      pr->request_len = len < MAX_REQUEST_SIZE ? len : MAX_REQUEST_SIZE - 1;
      memcpy(pr->request, data, pr->request_len);
      pr->request[pr->request_len] = '\0';
      pr->response.status = 200;
      strcpy(pr->response.status_text, "OK");
      pr->response.body_cap = MAX_RESPONSE_SIZE;
      /* body kosong harus NUL di awal: res.json()/res.send() menulis body
       * langsung, sedangkan object `res` menyimpan snapshot valueString(
       * body) saat dibuat — snapshot berisi sampah akan menimpa body itu. */
      pr->response.body[0] = '\0';
      pr->response.body_len = 0;
      strcpy(pr->response.headers_buf, "Content-Type: text/plain\r\n");
      pr->response.headers_len = (int)strlen(pr->response.headers_buf);
      pendingCount++;
      pthread_cond_signal(&requestReadyCond);
      pthread_mutex_unlock(&queueMutex);
      return pr;
    }
  }
  pthread_mutex_unlock(&queueMutex);
  return NULL;
}

static void parseRequest(const char *raw, HttpRequest *req) {
  memset(req, 0, sizeof(HttpRequest));

  const char *p = raw;
  int i = 0;
  while (*p && *p != ' ' && i < 15)
    req->method[i++] = *p++;
  req->method[i] = '\0';

  if (*p == ' ') p++;

  i = 0;
  while (*p && *p != ' ' && *p != '\r' && i < 255)
    req->path[i++] = *p++;
  req->path[i] = '\0';

  const char *header_start = strstr(raw, "\r\n");
  const char *body_start = strstr(raw, "\r\n\r\n");

  if (header_start) {
    header_start += 2;
    if (body_start) {
      int header_len = (int)(body_start - header_start);
      if (header_len >= MAX_REQUEST_SIZE) header_len = MAX_REQUEST_SIZE - 1;
      memcpy(req->headers, header_start, header_len);
      req->headers[header_len] = '\0';
      body_start += 4;
      req->body_len = (int)strlen(body_start);
      if (req->body_len >= MAX_REQUEST_SIZE) req->body_len = MAX_REQUEST_SIZE - 1;
      memcpy(req->body, body_start, req->body_len);
      req->body[req->body_len] = '\0';
    }
  }
}

/* Validasi header (didefinisikan di bawah, dipakai res.setHeader). */
static bool headerNameValid(const char *name);
static bool headerValueValid(const char *value);

/* ==================== res.setHeader(key, value) ==================== */
static InterpreterResult resSetHeader(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc < 2 || argv[0].type != VALUE_STRING || argv[1].type != VALUE_STRING)
    return resultFlow(FLOW_ERROR, valueString("res.setHeader() expects two strings"));
  if (!headerNameValid(argv[0].as.string))
    return resultFlow(FLOW_ERROR, valueString("res.setHeader(): nama header tidak valid"));
  if (!headerValueValid(argv[1].as.string))
    return resultFlow(
        FLOW_ERROR, valueString("res.setHeader(): nilai header tidak boleh berisi CR/LF"));

  PendingRequest *pr = currentPendingRequest;
  if (!pr) return resultFlow(FLOW_ERROR, valueString("No active response"));

  HttpResponse *res = &pr->response;
  const char *name = argv[0].as.string;
  const char *value = argv[1].as.string;

  /* Header dengan nama sama diganti, bukan diduplikasi. Ini penting
   * karena default Content-Type dipasang sebelum handler berjalan;
   * handler yang menimpanya (mis. CSS) harus menghasilkan satu header. */
  char line[512];
  int lineLen = snprintf(line, sizeof(line), "%s: %s\r\n", name, value);
  if (lineLen < 0 || lineLen >= (int)sizeof(line))
    return resultFlow(FLOW_ERROR, valueString("Response headers too large"));

  int found = -1, foundEnd = -1;
  int pos = 0;
  size_t nameLen = strlen(name);
  while (pos < res->headers_len) {
    int eol = pos;
    while (eol < res->headers_len && res->headers_buf[eol] != '\n') eol++;
    int lineEnd = eol < res->headers_len ? eol + 1 : eol;
    int contentEnd = eol;
    if (contentEnd > pos && res->headers_buf[contentEnd - 1] == '\r') contentEnd--;
    int colon = pos;
    while (colon < contentEnd && res->headers_buf[colon] != ':') colon++;
    if (colon < contentEnd && (size_t)(colon - pos) == nameLen &&
        !strncasecmp(res->headers_buf + pos, name, nameLen)) {
      found = pos;
      foundEnd = lineEnd;
      break;
    }
    pos = lineEnd;
  }

  if (found >= 0) {
    int oldLen = foundEnd - found;
    int delta = lineLen - oldLen;
    if (res->headers_len + delta >= MAX_RESPONSE_SIZE)
      return resultFlow(FLOW_ERROR, valueString("Response headers too large"));
    memmove(res->headers_buf + found + lineLen, res->headers_buf + foundEnd,
            (size_t)(res->headers_len - foundEnd));
    memcpy(res->headers_buf + found, line, (size_t)lineLen);
    res->headers_len += delta;
    res->headers_buf[res->headers_len] = '\0';
    return resultNormal(valueNull());
  }

  int written = snprintf(res->headers_buf + res->headers_len, MAX_RESPONSE_SIZE - res->headers_len,
                         "%s: %s\r\n", name, value);
  if (written < 0 || written >= (int)(MAX_RESPONSE_SIZE - res->headers_len))
    return resultFlow(FLOW_ERROR, valueString("Response headers too large"));
  res->headers_len += written;
  return resultNormal(valueNull());
}

/* ==================== res.json(obj) ==================== */
static InterpreterResult resJson(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc < 1) return resultFlow(FLOW_ERROR, valueString("res.json() expects a value"));

  PendingRequest *pr = currentPendingRequest;
  if (!pr) return resultFlow(FLOW_ERROR, valueString("No active response"));

  HttpResponse *res = &pr->response;
  res->headers_len =
      snprintf(res->headers_buf, MAX_RESPONSE_SIZE, "Content-Type: application/json\r\n");

  if (argv[0].type == VALUE_STRING && argv[0].as.string) {
    size_t len = strlen(argv[0].as.string);
    if (!httpBodyReserve(res, len + 3))
      return resultFlow(FLOW_ERROR, valueString("Response body too large"));
    int written = snprintf(res->body, res->body_cap, "\"%s\"", argv[0].as.string);
    if (written < 0 || (size_t)written >= res->body_cap)
      return resultFlow(FLOW_ERROR, valueString("Response body too large"));
    res->body_len = written;
  } else if (argv[0].type == VALUE_NUMBER) {
    char text[64];
    int written = snprintf(text, sizeof(text), "%lld", argv[0].as.number);
    if (written < 0 || !httpBodyAssign(res, text, (size_t)written))
      return resultFlow(FLOW_ERROR, valueString("Response body too large"));
  } else if (argv[0].type == VALUE_BOOLEAN) {
    const char *text = argv[0].as.boolean ? "true" : "false";
    if (!httpBodyAssign(res, text, strlen(text)))
      return resultFlow(FLOW_ERROR, valueString("Response body too large"));
  } else if (argv[0].type == VALUE_NULL) {
    if (!httpBodyAssign(res, "null", 4))
      return resultFlow(FLOW_ERROR, valueString("Response body too large"));
  } else {
    InterpreterResult jr = jsonStringify(1, argv, NULL, NULL);
    if (jr.flow == FLOW_NORMAL && jr.value.type == VALUE_STRING && jr.value.as.string) {
      if (!httpBodyAssign(res, jr.value.as.string, strlen(jr.value.as.string)))
        return resultFlow(FLOW_ERROR, valueString("Response body too large"));
    }
  }

  return resultNormal(valueNull());
}

/* ==================== res.send(body?) ==================== */

/* Opsional — respons memang sudah dikirim otomatis setelah handler
 * selesai. Argumen (kalau ada) hanya mengisi body: string apa adanya,
 * object/angka lewat res.json(). */
static InterpreterResult resSend(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  if (argc < 1 || argv[0].type == VALUE_NULL) return resultNormal(valueNull());
  PendingRequest *pr = currentPendingRequest;
  if (!pr) return resultFlow(FLOW_ERROR, valueString("No active response"));

  if (argv[0].type == VALUE_STRING && argv[0].as.string) {
    HttpResponse *res = &pr->response;
    if (!httpBodyAssign(res, argv[0].as.string, strlen(argv[0].as.string)))
      return resultFlow(FLOW_ERROR, valueString("Response body too large"));
    return resultNormal(valueNull());
  }
  return resJson(1, argv, env, error);
}

/* Kirim seluruh buffer (menangani send parsial + EINTR, tanpa SIGPIPE). */
static void httpSendAll(int fd, const char *data, int len) {
  int sent = 0;
  while (sent < len) {
#ifdef MSG_NOSIGNAL
    ssize_t n = send(fd, data + sent, (size_t)(len - sent), MSG_NOSIGNAL);
#else
    ssize_t n = send(fd, data + sent, (size_t)(len - sent), 0);
#endif
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      break;
    }
    sent += (int)n;
  }
}

/* Apakah header request memuat `name: value` (tidak peka huruf besar). */
static bool httpRequestHeaderHas(const char *headers, const char *name, const char *value) {
  if (!headers || !name || !value) return false;
  size_t nameLen = strlen(name);
  const char *line = headers;
  while (*line) {
    const char *eol = strstr(line, "\r\n");
    size_t lineLen = eol ? (size_t)(eol - line) : strlen(line);
    if (lineLen > nameLen && !strncasecmp(line, name, nameLen) && line[nameLen] == ':') {
      const char *v = line + nameLen + 1;
      const char *vend = line + lineLen;
      while (v < vend && (*v == ' ' || *v == '\t')) v++;
      while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;
      if ((size_t)(vend - v) == strlen(value) && !strncasecmp(v, value, strlen(value)))
        return true;
    }
    if (!eol) break;
    line = eol + 2;
  }
  return false;
}

/* ==================== Build response string ==================== */
/* Susun header + body dalam satu buffer dinamis (bukan buffer tetap):
 * body halaman bisa melebihi MAX_RESPONSE_SIZE. Return malloc-owned buffer
 * atau NULL bila OOM; panjang ditulis ke *out_len. */
static char *buildResponseString(HttpResponse *res, int *out_len, bool head_only) {
  int header_len = res->headers_len;
  if (header_len > 0 && res->headers_buf[header_len - 2] == '\r') header_len -= 2;

  size_t body_len = head_only ? 0 : (res->body_len > 0 ? (size_t)res->body_len : 0);
  size_t cap = (size_t)header_len + body_len + 256;
  char *buf = malloc(cap);
  if (!buf) return NULL;

  int len = snprintf(buf, cap,
                     "HTTP/1.1 %d %s\r\n"
                     "%.*s\r\n"
                     "Content-Length: %d\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     res->status, res->status_text, header_len, res->headers_buf, res->body_len);
  if (len < 0 || (size_t)len + body_len + 1 > cap) {
    free(buf);
    return NULL;
  }

  /* HEAD: header saja, Content-Length tetap panjang body sebenarnya. */
  if (body_len > 0) {
    memcpy(buf + len, res->body, body_len);
    len += (int)body_len;
  }
  buf[len] = '\0';
  *out_len = len;
  return buf;
}

/* ==================== Route table (http.createServer) ==================== */

#define MAX_ROUTES 48
#define MAX_ROUTE_PATH 256

typedef struct {
  char method[8];
  char path[MAX_ROUTE_PATH];
  RuntimeValue handler; /* valueNull() = rute halaman otomatis (`_`) */
  bool used;
} HttpRoute;

/* Mount statis: prefix URL → direktori. Dicoba setelah route tidak cocok. */
#define MAX_STATIC_MOUNTS 8
typedef struct {
  char prefix[MAX_ROUTE_PATH];
  char dir[PATH_MAX];
  bool used;
} HttpStaticMount;
static HttpStaticMount staticMounts[MAX_STATIC_MOUNTS];
static int staticMountCount = 0;

/* Handler 404 kustom — valueNull bila tidak di-set. */
static bool hasNotFoundHandler = false;
static RuntimeValue notFoundHandler;

static HttpRoute routeTable[MAX_ROUTES];
static int routeCount = 0;
static int appServerId = -1; /* server id milik app; -1 = belum dibuat */
static bool appListenBlocking = true; /* false = mode runner dev (reload) */
static bool appBuildMode = false; /* true = rupa go build: listen tidak bind */
static bool pendingQueueReady = false;

/* Path route selalu "/..." tanpa slash penutup (kecuali root). */
static void routeNormalizePath(const char *in, char *out, size_t cap) {
  snprintf(out, cap, "%s", (in && in[0]) ? in : "/");
  size_t n = strlen(out);
  while (n > 1 && out[n - 1] == '/') out[--n] = '\0';
}

static bool routePathEquals(const char *a, const char *b) {
  char na[MAX_ROUTE_PATH], nb[MAX_ROUTE_PATH];
  routeNormalizePath(a, na, sizeof(na));
  routeNormalizePath(b, nb, sizeof(nb));
  return strcmp(na, nb) == 0;
}

/* True bila pattern punya segmen dinamis (`/card/:id`). */
static bool routeHasParam(const char *path) { return path && strchr(path, ':') != NULL; }

/* Nama parameter sah: [A-Za-z_][A-Za-z0-9_]* (pola sama dengan identifier). */
static bool routeParamNameValid(const char *name, size_t len) {
  if (len == 0 || !(isalpha((unsigned char)name[0]) || name[0] == '_')) return false;
  for (size_t i = 1; i < len; i++)
    if (!(isalnum((unsigned char)name[i]) || name[i] == '_')) return false;
  return true;
}

/* Cocokkan pattern (`/card/:id`) dengan path request, sekaligus mengisi
 * `params` (object) dengan nilai string tiap segmen `:nama`. Path dan
 * pattern dibandingkan per segmen, jadi slash penutup/awal berlebih
 * diabaikan. Nilai param TIDAK di-decode (masih percent-encoded). */
static bool routePatternMatch(const char *pattern, const char *path, RuntimeValue *params) {
  const char *p = pattern;
  const char *s = path;

  for (;;) {
    while (*p == '/') p++;
    while (*s == '/') s++;
    if (!*p || !*s) return !*p && !*s;

    const char *pe = strchr(p, '/');
    const char *se = strchr(s, '/');
    size_t plen = pe ? (size_t)(pe - p) : strlen(p);
    size_t slen = se ? (size_t)(se - s) : strlen(s);

    if (p[0] == ':') {
      if (!routeParamNameValid(p + 1, plen - 1)) return false;
      if (slen == 0 || slen >= MAX_ROUTE_PATH) return false;
      if (params) {
        char name[64];
        if (plen - 1 >= sizeof(name)) return false;
        memcpy(name, p + 1, plen - 1);
        name[plen - 1] = '\0';
        char value[MAX_ROUTE_PATH];
        memcpy(value, s, slen);
        value[slen] = '\0';
        valueObjectSet(params, name, valueString(value));
      }
    } else if (plen != slen || strncmp(p, s, plen) != 0) {
      return false;
    }

    p += plen;
    s += slen;
  }
}

/* Daftarkan rute; path yang sama + method sama ditimpa. Return index / -1. */
static int routeAdd(const char *method, const char *path, RuntimeValue handler) {
  char normalized[MAX_ROUTE_PATH];
  routeNormalizePath(path, normalized, sizeof(normalized));
  for (int i = 0; i < routeCount; i++)
    if (!strcmp(routeTable[i].method, method) && !strcmp(routeTable[i].path, normalized)) {
      routeTable[i].handler = handler;
      return i;
    }
  if (routeCount >= MAX_ROUTES) return -1;
  HttpRoute *r = &routeTable[routeCount];
  snprintf(r->method, sizeof(r->method), "%s", method);
  snprintf(r->path, sizeof(r->path), "%s", normalized);
  r->handler = handler;
  r->used = true;
  return routeCount++;
}

/* Cari rute: exact match menang lebih dulu, lalu pattern `:param` sesuai
 * urutan registrasi. `params` (bila tidak NULL) diisi segmen dinamis. */
static HttpRoute *routeFind(const char *method, const char *path, RuntimeValue *params) {
  char normalized[MAX_ROUTE_PATH];
  routeNormalizePath(path, normalized, sizeof(normalized));

  for (int i = 0; i < routeCount; i++)
    if (routeTable[i].used && !routeHasParam(routeTable[i].path) &&
        !strcmp(routeTable[i].method, method) && routePathEquals(routeTable[i].path, normalized))
      return &routeTable[i];

  for (int i = 0; i < routeCount; i++) {
    if (!routeTable[i].used || !routeHasParam(routeTable[i].path) ||
        strcmp(routeTable[i].method, method))
      continue;
    /* Objek sementara per kandidat: match yang gagal di segmen akhir
     * tidak boleh meninggalkan param dari segmen sebelumnya. */
    RuntimeValue tmp = valueObject(NULL);
    if (routePatternMatch(routeTable[i].path, normalized, &tmp)) {
      if (params) *params = tmp;
      return &routeTable[i];
    }
  }
  return NULL;
}

/* Ada rute (exact atau pattern) di path yang sama dengan method lain?
 * → 405, bukan 404. */
static bool routePathKnown(const char *path) {
  char normalized[MAX_ROUTE_PATH];
  routeNormalizePath(path, normalized, sizeof(normalized));
  for (int i = 0; i < routeCount; i++) {
    if (!routeTable[i].used) continue;
    if (routeHasParam(routeTable[i].path)) {
      if (routePatternMatch(routeTable[i].path, normalized, NULL)) return true;
    } else if (routePathEquals(routeTable[i].path, normalized)) {
      return true;
    }
  }
  return false;
}

/* ==================== Request / response objects ==================== */

/* Cek header (case-insensitive) tanpa mengalokasi string baru. */
static bool httpHeadersContain(const char *headers, const char *needle) {
  if (!headers || !needle || !*needle) return false;
  size_t n = strlen(needle);
  for (const char *p = headers; *p; p++)
    if (strncasecmp(p, needle, n) == 0) return true;
  return false;
}

/* URL-decode application/x-www-form-urlencoded: `+` → spasi, `%XX` → byte. */
static char *httpFormDecode(const char *src, int len) {
  char *out = gcmall((size_t)(len > 0 ? len : 0) + 1);
  if (!out) return NULL;
  int w = 0;
  for (int i = 0; i < len; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '+') {
      out[w++] = ' ';
    } else if (c == '%' && i + 2 < len &&
               isxdigit((unsigned char)src[i + 1]) &&
               isxdigit((unsigned char)src[i + 2])) {
      char hex[3] = {src[i + 1], src[i + 2], '\0'};
      out[w++] = (char)strtol(hex, NULL, 16);
      i += 2;
    } else {
      out[w++] = (char)c;
    }
  }
  out[w] = '\0';
  return out;
}

/* `req.form` — body urlencoded diurai jadi object field→nilai (string).
 * Kosong bila body bukan application/x-www-form-urlencoded. */
static RuntimeValue httpBuildFormObject(HttpRequest *req) {
  RuntimeValue form = valueObject(NULL);
  if (!req->body[0]) return form;
  if (!httpHeadersContain(req->headers, "application/x-www-form-urlencoded"))
    return form;

  const char *p = req->body;
  while (*p) {
    const char *end = strchr(p, '&');
    if (!end) end = p + strlen(p);
    const char *eq = memchr(p, '=', (size_t)(end - p));
    const char *keyEnd = eq ? eq : end;
    const char *valStart = eq ? eq + 1 : end;

    char *key = httpFormDecode(p, (int)(keyEnd - p));
    char *value = httpFormDecode(valStart, (int)(end - valStart));
    if (key && key[0]) valueObjectSet(&form, key, valueString(value ? value : ""));
    if (!*end) break;
    p = end + 1;
  }
  return form;
}

static RuntimeValue httpBuildReqObject(HttpRequest *req) {
  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "method", valueString(req->method));
  valueObjectSet(&obj, "path", valueString(req->path));
  valueObjectSet(&obj, "headers", valueString(req->headers));
  valueObjectSet(&obj, "body", valueString(req->body));
  /* Form field urlencoded hasil decode; object kosong bila bukan form. */
  valueObjectSet(&obj, "form", httpBuildFormObject(req));
  /* Diisi routeFind bila rute punya `:param`; kosong untuk rute biasa. */
  valueObjectSet(&obj, "params", valueObject(NULL));
  return obj;
}

static RuntimeValue httpBuildResObject(HttpResponse *res) {
  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "status", valueNumber(res->status));
  valueObjectSet(&obj, "body", valueString(res->body));
  valueObjectSet(&obj, "setHeader", valueNativeFunction("setHeader", resSetHeader, 2));
  valueObjectSet(&obj, "json", valueNativeFunction("json", resJson, 1));
  valueObjectSet(&obj, "send", valueNativeFunction("send", resSend, 1));
  return obj;
}

/* `res.body = ...` / `res.status = ...` menulis ke entry list object yang
 * SHARED (RuntimeValue disalin by value), jadi salinan `res` di sini ikut
 * berubah. Dulu hanya dibaca bila handler `return res`; sekarang selalu —
 * itu yang membuat `main(req, res)` bisa mengisi respons tanpa return. */
static void httpApplyResFields(RuntimeValue res_val, HttpResponse *res) {
  if (res_val.type != VALUE_OBJECT) return;

  RuntimeValue status_val;
  if (valueObjectGet(res_val, "status", &status_val) && status_val.type == VALUE_NUMBER) {
    int code = (int)status_val.as.number;
    if (code > 0 && code <= 999) {
      res->status = code;
      snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(code));
    }
  }

  RuntimeValue body_val;
  if (valueObjectGet(res_val, "body", &body_val) && body_val.type == VALUE_STRING &&
      body_val.as.string && body_val.as.string[0] != '\0') {
    (void)httpBodyAssign(res, body_val.as.string, strlen(body_val.as.string));
  } else if (valueObjectGet(res_val, "body", &body_val) &&
             (body_val.type == VALUE_OBJECT || body_val.type == VALUE_ARRAY ||
              body_val.type == VALUE_NUMBER || body_val.type == VALUE_DECIMAL ||
              body_val.type == VALUE_BOOLEAN)) {
    /* `res.body = { ... }` — serialisasi JSON seperti body hasil main. */
    InterpreterResult jr = jsonStringify(1, &body_val, NULL, NULL);
    if (jr.flow == FLOW_NORMAL && jr.value.type == VALUE_STRING && jr.value.as.string)
      (void)httpBodyAssign(res, jr.value.as.string, strlen(jr.value.as.string));
  }

  /* Hasil halaman berupa object { status, location, contentType, body }
   * (class/function main) diterapkan sebagai header/field respons. */
  RuntimeValue field;
  if (valueObjectGet(res_val, "contentType", &field) && field.type == VALUE_STRING &&
      field.as.string && field.as.string[0]) {
    RuntimeValue args[2] = {valueString("Content-Type"), field};
    resSetHeader(2, args, NULL, NULL);
  }
  if (valueObjectGet(res_val, "location", &field) && field.type == VALUE_STRING &&
      field.as.string && field.as.string[0]) {
    RuntimeValue args[2] = {valueString("Location"), field};
    resSetHeader(2, args, NULL, NULL);
  }
}

/* Panggil handler rupa dengan (req, res): native atau fungsi user. Param
 * fungsi opsional — () / (req) / (req, res) semuanya sah. */
static InterpreterResult httpCallHandler(RuntimeValue handler, RuntimeValue req_val,
                                         RuntimeValue res_val) {
  if (handler.type == VALUE_NATIVE_FUNCTION && handler.as.nativeFunc) {
    RuntimeValue args[] = {req_val, res_val};
    return handler.as.nativeFunc->func(2, args, NULL, NULL);
  }
  if (handler.type != VALUE_FUNCTION || !handler.as.function) return resultNormal(valueNull());

  RuntimeFunction *fn = handler.as.function;
  RuntimeEnv *local = semCreateEnv(fn->closure);
  if (!local) return resultNormal(valueNull());

  for (int pi = 0; pi < fn->paramLength && pi < 2; pi++) {
    const char *pname = NULL;
    int idx = fn->params[pi];
    if (idx >= 0 && idx < fn->node->length) {
      AstNode *pn = &fn->node->ast[idx];
      if (pn->type == NODE_IDENTIFIER)
        pname = pn->identifier.name;
      else if (pn->type == NODE_LITERAL_ID)
        pname = pn->string.value;
    }
    if (pname) semSet(local, pname, pi == 0 ? req_val : res_val);
  }

  InterpreterResult result = interpretNode(fn->node, fn->body, local, NULL);
  if (result.flow == FLOW_RETURN) result = resultNormal(result.value);
  return result;
}

/* Return handler boleh langsung jadi body (string) — res.body menang. */
static void httpApplyReturnedValue(InterpreterResult r, RuntimeValue res_val, HttpResponse *res) {
  if (r.flow != FLOW_NORMAL || r.value.type != VALUE_STRING || !r.value.as.string ||
      !r.value.as.string[0])
    return;
  RuntimeValue body = valueNull();
  if (valueObjectGet(res_val, "body", &body) && body.type == VALUE_STRING && body.as.string &&
      body.as.string[0])
    return;
  (void)httpBodyAssign(res, r.value.as.string, strlen(r.value.as.string));
}

static void httpRespondStatus(HttpResponse *res, int code, const char *content_type);

/* Content-Type dari ekstensi file statis. */
static const char *httpContentTypeFor(const char *path) {
  const char *ext = strrchr(path, '.');
  if (!ext) return "application/octet-stream";
  if (!strcmp(ext, ".html") || !strcmp(ext, ".htm")) return "text/html; charset=utf-8";
  if (!strcmp(ext, ".css")) return "text/css; charset=utf-8";
  if (!strcmp(ext, ".js") || !strcmp(ext, ".mjs")) return "text/javascript; charset=utf-8";
  if (!strcmp(ext, ".wasm")) return "application/wasm";
  if (!strcmp(ext, ".json") || !strcmp(ext, ".map")) return "application/json; charset=utf-8";
  if (!strcmp(ext, ".svg")) return "image/svg+xml";
  if (!strcmp(ext, ".webp")) return "image/webp";
  if (!strcmp(ext, ".png")) return "image/png";
  if (!strcmp(ext, ".jpg") || !strcmp(ext, ".jpeg")) return "image/jpeg";
  if (!strcmp(ext, ".gif")) return "image/gif";
  if (!strcmp(ext, ".ico")) return "image/x-icon";
  if (!strcmp(ext, ".woff")) return "font/woff";
  if (!strcmp(ext, ".woff2")) return "font/woff2";
  if (!strcmp(ext, ".txt")) return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

/* Segmen path tersembunyi (`.env`, `.git`, `.rupa-format`) tidak pernah
 * disajikan, walaupun berada di dalam direktori mount. */
static bool httpStaticHiddenSegment(const char *rel) {
  for (const char *p = rel; *p;) {
    while (*p == '/') p++;
    if (!*p) break;
    if (*p == '.') return true;
    const char *slash = strchr(p, '/');
    if (!slash) break;
    p = slash;
  }
  return false;
}

/* Whitelist ekstensi aset publik. Hanya file di daftar ini yang boleh
 * dilayani mount statis (`rupa go dev`) dan ikut diemisi `rupa go build`.
 * Data sensitif seperti `data/app.db`, `.spec`, atau `.env` tidak bocor
 * lewat URL hanya karena berada di akar project. */
static bool httpStaticExtAllowed(const char *name) {
  static const char *allowed[] = {
      ".html", ".htm",  ".css",  ".js",   ".mjs",  ".json", ".map",
      ".svg",  ".webp", ".png",  ".jpg",  ".jpeg", ".gif",  ".ico",
      ".avif", ".bmp",  ".woff", ".woff2", ".ttf", ".otf",  ".eot",
      ".txt",  ".xml",  ".webmanifest", ".wasm", ".mp4", ".webm",
      ".mp3",  ".wav",  ".ogg",  ".pdf",  ".php"};
  const char *ext = strrchr(name, '.');
  if (!ext || !ext[1]) return false;
  for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
    if (!strcasecmp(ext, allowed[i])) return true;
  }
  return false;
}

/* Jalankan file .php lewat binary `php` yang terpasang di mesin, lalu
 * tulis stdout-nya ke respons (Content-Type text/html). Query string
 * tersedia sebagai $_GET dan request info sebagai $_SERVER. */
static bool httpRunPhp(const char *full, const HttpRequest *req,
                       const char *docroot, const char *script_name,
                       HttpResponse *res) {
  const char *query = "";
  const char *qm = req ? strchr(req->path, '?') : NULL;
  if (qm) query = qm + 1;

  int pipefd[2];
  if (pipe(pipefd) != 0) {
    httpRespondStatus(res, 500, "text/plain; charset=utf-8");
    return true;
  }

  static const char *wrapper =
      "parse_str((string)getenv('QUERY_STRING'), $_GET);"
      "$_REQUEST = $_GET;"
      "foreach (array('REQUEST_METHOD','QUERY_STRING','REQUEST_URI',"
      "'SCRIPT_FILENAME','SCRIPT_NAME','DOCUMENT_ROOT','SERVER_SOFTWARE') "
      "as $k) { $v = getenv($k); if ($v !== false) $_SERVER[$k] = $v; }"
      "require getenv('SCRIPT_FILENAME');";

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    httpRespondStatus(res, 500, "text/plain; charset=utf-8");
    return true;
  }
  if (pid == 0) {
    close(pipefd[0]);
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[1]);
    char uri[512];
    snprintf(uri, sizeof(uri), "%s%s%s", script_name, *query ? "?" : "", query);
    setenv("REQUEST_METHOD", (req && req->method[0]) ? req->method : "GET", 1);
    setenv("QUERY_STRING", query, 1);
    setenv("REQUEST_URI", uri, 1);
    setenv("SCRIPT_FILENAME", full, 1);
    setenv("SCRIPT_NAME", script_name, 1);
    setenv("DOCUMENT_ROOT", docroot ? docroot : "", 1);
    setenv("SERVER_SOFTWARE", "rupa-go-dev", 1);
    execlp("php", "php", "-d", "display_errors=1", "-r", wrapper, (char *)NULL);
    _exit(127);
  }

  close(pipefd[1]);
  size_t total = 0;
  for (;;) {
    if (!httpBodyReserve(res, total + 4096)) break;
    size_t room = res->body_cap - total - 1;
    if (room == 0) break;
    ssize_t n = read(pipefd[0], res->body + total, room);
    if (n <= 0) break;
    total += (size_t)n;
  }
  close(pipefd[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }

  if (httpBodyReserve(res, total + 1)) {
    res->body[total] = '\0';
    res->body_len = (int)total;
  }

  if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
    const char *msg = "php not found";
    res->status = 500;
    snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(500));
    res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                                "Content-Type: text/plain; charset=utf-8\r\n");
    (void)httpBodyAssign(res, msg, strlen(msg));
    return true;
  }

  int code = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 200 : 500;
  res->status = code;
  snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(code));
  res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                              "Content-Type: text/html; charset=utf-8\r\n");
  return true;
}

/* Layani file dari mount statis. Return true bila prefix cocok (termasuk
 * 404 file hilang) — false = bukan wilayah mount, lanjut ke 404 biasa. */
static bool httpTryStatic(const char *path, const HttpRequest *req, HttpResponse *res) {
  for (int i = 0; i < staticMountCount; i++) {
    HttpStaticMount *m = &staticMounts[i];
    if (!m->used) continue;
    size_t plen = strlen(m->prefix);
    if (strncmp(path, m->prefix, plen) != 0) continue;
    char boundary = path[plen];
    if (m->prefix[plen - 1] != '/' && boundary != '/' && boundary != '\0') continue;

    const char *rel = path + plen;
    while (*rel == '/') rel++;
    /* Tolak traversal dan separator Windows. */
    if (strstr(rel, "..") || strchr(rel, '\\')) {
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }
    /* Dotfile/dotdir (mis. /data/.env) tidak pernah publik. */
    if (httpStaticHiddenSegment(rel)) {
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }

    char full[PATH_MAX];
    int written = (*rel)
                      ? snprintf(full, sizeof(full), "%s/%s", m->dir, rel)
                      : snprintf(full, sizeof(full), "%s", m->dir);
    if (written < 0 || written >= (int)sizeof(full)) {
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }

    /* Direktori (mis. /, /sub, /sub/) → index.html, index.htm, atau
     * index.php di dalamnya. */
    struct stat dst;
    bool is_dir = stat(full, &dst) == 0 && S_ISDIR(dst.st_mode);
    if (is_dir) {
      static const char *indexes[] = {"index.html", "index.htm", "index.php"};
      bool found = false;
      for (size_t k = 0; k < sizeof(indexes) / sizeof(indexes[0]); k++) {
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%s/%s", full, indexes[k]);
        if (n < 0 || n >= (int)sizeof(cand)) continue;
        struct stat ist;
        if (stat(cand, &ist) == 0 && S_ISREG(ist.st_mode)) {
          snprintf(full, sizeof(full), "%s", cand);
          found = true;
          break;
        }
      }
      if (!found) {
        httpRespondStatus(res, 404, "text/plain; charset=utf-8");
        return true;
      }
    }

    /* Whitelist aset publik: `/data/app.db`, `/app/main.rp`, dan file
     * non-aset lain tidak boleh diunduh lewat URL. Dievaluasi setelah
     * resolusi index agar direktori tetap bisa membuka index.html/.php. */
    const char *fname = strrchr(full, '/');
    fname = fname ? fname + 1 : full;
    if (!httpStaticExtAllowed(fname)) {
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }

    /* File .php → eksekusi lewat binary php di mesin. */
    size_t flen2 = strlen(full);
    if (flen2 > 4 && !strcasecmp(full + flen2 - 4, ".php")) {
      return httpRunPhp(full, req, m->dir, path, res);
    }

    /* ETag + 304: browser cukup revalidasi, tidak mengunduh ulang file
     * statis yang tidak berubah (CSS/JS/gambar). */
    struct stat fst;
    if (stat(full, &fst) != 0 || !S_ISREG(fst.st_mode)) {
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }
    char etag[64];
    snprintf(etag, sizeof(etag), "\"%llu-%llu\"", (unsigned long long)fst.st_size,
             (unsigned long long)(long long)fst.st_mtime);
    if (httpRequestHeaderHas(req ? req->headers : NULL, "If-None-Match", etag)) {
      res->status = 304;
      snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(304));
      res->body_len = 0;
      res->body[0] = '\0';
      res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                                  "ETag: %s\r\nCache-Control: no-cache\r\n", etag);
      return true;
    }

    FILE *file = fopen(full, "rb");
    if (!file) {
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
      fclose(file);
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }
    long size = ftell(file);
    rewind(file);
    if (size < 0 || size > (long)INT_MAX - 1 || !httpBodyReserve(res, (size_t)size + 1)) {
      fclose(file);
      httpRespondStatus(res, 404, "text/plain; charset=utf-8");
      return true;
    }
    size_t got = fread(res->body, 1, (size_t)size, file);
    fclose(file);
    res->body_len = (int)got;
    res->body[got] = '\0';
    res->status = 200;
    snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(200));
    res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                                "Content-Type: %s\r\nETag: %s\r\n"
                                "Cache-Control: no-cache\r\n",
                                httpContentTypeFor(full), etag);
    return true;
  }
  return false;
}

/* Respons bawaan (404/405/500) — body teks kecil. */
static void httpRespondStatus(HttpResponse *res, int code, const char *content_type) {
  res->status = code;
  snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(code));
  res->headers_len =
      snprintf(res->headers_buf, MAX_RESPONSE_SIZE, "Content-Type: %s\r\n", content_type);
  const char *body = httpStatusText(code);
  (void)httpBodyAssign(res, body, strlen(body));
}

/* 404: handler kustom (bila ada) atau body bawaan. Status awal 404 supaya
 * handler yang hanya mengisi body tetap menghasilkan respons 404. */
static void httpApplyNotFound(HttpResponse *res, RuntimeValue req_val, RuntimeValue res_val) {
  httpRespondStatus(res, 404, "text/html; charset=utf-8");
  /* res_val dibuat saat status masih 200 (default antrean) — sinkronkan
   * supaya httpApplyResFields tidak menimpa 404 kembali menjadi 200. */
  valueObjectSet(&res_val, "status", valueNumber(404));
  if (!hasNotFoundHandler) return;
  InterpreterResult r = httpCallHandler(notFoundHandler, req_val, res_val);
  if (r.flow == FLOW_ERROR) {
    httpRespondStatus(res, 500, "text/plain; charset=utf-8");
    return;
  }
  httpApplyResFields(res_val, res);
  httpApplyReturnedValue(r, res_val, res);
}

/* Runtime browser (rupa.dom) yang disajikan di /__rupa/dom.js dengan
 * versi hash. Isinya diminify sekali saat registrasi supaya dev server dan
 * build statis (dist/__rupa/dom.js) menyajikan byte yang sama. Browser boleh
 * meng-cache lama karena URL berubah bila isi berubah. */
static char *g_runtime_script = NULL;
static char g_runtime_version[32] = "";

const char *httpRegisterScriptAsset(const char *body) {
  if (!body) body = "";
  char *minified = jsMinify(body);
  const char *served = minified ? minified : body;
  if (g_runtime_script && strcmp(g_runtime_script, served) == 0) {
    free(minified);
    return g_runtime_version;
  }
  unsigned long long hash = 1469598103934665603ULL;
  for (const unsigned char *p = (const unsigned char *)served; *p; p++) {
    hash ^= (unsigned long long)*p;
    hash *= 1099511628211ULL;
  }
  char *copy = strdup(served);
  free(minified);
  if (!copy) return g_runtime_version;
  free(g_runtime_script);
  g_runtime_script = copy;
  snprintf(g_runtime_version, sizeof(g_runtime_version), "%llx", hash);
  return g_runtime_version;
}

static bool httpTryRuntimeScript(const char *path, const HttpRequest *req,
                                 HttpResponse *res) {
  if (!g_runtime_script || strcmp(path, "/__rupa/dom.js") != 0) return false;
  char etag[48];
  snprintf(etag, sizeof(etag), "\"%s\"", g_runtime_version);
  if (httpRequestHeaderHas(req ? req->headers : NULL, "If-None-Match", etag)) {
    res->status = 304;
    snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(304));
    res->body_len = 0;
    res->body[0] = '\0';
    res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                                "ETag: %s\r\nCache-Control: public, max-age=31536000, immutable\r\n",
                                etag);
    return true;
  }
  size_t len = strlen(g_runtime_script);
  if (!httpBodyAssign(res, g_runtime_script, len)) {
    httpRespondStatus(res, 500, "text/plain; charset=utf-8");
    return true;
  }
  res->status = 200;
  snprintf(res->status_text, sizeof(res->status_text), "%s", httpStatusText(200));
  res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                              "Content-Type: application/javascript; charset=utf-8\r\n"
                              "ETag: %s\r\nCache-Control: public, max-age=31536000, immutable\r\n",
                              etag);
  return true;
}

/* ==================== Process a pending request (called from main thread) ==================== */
static unsigned long long httpDevStamp(const char *root);
static void httpDevInjectReload(HttpResponse *res);

static void processRequest(PendingRequest *pr) {
  ServerEntry *server = &serverTable[pr->server_id];

  HttpRequest req;
  parseRequest(pr->request, &req);

  /* Route dicocokkan tanpa query string; req.path tetap utuh. */
  char route_path[MAX_ROUTE_PATH];
  snprintf(route_path, sizeof(route_path), "%s", req.path);
  char *q = strchr(route_path, '?');
  if (q) *q = '\0';

  HttpResponse *res = &pr->response;
  if (!strcmp(req.method, "GET") && httpTryRuntimeScript(route_path, &req, res)) return;
  RuntimeValue params = valueObject(NULL);
  RuntimeValue req_val = httpBuildReqObject(&req);
  RuntimeValue res_val = httpBuildResObject(res);

  if (server->is_app) {
    /* App: body default HTML (view/render), bukan text/plain. */
    res->headers_len = snprintf(res->headers_buf, MAX_RESPONSE_SIZE,
                                "Content-Type: text/html; charset=utf-8\r\n");

    /* Dev server default tanpa serve.rp: semua path dicoba sebagai halaman
     * otomatis (`/` → entry app/main.rp atau main.rp, `/x` → app/x.rp),
     * lalu fallback file statis di akar project — sehingga `rupa go dev`
     * langsung menyajikan aplikasi seperti `python3 -m http.server`.
     * Halaman di-parse ulang tiap request (hot reload), termasuk modul
     * lokal karena module cache di-reset. */
    if (server->default_dev) {
      /* Endpoint stamp untuk auto reload browser (dev only). */
      if (!strcmp(req.method, "GET") && routePathEquals(route_path, "/__rupa/dev")) {
        char stampBuf[64];
        int n = snprintf(stampBuf, sizeof(stampBuf), "%llu",
                         httpDevStamp(server->default_root));
        httpRespondStatus(res, 200, "application/json; charset=utf-8");
        if (n > 0) (void)httpBodyAssign(res, stampBuf, (size_t)n);
        return;
      }
      pageDevPrepare(server->default_root);
      bool ok = false;
      if (routePathEquals(route_path, "/") && server->default_entry[0])
        ok = pageRunPath(server->default_entry, req_val, res_val, NULL);
      else
        ok = pageRun(route_path, req_val, res_val, NULL);
      if (ok)
        httpApplyResFields(res_val, res);
      else if (httpTryStatic(route_path, &req, res))
        ; /* file statis akar project — sudah mengisi respons */
      else
        httpApplyNotFound(res, req_val, res_val);
      httpDevInjectReload(res);
      return;
    }

    HttpRoute *route = routeFind(req.method, route_path, &params);
    if (!route && !strcmp(req.method, "HEAD")) route = routeFind("GET", route_path, &params);
    valueObjectSet(&req_val, "params", params);

    if (route) {
      if (route->handler.type == VALUE_NULL) {
        /* `_` — halaman otomatis: app/<path>.rp, main(req, res).
         * Path pattern dipakai agar `/card/:id` → app/card/main.rp. */
        if (pageRun(route->path, req_val, res_val, NULL))
          httpApplyResFields(res_val, res);
        else
          httpApplyNotFound(res, req_val, res_val);
      } else if (route->handler.type == VALUE_STRING) {
        /* Handler string: `Login` / `Login.handlerSubmit` → app/login.rp. */
        if (pageRunSpec(route->handler.as.string, req_val, res_val, NULL))
          httpApplyResFields(res_val, res);
        else
          httpApplyNotFound(res, req_val, res_val);
      } else {
        InterpreterResult r = httpCallHandler(route->handler, req_val, res_val);
        if (r.flow == FLOW_ERROR)
          httpRespondStatus(res, 500, "text/plain; charset=utf-8");
        else {
          httpApplyResFields(res_val, res);
          httpApplyReturnedValue(r, res_val, res);
        }
      }
    } else if (httpTryStatic(route_path, &req, res)) {
      /* File statis dari app.static(prefix, dir) — sudah mengisi respons. */
    } else if (server->has_handler) {
      /* createServer(listener): listener menangani semua request. */
      InterpreterResult r = httpCallHandler(server->handler, req_val, res_val);
      if (r.flow == FLOW_ERROR)
        httpRespondStatus(res, 500, "text/plain; charset=utf-8");
      else {
        httpApplyResFields(res_val, res);
        httpApplyReturnedValue(r, res_val, res);
      }
    } else if (routePathKnown(route_path)) {
      httpRespondStatus(res, 405, "text/plain; charset=utf-8");
    } else {
      httpApplyNotFound(res, req_val, res_val);
    }
    return;
  }

  if (server->has_handler) {
    InterpreterResult r = httpCallHandler(server->handler, req_val, res_val);
    if (r.flow == FLOW_ERROR)
      httpRespondStatus(res, 500, "text/plain; charset=utf-8");
    else
      httpApplyResFields(res_val, res);
  } else {
    const char *msg = "Hello from Rupa HTTP Server!";
    (void)httpBodyAssign(res, msg, strlen(msg));
  }
}

/* ==================== Dev access log ==================== */

/* Ambil MIME type dari headers respons (tanpa parameter charset). */
static void httpLogContentType(const char *headers, char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  if (!headers) return;
  const char *p = headers;
  while (*p) {
    if (!strncasecmp(p, "Content-Type:", 13)) {
      p += 13;
      while (*p == ' ' || *p == '\t') p++;
      size_t n = 0;
      while (*p && *p != '\r' && *p != '\n' && *p != ';' && n + 1 < cap)
        out[n++] = *p++;
      out[n] = '\0';
      return;
    }
    const char *nl = strchr(p, '\n');
    if (!nl) return;
    p = nl + 1;
  }
}

/* Satu baris catatan network untuk `rupa go dev`:
 *   PATH METHOD STATUS TYPE SIZE TIME
 * TIME = durasi request dalam milidetik. */
static void httpLogRequest(const char *raw, int status, const char *type,
                           int size, double ms) {
  char method[16] = "-";
  char path[256] = "-";
  if (raw) sscanf(raw, "%15s %255s", method, path);
  printf("%s %s %d %s %d %.1fms\n", path, method, status,
         (type && type[0]) ? type : "-", size, ms);
  fflush(stdout);
}

static double httpElapsedMs(const struct timespec *start,
                            const struct timespec *end) {
  return (double)(end->tv_sec - start->tv_sec) * 1000.0 +
         (double)(end->tv_nsec - start->tv_nsec) / 1e6;
}

/* ==================== Server thread ==================== */
static void *serverThread(void *arg) {
  int id = (int)(intptr_t)arg;
  ServerEntry *server = &serverTable[id];

  /* app.listen() sudah bind di thread pemanggil (supaya kegagalan bind
   * bisa dilaporkan langsung sebagai error Rupa) — di sini cukup pakai. */
  if (server->server_fd <= 0) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(server->port);

    server->server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->server_fd < 0) {
      server->running = false;
      return NULL;
    }

    int opt = 1;
    setsockopt(server->server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(server->server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
      close(server->server_fd);
      server->server_fd = -1;
      server->running = false;
      return NULL;
    }

    if (listen(server->server_fd, 128) < 0) {
      close(server->server_fd);
      server->server_fd = -1;
      server->running = false;
      return NULL;
    }
    server->bound = true;
  }

  while (server->running) {
    int client_fd = accept(server->server_fd, NULL, NULL);
    if (client_fd < 0) break;

    /* Kirim respons tanpa menunggu Nagle/delayed-ACK. */
    int nodelay = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    /* Catat network hanya di `rupa go dev` (runner mematikan mode blokir
     * dan bukan build statis). Server biasa tetap tenang. */
    bool devLog = !appBuildMode && (!appListenBlocking || server->default_dev);
    struct timespec logStart;
    if (devLog) clock_gettime(CLOCK_MONOTONIC, &logStart);

    /* Read request */
    char buffer[MAX_REQUEST_SIZE];
    int n = recv(client_fd, buffer, sizeof(buffer) - 1, 0);
    if (n <= 0) {
      close(client_fd);
      continue;
    }
    buffer[n] = '\0';

    /* Enqueue request for main thread */
    PendingRequest *pr = enqueueRequest(client_fd, id, buffer, n);
    if (!pr) {
      /* Queue full — send 503 */
      const char *err = "HTTP/1.1 503 Service Unavailable\r\n"
                        "Content-Length: 0\r\nConnection: close\r\n\r\n";
      httpSendAll(client_fd, err, (int)strlen(err));
      if (devLog) {
        struct timespec logEnd;
        clock_gettime(CLOCK_MONOTONIC, &logEnd);
        httpLogRequest(buffer, 503, "-", 0, httpElapsedMs(&logStart, &logEnd));
      }
      close(client_fd);
      continue;
    }

    /* Process the request here so http.server() can return immediately.
     * The old design waited for a main-thread event loop that blocked inside
     * http.server(), so code after `http.server(...)` (including
     * thread.sleep/http.stop) could never run. */
    /* Capture output print selama handler dev agar access log dicetak
     * lebih dulu; captured output ditulis setelah baris log. */
    bool captureLog = devLog;
    if (captureLog) printCaptureBegin();
    currentPendingRequest = pr;
    processRequest(pr);
    currentPendingRequest = NULL;
    char *captured = NULL;
    size_t capturedLen = 0;
    if (captureLog) captured = printCaptureEnd(&capturedLen);

    pthread_mutex_lock(&pr->mutex);
    pr->response_ready = true;
    pthread_cond_signal(&pr->response_cond);
    pthread_mutex_unlock(&pr->mutex);

    /* Send response — HEAD hanya header (Content-Length tetap benar). */
    if (pr->response_ready) {
      bool head_only = strncmp(pr->request, "HEAD ", 5) == 0;
      int len = 0;
      char *response_buf = buildResponseString(&pr->response, &len, head_only);
      if (response_buf) {
        httpSendAll(client_fd, response_buf, len);
        free(response_buf);
      }
    }

    if (devLog) {
      struct timespec logEnd;
      clock_gettime(CLOCK_MONOTONIC, &logEnd);
      char type[64];
      httpLogContentType(pr->response.headers_buf, type, sizeof(type));
      httpLogRequest(pr->request, pr->response.status, type,
                     pr->response.body_len,
                     httpElapsedMs(&logStart, &logEnd));
    }
    if (captured) {
      if (capturedLen > 0) {
        fwrite(captured, 1, capturedLen, stdout);
        if (captured[capturedLen - 1] != '\n') fputc('\n', stdout);
        fflush(stdout);
      }
      free(captured);
    }

    close(client_fd);

    /* Mark slot as free */
    pthread_mutex_lock(&pr->mutex);

    gcfree(pr->request);
    gcfree(pr->response.headers_buf);
    free(pr->response.body);

    pr->request = NULL;
    pr->response.headers_buf = NULL;
    pr->response.body = NULL;
    pr->response.body_cap = 0;

    pr->in_use = false;
    pr->response_ready = false;
    pthread_mutex_unlock(&pr->mutex);
    pthread_mutex_lock(&queueMutex);
    pendingCount--;
    pthread_mutex_unlock(&queueMutex);
  }

  return NULL;
}

/* ==================== stop-all (runner reload) ==================== */

/* Runner `rupa go dev` mematikan server lama sebelum mengeksekusi ulang
 * serve.rp. Semua thread di-join dulu, baru tabel/route di-reset, supaya
 * port bisa dipakai ulang dan route tidak menumpuk. */
void httpStopAllServers(void) {
  pthread_mutex_lock(&serverMutex);
  int count = serverCount;
  for (int i = 0; i < count; i++) {
    ServerEntry *server = &serverTable[i];
    if (!server->thread_started) continue;
    server->running = false;
    if (server->server_fd > 0) {
      shutdown(server->server_fd, SHUT_RDWR);
      close(server->server_fd);
      server->server_fd = -1;
    }
  }
  pthread_mutex_unlock(&serverMutex);

  for (int i = 0; i < count; i++) {
    ServerEntry *server = &serverTable[i];
    if (server->thread_started) {
      pthread_join(server->thread, NULL);
      server->thread_started = false;
    }
  }

  if (pendingQueueReady) {
    for (int i = 0; i < MAX_PENDING; i++) {
      pthread_mutex_destroy(&pendingQueue[i].mutex);
      pthread_cond_destroy(&pendingQueue[i].response_cond);
    }
    pendingQueueReady = false;
  }
  pthread_mutex_lock(&queueMutex);
  pendingCount = 0;
  pthread_mutex_unlock(&queueMutex);

  pthread_mutex_lock(&serverMutex);
  memset(serverTable, 0, sizeof(serverTable));
  serverCount = 0;
  routeCount = 0;
  staticMountCount = 0;
  hasNotFoundHandler = false;
  appServerId = -1;
  pthread_mutex_unlock(&serverMutex);
}

void httpSetAppListenBlocking(bool block) { appListenBlocking = block; }

/* ==================== static build (rupa go build) ==================== */
/* `rupa go build` menjalankan serve.rp dalam mode build: app.listen tidak
 * bind, lalu runner meng-crawl route dari "/". Setiap HTML ditulis sebagai
 * <path>/index.html, aset (CSS/gambar) ditulis apa adanya. URL absolut
 * same-origin di HTML diubah menjadi relatif agar hasilnya portabel di akar
 * domain maupun subpath (mis. GitHub Pages project site). 404 memakai
 * handler notFound dan ditulis ke 404.html (butuh base absolut). */

void httpSetBuildMode(bool on) { appBuildMode = on; }

bool httpHasApp(void) { return appServerId >= 0; }

typedef struct {
  char **items;
  int count;
  int cap;
} BuildPaths;

static bool buildPathsPush(BuildPaths *list, const char *path) {
  if (!list || !path || path[0] != '/') return false;
  for (int i = 0; i < list->count; i++)
    if (!strcmp(list->items[i], path)) return false;
  if (list->count >= list->cap) {
    int next = list->cap ? list->cap * 2 : 64;
    char **grown = realloc(list->items, (size_t)next * sizeof(char *));
    if (!grown) return false;
    list->items = grown;
    list->cap = next;
  }
  size_t n = strlen(path);
  char *copy = malloc(n + 1);
  if (!copy) return false;
  memcpy(copy, path, n + 1);
  list->items[list->count++] = copy;
  return true;
}

static void buildPathsFree(BuildPaths *list) {
  if (!list) return;
  for (int i = 0; i < list->count; i++) free(list->items[i]);
  free(list->items);
  list->items = NULL;
  list->count = list->cap = 0;
}

/* URL absolut same-origin → path tanpa query/fragment. */
static bool buildNormalizeUrlN(const char *in, size_t inLen, char *out, size_t cap) {
  if (!in || inLen < 1 || in[0] != '/' || (inLen >= 2 && in[1] == '/')) return false;
  size_t n = 0;
  for (size_t i = 0; i < inLen; i++) {
    char c = in[i];
    if (c == '?' || c == '#') break;
    if (n + 1 >= cap) return false;
    out[n++] = c;
  }
  out[n] = '\0';
  return n > 0;
}

/* URL → path file relatif terhadap dest (clean URL → <path>/index.html). */
static bool buildOutputPath(const char *url, char *out, size_t cap) {
  const char *p = url;
  while (*p == '/') p++;
  if (!*p) {
    snprintf(out, cap, "index.html");
    return true;
  }
  size_t len = strlen(p);
  const char *last = strrchr(p, '/');
  const char *base = last ? last + 1 : p;
  bool has_dot = strchr(base, '.') != NULL;
  if (p[len - 1] == '/' || !has_dot) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", p);
    size_t t = strlen(tmp);
    while (t > 0 && tmp[t - 1] == '/') tmp[--t] = '\0';
    if (t == 0)
      snprintf(out, cap, "index.html");
    else
      snprintf(out, cap, "%s/index.html", tmp);
  } else {
    snprintf(out, cap, "%s", p);
  }
  return true;
}

/* Prefix relatif untuk HTML di outPath: "index.html" → "./",
 * "syntax/spec/index.html" → "../../". */
static void buildRelBase(const char *outPath, char *base, size_t cap) {
  int slash = 0;
  for (const char *p = outPath; *p; p++)
    if (*p == '/') slash++;
  if (slash == 0) {
    snprintf(base, cap, "./");
    return;
  }
  size_t used = 0;
  for (int i = 0; i < slash && used + 4 < cap; i++) {
    memcpy(base + used, "../", 3);
    used += 3;
  }
  base[used] = '\0';
}

/* Base absolut untuk 404.html (mis. "/rupadocs/"). */
static void buildNormalizeBase(const char *in, char *out, size_t cap) {
  if (!in || !*in) {
    snprintf(out, cap, "/");
    return;
  }
  if (in[0] == '/')
    snprintf(out, cap, "%s", in);
  else
    snprintf(out, cap, "/%s", in);
  size_t n = strlen(out);
  if (n == 0 || out[n - 1] != '/') {
    if (n + 1 < cap) {
      out[n] = '/';
      out[n + 1] = '\0';
    }
  }
}

/* mkdir -p. Error diabaikan — fopen akan melaporkan kegagalan sebenarnya. */
static void buildMkdirP(const char *path) {
  char buf[4096];
  rupaCopyStr(buf, sizeof(buf), path);
  size_t len = strlen(buf);
  for (size_t i = 1; i < len; i++) {
    if (buf[i] != '/') continue;
    buf[i] = '\0';
    (void)mkdir(buf, 0777);
    buf[i] = '/';
  }
  (void)mkdir(buf, 0777);
}

static bool buildWriteFile(const char *dest, const char *rel, const char *data,
                           size_t len) {
  char full[8192];
  snprintf(full, sizeof(full), "%s/%s", dest, rel);
  char dir[8192];
  snprintf(dir, sizeof(dir), "%s", full);
  char *slash = strrchr(dir, '/');
  if (slash && slash != dir) {
    *slash = '\0';
    buildMkdirP(dir);
  }
  FILE *fp = fopen(full, "wb");
  if (!fp) return false;
  size_t written = len ? fwrite(data, 1, len, fp) : 0;
  fclose(fp);
  return written == len;
}

/* Ambil nilai header (case-insensitive) dari headers_buf. */
static bool buildHeaderValue(const char *headers, const char *name, char *out,
                             size_t cap) {
  size_t nlen = strlen(name);
  const char *p = headers;
  while (p && *p) {
    if (!strncasecmp(p, name, nlen) && p[nlen] == ':') {
      p += nlen + 1;
      while (*p == ' ' || *p == '\t') p++;
      size_t n = 0;
      while (p[n] && p[n] != '\r' && p[n] != '\n' && n + 1 < cap) {
        out[n] = p[n];
        n++;
      }
      out[n] = '\0';
      return true;
    }
    const char *nl = strchr(p, '\n');
    if (!nl) break;
    p = nl + 1;
  }
  return false;
}

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} BuildBuf;

static bool buildBufAdd(BuildBuf *b, const char *s, size_t n) {
  if (b->len + n + 1 > b->cap) {
    size_t next = b->cap ? b->cap : 4096;
    while (next < b->len + n + 1) next *= 2;
    char *grown = realloc(b->data, next);
    if (!grown) return false;
    b->data = grown;
    b->cap = next;
  }
  if (n) memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
  return true;
}

/* Tulis ulang href/src absolut → relatif (base) atau absolut (404). */
static char *buildRewriteHtml(const char *html, int len, const char *base) {
  BuildBuf out = {0};
  for (int i = 0; i < len;) {
    int name = 0;
    if (i + 5 <= len && !strncmp(html + i, "href=", 5))
      name = 5;
    else if (i + 4 <= len && !strncmp(html + i, "src=", 4))
      name = 4;
    if (!name) {
      if (!buildBufAdd(&out, html + i, 1)) {
        free(out.data);
        return NULL;
      }
      i++;
      continue;
    }
    if (!buildBufAdd(&out, html + i, (size_t)name)) {
      free(out.data);
      return NULL;
    }
    i += name;
    if (i >= len) break;
    char quote = html[i];
    if (quote != '"' && quote != '\'') {
      if (!buildBufAdd(&out, html + i, 1)) {
        free(out.data);
        return NULL;
      }
      i++;
      continue;
    }
    if (!buildBufAdd(&out, &quote, 1)) {
      free(out.data);
      return NULL;
    }
    i++;
    int start = i;
    while (i < len && html[i] != quote) i++;
    int vlen = i - start;
    const char *v = html + start;
    if (vlen > 0 && v[0] == '/' && (vlen < 2 || v[1] != '/')) {
      if (!buildBufAdd(&out, base, strlen(base)) ||
          !buildBufAdd(&out, v + 1, (size_t)(vlen - 1))) {
        free(out.data);
        return NULL;
      }
    } else if (!buildBufAdd(&out, v, (size_t)vlen)) {
      free(out.data);
      return NULL;
    }
    if (i < len) {
      if (!buildBufAdd(&out, html + i, 1)) {
        free(out.data);
        return NULL;
      }
      i++;
    }
  }
  if (!out.data) {
    out.data = calloc(1, 1);
  }
  return out.data;
}

static void buildCollectLinks(const char *html, int len, BuildPaths *queue) {
  for (int i = 0; i < len;) {
    int name = 0;
    if (i + 5 <= len && !strncmp(html + i, "href=", 5))
      name = 5;
    else if (i + 4 <= len && !strncmp(html + i, "src=", 4))
      name = 4;
    if (!name) {
      i++;
      continue;
    }
    int j = i + name;
    if (j >= len) break;
    char quote = html[j];
    if (quote != '"' && quote != '\'') {
      i = j + 1;
      continue;
    }
    j++;
    int start = j;
    while (j < len && html[j] != quote) j++;
    char path[1024];
    if (buildNormalizeUrlN(html + start, (size_t)(j - start), path, sizeof(path)))
      buildPathsPush(queue, path);
    i = (j < len) ? j + 1 : len;
  }
}

typedef struct {
  int status;
  char location[1024];
  char content_type[128];
  char *body;
  int body_len;
} BuildResponse;

/* Jalankan satu request sintetis lewat dispatcher app. */
static bool buildDispatch(const char *path, BuildResponse *out) {
  memset(out, 0, sizeof(*out));
  char raw[MAX_REQUEST_SIZE];
  int n = snprintf(raw, sizeof(raw),
                   "GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
                   path);
  if (n <= 0 || n >= (int)sizeof(raw)) return false;

  PendingRequest pr;
  memset(&pr, 0, sizeof(pr));
  pr.server_id = appServerId;
  pr.request = raw;
  pr.request_len = n;
  pr.response.headers_buf = malloc(MAX_RESPONSE_SIZE);
  pr.response.body = malloc(MAX_RESPONSE_SIZE);
  if (!pr.response.headers_buf || !pr.response.body) {
    free(pr.response.headers_buf);
    free(pr.response.body);
    return false;
  }
  pr.response.status = 200;
  snprintf(pr.response.status_text, sizeof(pr.response.status_text), "%s",
           httpStatusText(200));
  pr.response.body[0] = '\0';
  pr.response.body_len = 0;
  pr.response.body_cap = MAX_RESPONSE_SIZE;
  snprintf(pr.response.headers_buf, MAX_RESPONSE_SIZE,
           "Content-Type: text/html; charset=utf-8\r\n");
  pr.response.headers_len = (int)strlen(pr.response.headers_buf);

  currentPendingRequest = &pr;
  processRequest(&pr);
  currentPendingRequest = NULL;

  out->status = pr.response.status;
  out->body = pr.response.body;
  out->body_len = pr.response.body_len;
  if (out->body_len < 0) out->body_len = 0;
  out->body[out->body_len] = '\0';
  buildHeaderValue(pr.response.headers_buf, "Location", out->location,
                   sizeof(out->location));
  buildHeaderValue(pr.response.headers_buf, "Content-Type", out->content_type,
                   sizeof(out->content_type));
  free(pr.response.headers_buf);
  return true;
}

bool httpBuildStatic(const char *dest, const char *base404, int *pagesOut,
                     int *assetsOut) {
  if (pagesOut) *pagesOut = 0;
  if (assetsOut) *assetsOut = 0;
  if (!dest || !*dest) return false;
  if (appServerId < 0 || !serverTable[appServerId].is_app) return false;

  BuildPaths queue = {0};
  buildPathsPush(&queue, "/");
  /* Endpoint SEO standar ikut di-emisi bila route tersedia (404 diabaikan). */
  buildPathsPush(&queue, "/robots.txt");
  buildPathsPush(&queue, "/sitemap.xml");

  int pages = 0, assets = 0;
  int head = 0;
  while (head < queue.count) {
    const char *path = queue.items[head++];
    BuildResponse r;
    if (!buildDispatch(path, &r)) continue;

    if (r.status >= 300 && r.status < 400 && r.location[0]) {
      char next[1024];
      if (buildNormalizeUrlN(r.location, strlen(r.location), next, sizeof(next)))
        buildPathsPush(&queue, next);
    } else if (r.status >= 200 && r.status < 300) {
      char rel[1024];
      if (buildOutputPath(path, rel, sizeof(rel))) {
        if (!strncmp(r.content_type, "text/html", 9)) {
          char base[256];
          buildRelBase(rel, base, sizeof(base));
          char *rewritten = buildRewriteHtml(r.body, r.body_len, base);
          if (rewritten) {
            if (buildWriteFile(dest, rel, rewritten, strlen(rewritten))) pages++;
            buildCollectLinks(r.body, r.body_len, &queue);
            free(rewritten);
          }
        } else if (buildWriteFile(dest, rel, r.body, (size_t)r.body_len)) {
          assets++;
        }
      }
    }
    free(r.body);
  }

  /* 404: handler notFound (kalau ada) → dest/404.html. */
  char base[256];
  buildNormalizeBase(base404, base, sizeof(base));
  BuildResponse miss;
  if (buildDispatch("/__rupa_404__", &miss)) {
    if (miss.status == 404 && miss.body_len > 0 &&
        !strncmp(miss.content_type, "text/html", 9)) {
      char *rewritten = buildRewriteHtml(miss.body, miss.body_len, base);
      if (rewritten) {
        buildWriteFile(dest, "404.html", rewritten, strlen(rewritten));
        free(rewritten);
      }
    }
    free(miss.body);
  }

  buildPathsFree(&queue);
  if (pagesOut) *pagesOut = pages;
  if (assetsOut) *assetsOut = assets;
  return true;
}

/* ==================== http.server(port, handler) ==================== */
InterpreterResult httpServer(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc < 1 || argv[0].type != VALUE_NUMBER)
    return resultFlow(FLOW_ERROR, valueString("http.server() expects a port number"));

  int port = (int)argv[0].as.number;
  if (port < 1 || port > 65535) return resultFlow(FLOW_ERROR, valueString("Invalid port number"));

  pthread_mutex_lock(&serverMutex);
  if (serverCount >= MAX_SERVERS) {
    pthread_mutex_unlock(&serverMutex);
    return resultFlow(FLOW_ERROR, valueString("Too many servers"));
  }

  int id = serverCount++;
  ServerEntry *server = &serverTable[id];
  server->port = port;
  server->running = true;
  server->has_handler = false;
  server->is_app = false;
  server->bound = false;
  server->server_fd = -1;

  if (argc >= 2 && (argv[1].type == VALUE_NATIVE_FUNCTION || argv[1].type == VALUE_FUNCTION)) {
    server->handler = argv[1];
    server->has_handler = true;
  }

  pthread_mutex_unlock(&serverMutex);

  /* Initialize pending queue slots */
  for (int i = 0; i < MAX_PENDING; i++) {
    memset(&pendingQueue[i], 0, sizeof(PendingRequest));
    pthread_mutex_init(&pendingQueue[i].mutex, NULL);
    pthread_cond_init(&pendingQueue[i].response_cond, NULL);
  }

  if (pthread_create(&server->thread, NULL, serverThread, (void *)(intptr_t)id) != 0) {
    return resultFlow(FLOW_ERROR, valueString("Failed to start server thread"));
  }
  server->thread_started = true;

  /* The server thread owns request processing. Do not enter a blocking
   * event loop here: callers must be able to continue to thread.sleep(),
   * http.stop(), and other Rupa statements after server creation. */
  return resultNormal(valueNumber(id));
}

/* ==================== http.stop(handle) ==================== */
InterpreterResult httpStop(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc < 1 || argv[0].type != VALUE_NUMBER)
    return resultFlow(FLOW_ERROR, valueString("http.stop() expects a server handle"));

  int id = (int)argv[0].as.number;
  pthread_mutex_lock(&serverMutex);
  if (id < 0 || id >= serverCount) {
    pthread_mutex_unlock(&serverMutex);
    return resultFlow(FLOW_ERROR, valueString("Invalid server handle"));
  }
  ServerEntry *server = &serverTable[id];
  server->running = false;
  pthread_mutex_unlock(&serverMutex);

  /* Signal server thread to stop */
  shutdown(server->server_fd, SHUT_RDWR);
  close(server->server_fd);

  pthread_join(server->thread, NULL);

  /* Cleanup pending queue */
  for (int i = 0; i < MAX_PENDING; i++) {
    pthread_mutex_destroy(&pendingQueue[i].mutex);
    pthread_cond_destroy(&pendingQueue[i].response_cond);
  }

  return resultNormal(valueNull());
}

/* ==================== app.listen(port, log?) ==================== */

static bool serverInitPendingQueue(void) {
  for (int i = 0; i < MAX_PENDING; i++) {
    memset(&pendingQueue[i], 0, sizeof(PendingRequest));
    pthread_mutex_init(&pendingQueue[i].mutex, NULL);
    pthread_cond_init(&pendingQueue[i].response_cond, NULL);
  }
  pendingQueueReady = true;
  return true;
}

/* Bind + listen di thread pemanggil (errno dipertahankan: close() bisa
 * menimpanya), lalu loop accept di thread server. Fungsi ini MEMBLOKIR
 * seperti Node: selesai hanya bila server berhenti. */
static InterpreterResult appListen(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (appServerId < 0)
    return resultFlow(FLOW_ERROR,
                      valueString("app.listen() butuh http.createServer() lebih dulu"));
  if (argc < 1 || argv[0].type != VALUE_NUMBER)
    return resultFlow(FLOW_ERROR, valueString("app.listen(port, log?) expects a port number"));

  int port = (int)argv[0].as.number;
  if (port < 1 || port > 65535)
    return resultFlow(FLOW_ERROR, valueString("Invalid port number"));

  ServerEntry *server = &serverTable[appServerId];

  /* Mode build statis: jangan bind/thread. Route table sudah cukup —
   * httpBuildStatic() memutar request sintetis lewat processRequest. */
  if (appBuildMode) {
    server->port = port;
    server->is_app = true;
    server->running = false;
    server->bound = false;
    return resultNormal(valueNumber(appServerId));
  }

  if (server->running)
    return resultFlow(FLOW_ERROR, valueString("app sudah listen — server masih berjalan"));

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return resultFlow(FLOW_ERROR, valueString("app.listen: socket creation failed"));

  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = INADDR_ANY;
  addr.sin_port = htons((unsigned short)port);

  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    int err = errno;
    close(fd);
    char msg[256];
    snprintf(msg, sizeof(msg), "app.listen(%d) bind gagal: %s", port, strerror(err));
    return resultFlow(FLOW_ERROR, valueString(msg));
  }
  if (listen(fd, 128) < 0) {
    int err = errno;
    close(fd);
    char msg[256];
    snprintf(msg, sizeof(msg), "app.listen(%d) listen gagal: %s", port, strerror(err));
    return resultFlow(FLOW_ERROR, valueString(msg));
  }

  server->server_fd = fd;
  server->port = port;
  server->running = true;
  server->bound = true;
  server->is_app = true;
  serverInitPendingQueue();

  if (pthread_create(&server->thread, NULL, serverThread, (void *)(intptr_t)appServerId) != 0) {
    close(fd);
    server->server_fd = -1;
    server->running = false;
    return resultFlow(FLOW_ERROR, valueString("Failed to start server thread"));
  }
  server->thread_started = true;

  /* Log siap (argumen ke-2): string dicetak, fungsi dipanggil tanpa argumen. */
  if (argc >= 2) {
    if (argv[1].type == VALUE_STRING && argv[1].as.string) {
      printf("%s\n", argv[1].as.string);
      fflush(stdout);
    } else if (argv[1].type == VALUE_FUNCTION || argv[1].type == VALUE_NATIVE_FUNCTION) {
      httpCallHandler(argv[1], valueNull(), valueNull());
    } else if (argv[1].type != VALUE_NULL) {
      return resultFlow(FLOW_ERROR,
                        valueString("app.listen(port, log): log harus string atau fungsi"));
    }
  }

  /* Blokir sampai server berhenti — pengganti thread.sleep() di script.
   * Runner dev mematikan mode blokir supaya serve.c bisa watch/reload. */
  if (appListenBlocking) pthread_join(server->thread, NULL);
  return resultNormal(valueNumber(appServerId));
}

/* ==================== server default (tanpa serve.rp) ==================== */

/* Auto reload browser untuk `rupa go dev` (server default). Halaman di-parse
 * ulang tiap request, tapi browser tidak tahu kapan harus refresh. Solusi:
 * sisipkan script kecil yang mem-polling `/__rupa/dev` (stamp dari mtime
 * file sumber). Stamp berubah = reload halaman. Nonaktif saat hot.reload
 * false atau `rupa go build` (build statis tidak menyertakan script). */
static bool devReloadEnabled = false;

/* Ekstensi file yang ikut menentukan stamp. */
static bool httpDevWatchable(const char *name) {
  static const char *exts[] = {".rp", ".rpx", ".css", ".js", ".mjs", ".html", ".htm"};
  const char *ext = strrchr(name, '.');
  if (!ext) return false;
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    if (!strcasecmp(ext, exts[i])) return true;
  }
  return false;
}

static unsigned long long httpDevHashStr(unsigned long long h, const char *s) {
  while (*s) {
    h ^= (unsigned char)*s++;
    h *= 1099511628211ULL;
  }
  return h;
}

/* Gabungkan (path, mtime, size) satu file ke *acc. XOR membuat hasil tidak
 * bergantung urutan readdir. */
static void httpDevStampFile(const char *full, const struct stat *st,
                             unsigned long long *acc) {
  unsigned long long h = 1469598103934665603ULL;
  h = httpDevHashStr(h, full);
  char meta[64];
  snprintf(meta, sizeof(meta), "|%llu|%llu",
           (unsigned long long)(long long)st->st_mtime,
           (unsigned long long)(long long)st->st_size);
  h = httpDevHashStr(h, meta);
  *acc ^= h;
}

/* Jalan rekursif root project (depth maks 12). Folder hidden dan hasil build
 * (`dist`, `build`, `node_modules`, `vendor`, `target`) dilewati. */
static void httpDevStampDir(const char *dir, unsigned long long *acc, int depth) {
  if (depth > 12) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    const char *name = ent->d_name;
    if (name[0] == '.') continue;
    char full[PATH_MAX];
    int n = snprintf(full, sizeof(full), "%s/%s", dir, name);
    if (n < 0 || n >= (int)sizeof(full)) continue;
    struct stat st;
    if (stat(full, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      if (!strcmp(name, "dist") || !strcmp(name, "build") ||
          !strcmp(name, "node_modules") || !strcmp(name, "vendor") ||
          !strcmp(name, "target"))
        continue;
      httpDevStampDir(full, acc, depth + 1);
    } else if (S_ISREG(st.st_mode) && httpDevWatchable(name)) {
      httpDevStampFile(full, &st, acc);
    }
  }
  closedir(d);
}

static unsigned long long httpDevStamp(const char *root) {
  unsigned long long acc = 0;
  httpDevStampDir((root && *root) ? root : ".", &acc, 0);
  return acc;
}

/* Root wasm (`dist/`) sudah punya watcher sendiri (rebuild + reload lewat
 * manifest.json), jadi stamp watcher tidak dipasang di sana. */
static bool httpDevHasWasmManifest(const char *root) {
  char path[PATH_MAX];
  int n = snprintf(path, sizeof(path), "%s/manifest.json",
                   (root && *root) ? root : ".");
  return n > 0 && n < (int)sizeof(path) && access(path, F_OK) == 0;
}

/* Watcher dev default: bandingkan stamp tiap 400 ms dan cetak satu baris saat
 * file sumber berubah. Halaman sendiri di-parse ulang tiap request; browser
 * reload lewat script `/__rupa/dev`. */
typedef struct {
  char root[PATH_MAX];
} HttpDevWatchArgs;

static void *httpDevWatchThread(void *arg) {
  HttpDevWatchArgs *a = (HttpDevWatchArgs *)arg;
  unsigned long long last = httpDevStamp(a->root);
  for (;;) {
    usleep(400000);
    unsigned long long now = httpDevStamp(a->root);
    if (now == last) continue;
    last = now;
    printf("watch: perubahan file terdeteksi — halaman di-parse ulang, "
           "browser reload otomatis\n");
    fflush(stdout);
  }
  free(a);
  return NULL;
}

/* Pencarian case-insensitive tanpa strcasestr (bawaan GNU saja). */
static const char *httpDevFindCI(const char *hay, const char *needle) {
  size_t nlen = strlen(needle);
  if (!nlen) return hay;
  for (const char *p = hay; *p; p++) {
    if (!strncasecmp(p, needle, nlen)) return p;
  }
  return NULL;
}

/* Sisipkan script polling sebelum `</body>` (atau di akhir dokumen). */
static void httpDevInjectReload(HttpResponse *res) {
  if (!devReloadEnabled || !res || res->status != 200) return;
  if (!res->body || res->body_len <= 0 || !res->headers_buf) return;
  if (!httpDevFindCI(res->headers_buf, "Content-Type: text/html")) return;
  /* Halaman wasm memakai reload sendiri lewat manifest.json. */
  if (strstr(res->body, "rupa-host.js")) return;
  if (strstr(res->body, "__rupa/dev")) return;

  static const char *script =
      "<script>(function(){var s=null;function p(){fetch(\"/__rupa/dev\","
      "{cache:\"no-store\"}).then(function(r){return r.text()})"
      ".then(function(t){t=t.trim();if(!s){s=t;return}"
      "if(t!==s)location.reload()}).catch(function(){})}"
      "setInterval(p,1000)})()</script>\n";
  size_t slen = strlen(script);
  const char *at = httpDevFindCI(res->body, "</body>");
  size_t pos = at ? (size_t)(at - res->body) : (size_t)res->body_len;
  if (!httpBodyReserve(res, (size_t)res->body_len + slen + 1)) return;
  memmove(res->body + pos + slen, res->body + pos,
          (size_t)res->body_len - pos + 1);
  memcpy(res->body + pos, script, slen);
  res->body_len += (int)slen;

  /* Halaman dev tidak boleh di-cache supaya reload langsung terlihat. */
  if (!httpDevFindCI(res->headers_buf, "Cache-Control:")) {
    int room = MAX_RESPONSE_SIZE - res->headers_len;
    if (room > 0) {
      int w = snprintf(res->headers_buf + res->headers_len, (size_t)room,
                       "Cache-Control: no-store\r\n");
      if (w > 0 && w < room) res->headers_len += w;
    }
  }
}

/* Siapkan app server default: `/` → entry app/main.rp atau main.rp, path
 * lain → app/<path>.rp, lalu fallback file statis di akar project. Dipakai
 * bersama oleh `rupa go dev` (listen + hot reload) dan `rupa go build`
 * (crawl route lalu emisi statis), supaya keduanya menyajikan halaman yang
 * sama. Return false bila server app gagal dibuat. */
static bool httpSetupDefaultApp(const char *entry, const char *root) {
  InterpreterResult created = httpCreateServer(0, NULL, NULL, NULL);
  (void)created;
  if (appServerId < 0) return false;

  serverTable[appServerId].default_dev = true;
  if (entry && *entry)
    snprintf(serverTable[appServerId].default_entry,
             sizeof(serverTable[appServerId].default_entry), "%s", entry);

  const char *serveRoot = (root && *root) ? root : ".";
  snprintf(serverTable[appServerId].default_root,
           sizeof(serverTable[appServerId].default_root), "%s", serveRoot);
  pageSetRoot(serveRoot);

  /* Fallback statis: /path → <root>/path (seperti python3 -m http.server),
   * termasuk / → index.html bila tidak ada halaman app. */
  if (staticMountCount < MAX_STATIC_MOUNTS) {
    HttpStaticMount *m = &staticMounts[staticMountCount];
    snprintf(m->prefix, sizeof(m->prefix), "/");
    snprintf(m->dir, sizeof(m->dir), "%s", serveRoot);
    size_t dlen = strlen(m->dir);
    while (dlen > 1 && m->dir[dlen - 1] == '/')
      m->dir[--dlen] = '\0';
    m->used = true;
    staticMountCount++;
  }
  return true;
}

/* `rupa go dev` tanpa serve.rp: satu app server yang melayani halaman
 * otomatis dan fallback statis. Halaman dijalankan ulang tiap request, jadi
 * perubahan source/komponen langsung terlihat (hot reload).
 * Memblokir sampai proses berhenti. */
int httpRunDefaultDev(const char *entry, const char *root, int port, bool hotReload) {
  if (port <= 0 || port > 65535) port = 8000;

  if (!httpSetupDefaultApp(entry, root)) {
    fprintf(stderr, "rupa go: default dev server gagal dibuat\n");
    return 1;
  }

  devReloadEnabled = hotReload;

  printf("serve: http://127.0.0.1:%d (dev server default — %s)\n", port,
         (entry && *entry) ? entry : "static files");
  printf("serve: hot reload %s — halaman di-parse ulang tiap request, "
         "Ctrl+C untuk berhenti\n",
         hotReload ? "aktif" : "nonaktif");

  /* Watcher file: log perubahan + penanda reload di terminal. */
  if (hotReload && !httpDevHasWasmManifest(root)) {
    HttpDevWatchArgs *args = malloc(sizeof(*args));
    pthread_t thread;
    if (args) {
      snprintf(args->root, sizeof(args->root), "%s", (root && *root) ? root : ".");
      if (pthread_create(&thread, NULL, httpDevWatchThread, args) == 0) {
        pthread_detach(thread);
        printf("watch: aktif — memantau .rp/.rpx/.css/.js/.html tiap 400 ms, "
               "browser reload otomatis\n");
      } else {
        free(args);
      }
    }
  }
  fflush(stdout);

  RuntimeValue portArg = valueNumber(port);
  InterpreterResult r = appListen(1, &portArg, NULL, NULL);
  return r.flow == FLOW_ERROR ? 1 : 0;
}

/* `rupa go build` tanpa serve.rp app/build.rp: crawl halaman dari server
 * default yang sama dengan `rupa go dev`, lalu tulis HTML/aset ke `dest`.
 * Tidak pernah membuka listener. */
int httpRunDefaultBuild(const char *entry, const char *root, const char *dest,
                        const char *base, int *pagesOut, int *assetsOut) {
  if (!httpSetupDefaultApp(entry, root)) {
    fprintf(stderr, "rupa go: default build gagal dibuat\n");
    return 1;
  }

  httpSetBuildMode(true);
  int pages = 0, assets = 0;
  bool ok = httpBuildStatic(dest, base, &pages, &assets);
  httpSetBuildMode(false);
  if (!ok) {
    fprintf(stderr, "build: emisi statis gagal\n");
    return 1;
  }
  printf("build: %d halaman, %d aset → %s\n", pages, assets, dest);
  if (pagesOut) *pagesOut = pages;
  if (assetsOut) *assetsOut = assets;
  return 0;
}

/* ==================== app.get/post/put/patch/delete/head/options ===== */

static InterpreterResult appRegisterRoute(int argc, RuntimeValue *argv, const char *method,
                                          Error *error) {
  (void)error;
  if (appServerId < 0)
    return resultFlow(FLOW_ERROR,
                      valueString("route butuh http.createServer() lebih dulu"));
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return resultFlow(FLOW_ERROR, valueString("route path harus string"));
  if (argv[0].as.string[0] != '/')
    return resultFlow(FLOW_ERROR, valueString("route path harus diawali '/'"));

  /* Handler opsional: fungsi, string controller (`Login`,
   * `Login.handlerSubmit`), atau `_`/kosong = halaman otomatis. */
  RuntimeValue handler = valueNull();
  if (argc >= 2) {
    if (argv[1].type == VALUE_FUNCTION || argv[1].type == VALUE_NATIVE_FUNCTION)
      handler = argv[1];
    else if (argv[1].type == VALUE_STRING && argv[1].as.string && argv[1].as.string[0])
      handler = argv[1];
    else if (argv[1].type != VALUE_NULL)
      return resultFlow(
          FLOW_ERROR,
          valueString("route handler harus fungsi, string, `_`, atau tidak diisi"));
  }

  if (routeAdd(method, argv[0].as.string, handler) < 0)
    return resultFlow(FLOW_ERROR, valueString("terlalu banyak route (maks 48)"));
  return resultNormal(valueNull());
}

static InterpreterResult appGet(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "GET", error);
}
static InterpreterResult appPost(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "POST", error);
}
static InterpreterResult appPut(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "PUT", error);
}
static InterpreterResult appPatch(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "PATCH", error);
}
static InterpreterResult appDelete(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "DELETE", error);
}
static InterpreterResult appHead(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "HEAD", error);
}
static InterpreterResult appOptions(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  return appRegisterRoute(argc, argv, "OPTIONS", error);
}

/* app.log(msg) — cetak satu baris log server (string atau nilai lain). */
static InterpreterResult appLog(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (argc < 1 || argv[0].type == VALUE_NULL) {
    printf("\n");
    fflush(stdout);
    return resultNormal(valueNull());
  }
  if (argv[0].type == VALUE_STRING && argv[0].as.string)
    printf("%s\n", argv[0].as.string);
  else if (argv[0].type == VALUE_NUMBER)
    printf("%lld\n", argv[0].as.number);
  else if (argv[0].type == VALUE_BOOLEAN)
    printf("%s\n", argv[0].as.boolean ? "true" : "false");
  else
    printf("\n");
  fflush(stdout);
  return resultNormal(valueNull());
}

/* app.static(prefix, dir) — layani file di bawah URL prefix dari dir. */
static InterpreterResult appStatic(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                   Error *error) {
  (void)env;
  (void)error;
  if (appServerId < 0)
    return resultFlow(FLOW_ERROR,
                      valueString("app.static() butuh http.createServer() lebih dulu"));
  if (argc < 2 || argv[0].type != VALUE_STRING || !argv[0].as.string ||
      argv[1].type != VALUE_STRING || !argv[1].as.string)
    return resultFlow(FLOW_ERROR, valueString("app.static(prefix, dir) expects two strings"));
  if (argv[0].as.string[0] != '/')
    return resultFlow(FLOW_ERROR, valueString("app.static prefix harus diawali '/'"));
  if (staticMountCount >= MAX_STATIC_MOUNTS)
    return resultFlow(FLOW_ERROR, valueString("terlalu banyak app.static (maks 8)"));

  HttpStaticMount *m = &staticMounts[staticMountCount];
  snprintf(m->prefix, sizeof(m->prefix), "%s", argv[0].as.string);
  size_t plen = strlen(m->prefix);
  while (plen > 1 && m->prefix[plen - 1] == '/')
    m->prefix[--plen] = '\0';
  snprintf(m->dir, sizeof(m->dir), "%s", argv[1].as.string);
  size_t dlen = strlen(m->dir);
  while (dlen > 1 && m->dir[dlen - 1] == '/')
    m->dir[--dlen] = '\0';
  if (m->dir[0] == '\0')
    return resultFlow(FLOW_ERROR, valueString("app.static dir tidak boleh kosong"));
  m->used = true;
  staticMountCount++;
  return resultNormal(valueNull());
}

/* app.notFound(handler) — handler 404 kustom; `app.notFound(null)` clear. */
static InterpreterResult appNotFound(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                     Error *error) {
  (void)env;
  (void)error;
  if (appServerId < 0)
    return resultFlow(FLOW_ERROR,
                      valueString("app.notFound() butuh http.createServer() lebih dulu"));
  if (argc < 1 || argv[0].type == VALUE_NULL) {
    hasNotFoundHandler = false;
    notFoundHandler = valueNull();
    return resultNormal(valueNull());
  }
  if (argv[0].type != VALUE_FUNCTION && argv[0].type != VALUE_NATIVE_FUNCTION)
    return resultFlow(FLOW_ERROR, valueString("app.notFound(handler) expects a function"));
  notFoundHandler = argv[0];
  hasNotFoundHandler = true;
  return resultNormal(valueNull());
}

/* ==================== http.createServer([listener]) ==================== */

InterpreterResult httpCreateServer(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  if (appServerId >= 0)
    return resultFlow(FLOW_ERROR,
                      valueString("http.createServer() hanya sekali per proses"));

  pthread_mutex_lock(&serverMutex);
  if (serverCount >= MAX_SERVERS) {
    pthread_mutex_unlock(&serverMutex);
    return resultFlow(FLOW_ERROR, valueString("Too many servers"));
  }
  int id = serverCount++;
  ServerEntry *server = &serverTable[id];
  memset(server, 0, sizeof(*server));
  server->server_fd = -1;
  server->running = false;
  server->has_handler = false;
  server->is_app = true;
  if (argc >= 1 && (argv[0].type == VALUE_FUNCTION || argv[0].type == VALUE_NATIVE_FUNCTION)) {
    server->handler = argv[0];
    server->has_handler = true;
  }
  pthread_mutex_unlock(&serverMutex);
  appServerId = id;

  RuntimeValue app = valueObject(NULL);
  valueObjectSet(&app, "__app", valueNumber(id));
  valueObjectSet(&app, "get", valueNativeFunction("get", appGet, 1));
  valueObjectSet(&app, "post", valueNativeFunction("post", appPost, 1));
  valueObjectSet(&app, "put", valueNativeFunction("put", appPut, 1));
  valueObjectSet(&app, "patch", valueNativeFunction("patch", appPatch, 1));
  valueObjectSet(&app, "delete", valueNativeFunction("delete", appDelete, 1));
  valueObjectSet(&app, "head", valueNativeFunction("head", appHead, 1));
  valueObjectSet(&app, "options", valueNativeFunction("options", appOptions, 1));
  valueObjectSet(&app, "static", valueNativeFunction("static", appStatic, 2));
  valueObjectSet(&app, "notFound", valueNativeFunction("notFound", appNotFound, 1));
  valueObjectSet(&app, "listen", valueNativeFunction("listen", appListen, 1));
  valueObjectSet(&app, "log", valueNativeFunction("log", appLog, 1));
  return resultNormal(app);
}

/* ==================== Header validation (Node validateHeader*) ======= */

/* Token RFC 7230: tidak boleh ada control/space/pemisah. */
static bool headerNameValid(const char *name) {
  if (!name || !*name) return false;
  static const char *separators = "()<>@,;:\\\"/[]?={} \t";
  for (const char *p = name; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c <= 32 || c >= 127 || strchr(separators, (char)c)) return false;
  }
  return true;
}

/* Nilai header: tanpa CR/LF (cegah response splitting). */
static bool headerValueValid(const char *value) {
  if (!value) return true;
  for (const char *p = value; *p; p++)
    if (*p == '\r' || *p == '\n') return false;
  return true;
}

InterpreterResult httpValidateHeaderName(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                        Error *error) {
  (void)env;
  (void)error;
  if (argc < 1 || argv[0].type != VALUE_STRING) return resultNormal(valueBoolean(false));
  return resultNormal(valueBoolean(headerNameValid(argv[0].as.string)));
}

InterpreterResult httpValidateHeaderValue(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                          Error *error) {
  (void)env;
  (void)error;
  if (argc < 2 || argv[1].type != VALUE_STRING) return resultNormal(valueBoolean(false));
  return resultNormal(
      valueBoolean(headerNameValid(argv[0].type == VALUE_STRING ? argv[0].as.string : NULL) &&
                   headerValueValid(argv[1].as.string)));
}
