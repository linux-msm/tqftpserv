#ifndef __TRANSLATE_H__
#define __TRANSLATE_H__

#include <stddef.h>

int sanitize_path(const char *path);
int normalize_and_sanitize_path(const char *path, char *out, size_t out_sz);
int translate_open(const char *path, int flags);

#endif
