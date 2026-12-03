#pragma once
#if defined(RUPA_PACKAGE_H)

/* fsbaseReadString — shared read helper (defined in fsbase.c). */
InterpreterResult fsbaseReadString(const char *path, Error *error);

/* Modul native rpx — hot path render/parse (rupamod/view memakai
 * modul ini lewat import `rupa.rpx`). */
InterpreterResult stdRpxInit(struct Node *node, int id,
                             struct RuntimeEnv *env, struct Error *error);

#endif
