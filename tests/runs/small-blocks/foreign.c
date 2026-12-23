#include <stdint.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
int32_t heapBlocks(void) {
    malloc_statistics_t s;
    malloc_zone_statistics(0, &s);
    return (int32_t)s.blocks_in_use;
}
#else
int32_t heapBlocks(void) { return 0; }
#endif
