#include "helix_memory.h"
#include <string.h>
#include "esp_heap_caps.h"
void *helix_malloc(int size) {
  void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_malloc(size, MALLOC_CAP_8BIT);
  if (p) memset(p, 0, size);
  return p;
}
void helix_free(void *ptr) { heap_caps_free(ptr); }
