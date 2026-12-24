// The functions main.az declares, as C provides them.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static char text[64];

int32_t ord(const char* s) { return 1000 + s[0]; }
int32_t chr(int32_t n) { return 2000 + n; }
int32_t toChars(const char* s) { return 3000 + (int32_t)strlen(s); }
int64_t stringLength(const char* s, int32_t unit) { return 4000 + (int64_t)strlen(s) * unit; }
void print(double x) { printf("print %.2f\n", x); }
int32_t toString(int32_t n) { return 5000 + n; }
int32_t envVar(const char* name) { return 6000 + (int32_t)strlen(name); }
double wave_sin(double x) { return 7000 + x; }
double tile_floor(double x) { return 8000 + x; }
void contains(const char* s) { snprintf(text, sizeof text, "%s", s); }
const char* kept(void) { return text; }
