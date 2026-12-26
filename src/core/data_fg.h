/* data_fg.h -- Frame Generation (30 -> 60) for data-only mode.
 *
 * The runtime is the one the normal mode uses (fg/fg_runtime.c). There it sits in spare room
 * of a game module's code, which a retail copy on 14.xx does not allow. Here it goes into a
 * page of the game's .bss that nothing uses, and the game reaches it through pointers only:
 * the VideoOut / AGC import slots and the upscaler's Execute vtable slot, all plain data.
 *
 * The page is made executable by letting the game itself run a few bytes of it once, through
 * a borrowed import slot, before the runtime is hooked in. Has to happen at launch, before the
 * game registers its display buffers. Needs the memory data_mem.h keeps free. */
#ifndef VT_DATA_FG_H
#define VT_DATA_FG_H

#include <stdint.h>
#include "build_profile.h"

/* Whole 16 KB pages at the end of a large .bss gap the normal mode also treats as unused. */
#define DATA_FG_PAGE        0x4000u
#define DATA_FG_PAGE_COUNT  0u          /* the warm-up counter, alone: see data_fg.c */
#define DATA_FG_PAGE_CODE   1u          /* the runtime */
#define DATA_FG_PAGE_TABLE  2u          /* its function table */
#define DATA_FG_EXEC_OFF    0x10u       /* the runtime's upscaler hook in the code page */

static inline uint64_t data_fg_page(const struct vt_build_profile *p, uint64_t base, unsigned n) {
    uint64_t va = (base + p->new_array_end_rva - (n + 2u) * DATA_FG_PAGE) & ~(uint64_t)(DATA_FG_PAGE - 1u);
    return va >= base + p->new_array_rva ? va : 0u; /* 0 = none */
}

/* What the upscaler's Execute slot holds once the runtime is hooked in. */
static inline uint64_t data_fg_exec_va(const struct vt_build_profile *p, uint64_t base) {
    uint64_t code = data_fg_page(p, base, DATA_FG_PAGE_CODE);
    return code ? code + DATA_FG_EXEC_OFF : 0u;
}

enum data_fg_state {
    DATA_FG_OFF     = 0,
    DATA_FG_WAITING = 1,   /* the game is still starting */
    DATA_FG_HOOKED  = 2,   /* in the game, no generated frame shown yet */
    DATA_FG_ACTIVE  = 3,   /* generated frames are being shown */
    DATA_FG_SETUP   = -1,  /* could not be put in; undone */
    DATA_FG_MISSED  = -2,  /* the game had already registered its display buffers */
    DATA_FG_NO_MEM  = -3,  /* no 64 MB: not reserved at launch, or the game refused it */
    DATA_FG_BUFFERS = -4,  /* the display buffers were not accepted */
    DATA_FG_STUCK   = -5   /* a step never came back; not tried again until the payload restarts */
};

struct data_fg_stats {
    float    fps;          /* rendered frames per second, without the generated ones */
    uint32_t reg_state, flips, skips, avg_us;
};

/* Exists while the set-up runs. Still there when the payload starts: it froze or the console
 * went down during it, so Frame Generation gets switched off. */
#ifndef DATA_FG_GUARD
#define DATA_FG_GUARD "/data/vicetuner/fg_trying"
#endif

/* Exists from the launch until the carried motion has drawn CARRY_PROVEN frames. Still there at
 * the next launch: the game or the console went down with it, so that launch uses the classic
 * method. Switching to the classic method and back clears it. */
#ifndef DATA_FG_CARRY_GUARD
#define DATA_FG_CARRY_GUARD "/data/vicetuner/fg_carry_trying"
#endif

/* Selects the build whose upscaler slots match, without waiting. 1 = found. */
int data_fg_identify(uint32_t pid, uint64_t base);

/* Picture settings, any time: Smooth 2x, or MOTION 2x when fg_mode is 3 (the other modes need
 * 120 Hz or the controller hook). enhanced_hud only matters in MOTION 2x. classic: guess the
 * motion as up to fg8 instead of carrying it. Switching it off needs a launch with it off. */
void data_fg_set_look(uint32_t fg_mode, uint32_t enhanced_hud, uint32_t classic);

/* Start of a session. memory_ok: the launch-time reservation worked. */
void data_fg_begin(int want, int fresh_launch, int memory_ok);

/* Installs while the game starts (call every few ms), keeps the readings current later. */
void data_fg_tick(uint32_t pid, uint64_t base, unsigned long now_ms);

enum data_fg_state data_fg_status(void);
void data_fg_stats(struct data_fg_stats *out);

/* 1 while the runtime is, or is about to be, in the game: the frame cap has to stay at 30. */
int data_fg_holds_30(void);

/* 1 when the runtime's hooks are in the game, whether they generate frames or not. */
int data_fg_in_game(void);

/* 1 when all hooks are set, SetFlip included: the game links that one a little later. */
int data_fg_complete(void);

#endif /* VT_DATA_FG_H */
