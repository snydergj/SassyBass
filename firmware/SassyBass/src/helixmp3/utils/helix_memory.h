#pragma once
// SassyBass: helix allocations go to PSRAM (internal RAM is the scarce resource)
#ifdef __cplusplus
extern "C" {
#endif
void *helix_malloc(int size);
void helix_free(void *ptr);
#ifdef __cplusplus
}
#endif
