#include <bade.h>
#include <time.h>

/* perf — pengukuran waktu resolusi tinggi (modul native).
 *
 *   perf.now()      milidetik (decimal) dari clock MONOTONIC
 *   perf.elapsed(t) milidetik sejak t (hasil perf.now() sebelumnya)
 *
 * MONOTONIC tidak terpengaruh perubahan jam sistem, jadi cocok untuk
 * benchmark. datetime.nowMs() memakai REALTIME dan hanya presisi ms
 * bilangan bulat — terlalu kasar untuk render <1 ms.
 */

static InterpreterResult perfNow(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)argc;
  (void)argv;
  (void)env;
  (void)error;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double ms = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
  return resultNormal(valueDecimal(ms));
}

static InterpreterResult perfElapsed(int argc, RuntimeValue *argv, RuntimeEnv *env, Error *error) {
  (void)env;
  double start = 0.0;
  if (argc < 1 ||
      (argv[0].type != VALUE_DECIMAL && argv[0].type != VALUE_NUMBER)) {
    if (error)
      addError(error, (ErrorInfo){.code = (char *)"TypeError",
                                  .message = (char *)"perf.elapsed() expects a perf.now() value",
                                  .line = 0,
                                  .row = 0,
                                  .type = ERR_INTERNAL});
    return resultFlow(FLOW_ERROR, valueNull());
  }
  start = argv[0].type == VALUE_DECIMAL ? argv[0].as.decimal : (double)argv[0].as.number;

  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double now = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
  return resultNormal(valueDecimal(now - start));
}

InterpreterResult stdPerfInit(Node *node, int id, RuntimeEnv *env, Error *error) {
  (void)node;
  (void)id;
  (void)env;
  (void)error;

  RuntimeValue mod = valueObject(NULL);
  RuntimeValue fn;

  fn = valueNativeFunction("now", perfNow, 0);
  valueObjectSet(&mod, "now", fn);

  fn = valueNativeFunction("elapsed", perfElapsed, 1);
  valueObjectSet(&mod, "elapsed", fn);

  return resultNormal(mod);
}
