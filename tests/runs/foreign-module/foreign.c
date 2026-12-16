#include <stdint.h>
#include <string.h>

int32_t ord(const char* s) { return (int32_t)strlen(s) * 100; }

int32_t print(int32_t n) { return n + 7; }

int32_t chr(const char* s) { return (int32_t)strlen(s) * 1000; }
