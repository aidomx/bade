#pragma once
#if defined(RUPA_PACKAGE_H)

/* fsbaseReadString — shared read helper (defined in fsbase.c). */
InterpreterResult fsbaseReadString(const char *path, Error *error);

/* Modul native view2 — hot path render/parse (rupamod/view memakai
 * modul ini lewat import `rupa.view2`). */
InterpreterResult stdView2Init(struct Node *node, int id,
                               struct RuntimeEnv *env, struct Error *error);

#endif
