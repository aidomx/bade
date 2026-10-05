#include <stdio.h>
#include <stdlib.h>

int badeManage(const char *args[], int length);
size_t badeEmbeddedModuleSize(void);

int main(int argc, char **argv) {
  (void)badeEmbeddedModuleSize();

  if (argc < 2) {
    fprintf(stderr, "Usage: bade <command> [args]\n");
    return badeManage(NULL, 0);
  }

  return badeManage((const char **)argv + 1, argc - 1);
}
