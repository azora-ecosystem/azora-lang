#include <stdint.h>
#include <string.h>

int32_t byteCount(const char* s) { return (int32_t)strlen(s) * 10; }

int32_t scaled(int32_t n) { return n * 3; }
