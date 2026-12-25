/* data_mem.h -- Leaves 64 MB of graphics memory unclaimed, for data-only mode.
 *
 * GTA claims all direct memory at launch: a main pool, a render heap, and heap #2, whose
 * size per console model is a plain number in a read-only data table (the same entry the
 * normal mode raises for higher resolutions). Making that entry 64 MB smaller before the
 * game reads it should leave 64 MB free for Frame Generation. Off by default. */
#ifndef VT_DATA_MEM_H
#define VT_DATA_MEM_H

#include <stdint.h>

#define DATA_MEM_BYTES 0x04000000ull

enum data_mem_state {
    DATA_MEM_OFF     = 0,
    DATA_MEM_SET     = 1,   /* the table was changed before the render heap existed */
    DATA_MEM_LATE    = -1,  /* the game had already created its heaps: nothing written */
    DATA_MEM_UNKNOWN = -2,  /* the table was not found or holds other values */
    DATA_MEM_REFUSED = -3   /* the write did not go through */
};

/* Call the moment a fresh game process shows up. on = 0 puts the stock size back if a
 * launch still finds it changed. Blocks for at most about 0.4 s. */
void data_mem_launch(uint32_t pid, int on);
void data_mem_reset(void);
enum data_mem_state data_mem_status(void);

#endif /* VT_DATA_MEM_H */
