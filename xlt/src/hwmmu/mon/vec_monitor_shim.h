#ifndef XLT_VEC_MONITOR_SHIM_H
#define XLT_VEC_MONITOR_SHIM_H
#include <stddef.h>
#include <string.h>
extern "C" {
void *malloc(size_t);
void free(void *);
char *getenv(const char *);
}
namespace std { using ::getenv; }
#endif
