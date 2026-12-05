#include <bade.h>
#include <unistd.h>
#include <time.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

/* process — informasi runtime proses (modul native).
 *
 *   process.version        versi Rupa ("1.0")
 *   process.platform       "linux" / "darwin" / "windows"
 *   process.arch           "x64" / "arm64" / "x86" / "arm"
 *   process.pid            pid proses
 *   process.args           argumen program (sama dengan RUPA_ARGS)
 *   process.cwd()          direktori kerja saat ini
 *   process.env(name)      nilai environment (null bila tidak ada)
 *   process.memoryUsage()  { rss, heapUsed, heapTotal, external } byte
 *   process.uptime()       detik sejak proses mulai (monotonic)
 *   process.exit(code)     keluar dengan kode
 *
 * Dipakai bench (experiment/bench_render.rp) supaya output-nya setara
 * dengan baseline Node (node_bench.js): versi runtime + memori.
 */

extern int runnerProgramArgCount(void);
extern const char *runnerProgramArg(int index);

static InterpreterResult procError(Error *error, const char *message) {
  if (error)
    addError(error, (ErrorInfo){.code = (char *)"TypeError",
                                .message = (char *)message,
                                .line = 0,
                                .row = 0,
                                .type = ERR_INTERNAL});
  return resultFlow(FLOW_ERROR, valueNull());
}

/* ==================== process.args ==================== */

static InterpreterResult procArgs(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;
  int n = runnerProgramArgCount();
  RuntimeValue *items = gccalloc((size_t)(n > 0 ? n : 1), sizeof(*items));
  if (!items) return resultNormal(valueArray(NULL, 0));
  for (int i = 0; i < n; i++) items[i] = valueString(runnerProgramArg(i));
  return resultNormal(valueArray(items, n));
}

/* ==================== process.cwd() ==================== */

static InterpreterResult procCwd(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  char buffer[4096];
  if (!getcwd(buffer, sizeof(buffer))) return procError(error, "process.cwd() failed");
  return resultNormal(valueString(buffer));
}

/* ==================== process.env(name) ==================== */

static InterpreterResult procEnv(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  if (argc < 1 || argv[0].type != VALUE_STRING || !argv[0].as.string)
    return procError(error, "process.env() expects a string name");
  const char *value = getenv(argv[0].as.string);
  if (!value) return resultNormal(valueNull());
  return resultNormal(valueString(value));
}

/* ==================== process.memoryUsage() ==================== */

static InterpreterResult procMemoryUsage(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;

  long long rss = 0;
  long long heap = 0;

  FILE *statm = fopen("/proc/self/statm", "r");
  if (statm) {
    long pages = 0, resident = 0;
    if (fscanf(statm, "%ld %ld", &pages, &resident) == 2) {
      long pageSize = sysconf(_SC_PAGESIZE);
      if (pageSize > 0) rss = (long long)resident * (long long)pageSize;
    }
    fclose(statm);
  }

#if defined(__GLIBC__)
  {
    struct mallinfo2 info = mallinfo2();
    heap = (long long)info.uordblks;
  }
#endif

  RuntimeValue obj = valueObject(NULL);
  valueObjectSet(&obj, "rss", valueNumber(rss));
  valueObjectSet(&obj, "heapUsed", valueNumber(heap));
  valueObjectSet(&obj, "heapTotal", valueNumber(heap));
  valueObjectSet(&obj, "external", valueNumber(0));
  return resultNormal(obj);
}

/* ==================== process.uptime() ==================== */

static InterpreterResult procUptime(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return resultNormal(valueDecimal((double)ts.tv_sec + (double)ts.tv_nsec / 1e9));
}

/* ==================== process.exit(code) ==================== */

static InterpreterResult procExit(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  (void)error;
  int code = 0;
  if (argc >= 1) {
    if (argv[0].type == VALUE_NUMBER)
      code = (int)argv[0].as.number;
    else if (argv[0].type == VALUE_DECIMAL)
      code = (int)argv[0].as.decimal;
  }
  fflush(stdout);
  fflush(stderr);
  exit(code);
  return resultNormal(valueNull());
}

/* ==================== Module init ==================== */

InterpreterResult stdProcessInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  RuntimeValue mod = valueObject(NULL);
  RuntimeValue fn;

  valueObjectSet(&mod, "version", valueString(RUPA_VERSION));

#if defined(RUPA_WINDOWS)
  valueObjectSet(&mod, "platform", valueString("windows"));
#elif defined(__APPLE__)
  valueObjectSet(&mod, "platform", valueString("darwin"));
#else
  valueObjectSet(&mod, "platform", valueString("linux"));
#endif

#if defined(__x86_64__) || defined(_M_X64)
  valueObjectSet(&mod, "arch", valueString("x64"));
#elif defined(__aarch64__) || defined(_M_ARM64)
  valueObjectSet(&mod, "arch", valueString("arm64"));
#elif defined(__i386__) || defined(_M_IX86)
  valueObjectSet(&mod, "arch", valueString("x86"));
#elif defined(__arm__) || defined(_M_ARM)
  valueObjectSet(&mod, "arch", valueString("arm"));
#else
  valueObjectSet(&mod, "arch", valueString("unknown"));
#endif

  valueObjectSet(&mod, "pid", valueNumber((long long)getpid()));

  fn = valueNativeFunction("args", procArgs, 0);
  valueObjectSet(&mod, "args", fn);

  fn = valueNativeFunction("cwd", procCwd, 0);
  valueObjectSet(&mod, "cwd", fn);

  fn = valueNativeFunction("env", procEnv, 1);
  valueObjectSet(&mod, "env", fn);

  fn = valueNativeFunction("memoryUsage", procMemoryUsage, 0);
  valueObjectSet(&mod, "memoryUsage", fn);

  fn = valueNativeFunction("uptime", procUptime, 0);
  valueObjectSet(&mod, "uptime", fn);

  fn = valueNativeFunction("exit", procExit, 1);
  valueObjectSet(&mod, "exit", fn);

  return resultNormal(mod);
}
