#include <bade.h>

#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ==========================================================================
 * sqlite — driver SQLite native.
 *
 * Modul ini adalah backend nyata untuk `db.open("sqlite://...")`. API
 * sengaja stateless per panggilan: setiap exec/query/ping membuka file
 * lalu menutupnya lagi. Untuk aplikasi halaman/dev server itu cukup dan
 * tidak menyimpan handle lintas request (yang bisa basi setelah file
 * database diganti). Paket `rupamod/database` membungkusnya menjadi
 * method pada object koneksi:
 *
 *   c = db.open("sqlite://data/app.db")
 *   c.exec("CREATE TABLE ...")
 *   c.query("SELECT * FROM todos WHERE id > ?", [0])
 *   c.ping()
 *
 * Semua mengembalikan object { ok, ... } dan tidak pernah melempar
 * exception — kegagalan SQL dilaporkan lewat field `error`.
 * ========================================================================== */

static void sqliteMkdirParents(const char *path) {
  char tmp[1024];
  if (!path || strlen(path) >= sizeof(tmp)) return;
  snprintf(tmp, sizeof(tmp), "%s", path);

  /* Buat direktori induk saja: path terakhir adalah file database. */
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(tmp, 0755);
      *p = '/';
    }
  }
}

static sqlite3 *sqliteOpenPath(const char *path, char *err, size_t errcap) {
  if (!path || !*path) {
    if (err) snprintf(err, errcap, "sqlite path is empty");
    return NULL;
  }

  sqliteMkdirParents(path);

  sqlite3 *db = NULL;
  int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
  if (rc != SQLITE_OK) {
    if (err) snprintf(err, errcap, "%s", db ? sqlite3_errmsg(db) : "unable to open database");
    if (db) sqlite3_close(db);
    return NULL;
  }

  /* Hindari SQLITE_BUSY sesaat saat dev server menerima request paralel. */
  sqlite3_busy_timeout(db, 3000);
  return db;
}

static bool sqliteArgString(const RuntimeValue *argv, int argc, int index, const char **out) {
  if (!argv || index >= argc || argv[index].type != VALUE_STRING ||
      !argv[index].as.string)
    return false;
  *out = argv[index].as.string;
  return true;
}

static RuntimeValue sqliteErrorResult(const char *message) {
  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "ok", valueBoolean(false));
  valueObjectSet(&obj, "error", valueString(message ? message : "sqlite error"));
  return obj;
}

static void sqliteBindParams(sqlite3_stmt *stmt, RuntimeValue params) {
  if (!stmt || params.type != VALUE_ARRAY) return;

  int n = params.as.array.length;
  for (int i = 0; i < n; i++) {
    RuntimeValue v = params.as.array.items[i];
    int index = i + 1;
    switch (v.type) {
      case VALUE_NULL:
        sqlite3_bind_null(stmt, index);
        break;
      case VALUE_NUMBER:
        sqlite3_bind_int64(stmt, index, v.as.number);
        break;
      case VALUE_DECIMAL:
        sqlite3_bind_double(stmt, index, v.as.decimal);
        break;
      case VALUE_BOOLEAN:
        sqlite3_bind_int(stmt, index, v.as.boolean ? 1 : 0);
        break;
      case VALUE_STRING:
        sqlite3_bind_text(stmt, index, v.as.string ? v.as.string : "", -1,
                          SQLITE_TRANSIENT);
        break;
      default:
        /* Tipe lain diperlakukan sebagai NULL; aplikasi sebaiknya
         * mengirim string/angka eksplisit. */
        sqlite3_bind_null(stmt, index);
        break;
    }
  }
}

static RuntimeValue sqliteColumnValue(sqlite3_stmt *stmt, int column) {
  switch (sqlite3_column_type(stmt, column)) {
    case SQLITE_INTEGER:
      return valueNumber(sqlite3_column_int64(stmt, column));
    case SQLITE_FLOAT:
      return valueDecimal(sqlite3_column_double(stmt, column));
    case SQLITE_NULL:
      return valueNull();
    case SQLITE_BLOB: {
      const void *blob = sqlite3_column_blob(stmt, column);
      int n = sqlite3_column_bytes(stmt, column);
      if (!blob || n <= 0) return valueString("");
      char *copy = gccalloc((size_t)n + 1, 1);
      if (!copy) return valueString("");
      memcpy(copy, blob, (size_t)n);
      copy[n] = '\0';
      return valueString(copy);
    }
    case SQLITE_TEXT:
    default: {
      const unsigned char *text = sqlite3_column_text(stmt, column);
      return valueString(text ? (const char *)text : "");
    }
  }
}

/* exec(path, sql, params?) — jalankan satu atau beberapa statement tanpa
 * hasil. Parameter `?` di-bind dari array params. */
static InterpreterResult sqliteExecNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                          Error *error) {
  (void)env;
  (void)error;

  const char *path = NULL;
  const char *sql = NULL;
  if (!sqliteArgString(argv, argc, 0, &path) || !sqliteArgString(argv, argc, 1, &sql))
    return resultNormal(sqliteErrorResult("exec(path, sql, params?) expects strings"));

  char errbuf[512] = {0};
  sqlite3 *db = sqliteOpenPath(path, errbuf, sizeof(errbuf));
  if (!db) return resultNormal(sqliteErrorResult(errbuf));

  RuntimeValue params = argc >= 3 ? argv[2] : valueNull();
  bool ok = true;
  long long changes = 0;
  long long lastId = 0;

  const char *tail = sql;
  while (tail && *tail) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, tail, -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
      snprintf(errbuf, sizeof(errbuf), "%s", sqlite3_errmsg(db));
      ok = false;
      break;
    }
    if (!stmt) continue; /* whitespace/komentar saja */

    sqliteBindParams(stmt, params);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
      snprintf(errbuf, sizeof(errbuf), "%s", sqlite3_errmsg(db));
      ok = false;
    } else {
      changes = sqlite3_changes(db);
      lastId = sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(stmt);
    if (!ok) break;

    /* Parameter hanya untuk statement pertama; sisanya dianggap
     * statement tanpa parameter (mis. "CREATE ...; INSERT ..."). */
    params = valueNull();
  }

  sqlite3_close(db);

  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "ok", valueBoolean(ok));
  valueObjectSet(&obj, "changes", valueNumber(changes));
  valueObjectSet(&obj, "lastId", valueNumber(lastId));
  valueObjectSet(&obj, "error", ok ? valueNull() : valueString(errbuf));
  return resultNormal(obj);
}

/* query(path, sql, params?) — kembalikan { ok, rows, error }. Tiap row
 * adalah object dengan nama kolom sebagai key. */
static InterpreterResult sqliteQueryNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                           Error *error) {
  (void)env;
  (void)error;

  const char *path = NULL;
  const char *sql = NULL;
  if (!sqliteArgString(argv, argc, 0, &path) || !sqliteArgString(argv, argc, 1, &sql))
    return resultNormal(sqliteErrorResult("query(path, sql, params?) expects strings"));

  char errbuf[512] = {0};
  sqlite3 *db = sqliteOpenPath(path, errbuf, sizeof(errbuf));
  if (!db) return resultNormal(sqliteErrorResult(errbuf));

  RuntimeValue params = argc >= 3 ? argv[2] : valueNull();
  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
  if (rc != SQLITE_OK) {
    snprintf(errbuf, sizeof(errbuf), "%s", sqlite3_errmsg(db));
    sqlite3_close(db);
    return resultNormal(sqliteErrorResult(errbuf));
  }

  sqliteBindParams(stmt, params);

  int capacity = 16;
  int count = 0;
  RuntimeValue *rows = gccalloc((size_t)capacity, sizeof(*rows));
  int columns = sqlite3_column_count(stmt);
  bool ok = true;

  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    if (!rows) {
      ok = false;
      snprintf(errbuf, sizeof(errbuf), "out of memory");
      break;
    }
    if (count == capacity) {
      capacity *= 2;
      RuntimeValue *grown = gcrealloc(rows, (size_t)capacity * sizeof(*rows));
      if (!grown) {
        ok = false;
        snprintf(errbuf, sizeof(errbuf), "out of memory");
        break;
      }
      rows = grown;
    }

    RuntimeValue row = valueObject(NULL);
    for (int i = 0; i < columns; i++) {
      const char *name = sqlite3_column_name(stmt, i);
      valueObjectSet(&row, name ? name : "column", sqliteColumnValue(stmt, i));
    }
    rows[count++] = row;
  }

  if (rc != SQLITE_DONE && ok) {
    snprintf(errbuf, sizeof(errbuf), "%s", sqlite3_errmsg(db));
    ok = false;
  }

  sqlite3_finalize(stmt);
  sqlite3_close(db);

  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "ok", valueBoolean(ok));
  valueObjectSet(&obj, "rows", valueArray(rows, count));
  valueObjectSet(&obj, "error", ok ? valueNull() : valueString(errbuf));
  return resultNormal(obj);
}

/* ping(path) — buka file dan jalankan SELECT 1 tanpa tabel. */
static InterpreterResult sqlitePingNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                          Error *error) {
  (void)env;
  (void)error;

  const char *path = NULL;
  if (!sqliteArgString(argv, argc, 0, &path))
    return resultNormal(sqliteErrorResult("ping(path) expects a string"));

  char errbuf[512] = {0};
  sqlite3 *db = sqliteOpenPath(path, errbuf, sizeof(errbuf));
  if (!db) return resultNormal(sqliteErrorResult(errbuf));

  int rc = sqlite3_exec(db, "SELECT 1;", NULL, NULL, NULL);
  if (rc != SQLITE_OK) snprintf(errbuf, sizeof(errbuf), "%s", sqlite3_errmsg(db));
  sqlite3_close(db);

  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "ok", valueBoolean(rc == SQLITE_OK));
  valueObjectSet(&obj, "error", rc == SQLITE_OK ? valueNull() : valueString(errbuf));
  return resultNormal(obj);
}

static void sqliteAddEntry(struct RuntimeObjectEntry **head, const char *name, NativeFn fn,
                           int paramCount) {
  struct RuntimeObjectEntry *entry = gccalloc(1, sizeof(*entry));
  if (!entry) return;
  entry->key = gcstrdup(name);
  entry->value = valueNativeFunction(name, fn, paramCount);
  entry->next = *head;
  *head = entry;
}

/* Ikat path database sebagai receiver native function. Saat dipanggil
 * sebagai method (`c.exec(sql)`), interpreter menambahkan receiver di
 * argv[0] sehingga signature native tetap (path, sql, params?).
 * RuntimeNativeFunction dibuat baru per koneksi — receiver tidak boleh
 * menunjuk ke fungsi modul bersama. */
static RuntimeValue sqliteBoundFn(const char *name, NativeFn fn, int paramCount,
                                  RuntimeValue receiver) {
  RuntimeValue value = valueNativeFunction(name, fn, paramCount);
  if (value.type == VALUE_NATIVE_FUNCTION && value.as.nativeFunc) {
    value.as.nativeFunc->hasReceiver = true;
    value.as.nativeFunc->receiver = gcmall(sizeof(RuntimeValue));
    if (value.as.nativeFunc->receiver) *value.as.nativeFunc->receiver = receiver;
  }
  return value;
}

/* connect(path) — object koneksi siap pakai dengan method terikat file. */
static InterpreterResult sqliteConnectNative(int argc, RuntimeValue *argv, RuntimeEnv *env,
                                             Error *error) {
  (void)env;
  (void)error;

  const char *path = NULL;
  if (!sqliteArgString(argv, argc, 0, &path))
    return resultNormal(sqliteErrorResult("connect(path) expects a string"));

  RuntimeValue file = valueString(path);
  RuntimeValue conn = valueObject(NULL);
  valueObjectSet(&conn, "ok", valueBoolean(true));
  valueObjectSet(&conn, "file", file);
  valueObjectSet(&conn, "exec", sqliteBoundFn("exec", sqliteExecNative, 2, file));
  valueObjectSet(&conn, "query", sqliteBoundFn("query", sqliteQueryNative, 2, file));
  valueObjectSet(&conn, "ping", sqliteBoundFn("ping", sqlitePingNative, 1, file));
  return resultNormal(conn);
}

InterpreterResult stdSqliteInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  struct RuntimeObjectEntry *entries = NULL;
  sqliteAddEntry(&entries, "connect", sqliteConnectNative, 1);
  sqliteAddEntry(&entries, "exec", sqliteExecNative, 2);
  sqliteAddEntry(&entries, "query", sqliteQueryNative, 2);
  sqliteAddEntry(&entries, "ping", sqlitePingNative, 1);
  return resultNormal(valueObject(entries));
}
