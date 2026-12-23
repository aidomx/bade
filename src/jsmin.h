#ifndef BADE_JSMIN_H
#define BADE_JSMIN_H

/* Minifikasi JavaScript token-aware: buang komentar dan spasi berlebih tanpa
 * mengubah literal string/regex/template maupun batas ASI. Hasil dialokasikan
 * dengan malloc(); pemanggil wajib free(). Mengembalikan NULL bila alokasi
 * gagal. */
char *jsMinify(const char *source);

#endif
