#include <stddef.h>

#if defined(__has_include)
#  if __has_include("build/embedded.h")
#    include "build/embedded.h"
#    if defined(EMBED_MODULES_SYMBOL) && defined(EMBED_MODULES_SYMBOL_END)
extern const unsigned char EMBED_MODULES_SYMBOL[];
extern const unsigned char EMBED_MODULES_SYMBOL_END[];

size_t badeEmbeddedModuleSize(void) {
  return (size_t)(EMBED_MODULES_SYMBOL_END - EMBED_MODULES_SYMBOL);
}
#    else
size_t badeEmbeddedModuleSize(void) { return 0; }
#    endif
#  else
size_t badeEmbeddedModuleSize(void) { return 0; }
#  endif
#else
size_t badeEmbeddedModuleSize(void) { return 0; }
#endif
