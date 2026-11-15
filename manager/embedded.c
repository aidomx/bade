#include <stddef.h>

/*
 * Ukuran arsip modul sistem yang di-embed ke binary (Buildfile.ws:
 * bade.embedded.modules). Satu API baru satria — getEmbed(key), tanpa
 * makro per-enumerasi dan tanpa selisih pointer (design/embedded.md).
 * Dilewati (0) bila header codegen tidak ada, mis. build make/CMake tanpa
 * satria — arsip di disk (./modules, ~/.rupa) tetap dipakai loader.
 */
#if defined(__has_include)
#  if __has_include(<embedded.h>)
#    include <embedded.h>
size_t badeEmbeddedModuleSize(void) {
  const Embedded *e = getEmbed("modules"); /* key default = nama entri */
  return e ? e->size : 0;
}
#  else
size_t badeEmbeddedModuleSize(void) { return 0; }
#  endif
#else
size_t badeEmbeddedModuleSize(void) { return 0; }
#endif
