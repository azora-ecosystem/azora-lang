// The host: every text it gives is in memory it reuses.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void keep(const char* text);
int32_t measured(const char* text);
int32_t joined(const char* a, int32_t n, const char* b);
void shown(void);

int main(void) {
    int32_t total = 0;
    for (int i = 0; i < 200; i++) {
        char* text = malloc(32);
        snprintf(text, 32, "host %d", i);
        keep(text);
        total += measured(text) + joined(text, i, text);
        memset(text, '#', 31);
        text[31] = 0;
        free(text);
    }
    printf("%d\n", total);
    fflush(stdout);
    shown();
    return 0;
}
