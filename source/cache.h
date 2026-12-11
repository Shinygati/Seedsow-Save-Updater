#pragma once
#include <stddef.h>
#define CACHE_MAX_FILES 256
#define CACHE_MAX_FILE (512 * 1024)
#define CACHE_ROOT "sdmc:/switch/seedsow-save-updater/cache"
typedef struct { unsigned char *buf; size_t len, cap; } Buf;
int cache_valid_commit(const char *commit);
int cache_load(const char *commit, char names[][128], Buf *files, int *count);
int cache_store(const char *commit, const char names[][128], const Buf *files, int count);
int cache_prune(const char *keep_commit);
