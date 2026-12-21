#include <bade.h>

/* Forward declarations for module initializers */
extern InterpreterResult stdOsInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdIoInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdStringInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdHtmlInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdJsonInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdThreadInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdHttpInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdCryptoInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdDatetimeInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdNetInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdRegexInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdFsbaseInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdSpecInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdKeyboardInit(Node *node, int id, RuntimeEnv *env, Error *error);
extern InterpreterResult stdCollectionsInit(Node *node, int id, RuntimeEnv *env,
                                           Error *error);
extern InterpreterResult stdRpxInit(Node *node, int id, RuntimeEnv *env,
                                    Error *error);
extern InterpreterResult stdProcessInit(Node *node, int id, RuntimeEnv *env,
                                        Error *error);
extern InterpreterResult stdPerfInit(Node *node, int id, RuntimeEnv *env,
                                     Error *error);
extern InterpreterResult stdMarkdownInit(Node *node, int id, RuntimeEnv *env,
                                        Error *error);
extern InterpreterResult stdSqliteInit(Node *node, int id, RuntimeEnv *env,
                                      Error *error);
extern InterpreterResult stdPaintInit(Node *node, int id, RuntimeEnv *env,
                                     Error *error);

/* Module registry */
typedef struct {
  const char *name;
  InterpreterResult (*init)(Node *node, int id, RuntimeEnv *env, Error *error);
} StdModuleEntry;

static StdModuleEntry stdlib_modules[] = {{"os", stdOsInit},
                                          {"io", stdIoInit},
                                          {"strings", stdStringInit},
                                          {"html", stdHtmlInit},
                                          {"json", stdJsonInit},
                                          {"thread", stdThreadInit},
                                          {"http", stdHttpInit},
                                          {"net", stdNetInit},
                                          {"crypto", stdCryptoInit},
                                          {"datetime", stdDatetimeInit},
                                          {"regex", stdRegexInit},
                                          {"fsbase", stdFsbaseInit},
                                          {"spec", stdSpecInit},
                                          {"keyboard", stdKeyboardInit},
                                          {"collections", stdCollectionsInit},
                                          {"rpx", stdRpxInit},
                                          {"process", stdProcessInit},
                                          {"perf", stdPerfInit},
                                          {"markdown", stdMarkdownInit},
                                          {"sqlite", stdSqliteInit},
                                          {"paint", stdPaintInit},
                                          {NULL, NULL}};

/* Initialize stdlib — do NOT register modules as globals.
 * Modules (math, os, json, etc.) are only available via import.
 * This function is kept for module loading, not global registration. */
void stdlibInit(RuntimeEnv *env) {
  if (!env) return;
  /* Register async status constants */
  semSet(env, "AWAIT", valueString("AWAIT"));
  semSet(env, "SUCCESS", valueString("SUCCESS"));
  semSet(env, "ERROR", valueString("ERROR"));
}

/* Daftar modul stdlib bawaan (untuk modhelp()). Urutan registrasi. */
int stdlibBuiltinModuleCount(void) {
  int n = 0;
  while (stdlib_modules[n].name != NULL) n++;
  return n;
}

const char *stdlibBuiltinModuleName(int index) {
  if (index < 0 || index >= stdlibBuiltinModuleCount()) return NULL;
  return stdlib_modules[index].name;
}

/* Get a standard module by name */
bool stdlibGetModule(const char *name, RuntimeValue *out) {
  if (!name) return false;

  for (int i = 0; stdlib_modules[i].name != NULL; i++) {
    if (strcmp(stdlib_modules[i].name, name) == 0) {
      InterpreterResult result = stdlib_modules[i].init(NULL, -1, NULL, NULL);
      if (result.flow == FLOW_NORMAL && out) {
        *out = result.value;
        return true;
      }
    }
  }
  return false;
}
