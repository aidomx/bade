#include <stdbool.h>
#include <stddef.h>

/*
 * Akses arsip/aset yang di-embed ke binary (Buildfile.ws:
 * bade.embedded.*). Satu API baru satria — getEmbed(key), tanpa makro
 * per-enumerasi dan tanpa selisih pointer (design/embedded.md). Dilewati
 * bila header codegen tidak ada, mis. build make/CMake tanpa satria —
 * arsip di disk (./modules, ~/.rupa) tetap dipakai loader.
 */
#if defined(__has_include)
#  if __has_include(<embedded.h>)
#    include <embedded.h>
#    define BADE_HAS_EMBEDDED 1
#  endif
#endif
#ifndef BADE_HAS_EMBEDDED
#  define BADE_HAS_EMBEDDED 0
#endif

size_t badeEmbeddedModuleSize(void) {
#if BADE_HAS_EMBEDDED
  const Embedded *e = getEmbed("modules"); /* key default = nama entri */
  return e ? e->size : 0;
#else
  return 0;
#endif
}

/* Ambil asset embedded berdasarkan key (mis. "webhost" → template bridge
 * runtime/web/host.js.template). Pointer menunjuk data statis binary. */
bool badeEmbeddedAsset(const char *key, const unsigned char **data, size_t *size) {
  if (data) *data = NULL;
  if (size) *size = 0;
#if BADE_HAS_EMBEDDED
  if (!key || !*key) return false;
  const Embedded *e = getEmbed(key);
  if (!e || !e->data || e->size == 0) return false;
  if (data) *data = e->data;
  if (size) *size = e->size;
  return true;
#else
  (void)key;
  return false;
#endif
}
