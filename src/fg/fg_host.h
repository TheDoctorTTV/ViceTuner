/* fg_host.h -- Host-side Frame Generation runtime installer & telemetry dumper. */
#ifndef FG_HOST_H
#define FG_HOST_H

#include <stddef.h>
#include <stdint.h>

/* Safety margin (bytes) kept between private PRX code and injected blob tail,
 * and Pass 2 eboot .text cave upper bound (strictly below VT_TC_CAVE_RVA and
 * VI-Patch caves at 0x08f6b3b1..0x08f6c000). */
#define FG_PRX_TAIL_GUARD  16u
#define FG_PASS2_END_RVA   0x08f6b3b0u

void fg_host_reset_session(void);
int  install_fg_runtime(uint32_t pid, uint64_t base, int *frozen, int *already,
                        uint32_t output_res);
void hook_fg_rt_upscalers(uint32_t pid, uint64_t base);
int  try_hook_pad_shortcut(uint32_t pid, uint64_t base);
void wait_and_dump_fg_runtime(uint32_t pid, uint64_t base, uint32_t weather_fix);

/* Shared with the LFC runtime (lfc/lfc_host.c, gtavi-unlockfps.c): a free 64-bit
 * PF_X cave (preferring a game-private app0 PRX .text tail, falling back to
 * eboot.bin's .text tail), its FG_RT_BASE_MAGIC relocation, and whether the
 * FrameGen runtime is already in the game. */
int      find_clean_exec_cave(uint32_t pid, uint64_t base,
                              const uint8_t *patched_blob, size_t blob_sz,
                              size_t magic_off, uint64_t *out_va);
int      patch_fg_blob_base(uint8_t *blob, size_t len, uint64_t eboot_base,
                            size_t *out_magic_off);
uint64_t fg_runtime_cave_va(uint32_t pid, uint64_t base);

/* For data-only mode (core/data_fg.c), which places the runtime itself: fills the function
 * table (0 = something is not loaded yet or not as expected) and hands out the blob. */
struct fg_rt_syms;
int            fg_build_syms(uint32_t pid, uint64_t base, uint32_t output_res,
                             struct fg_rt_syms *syms);
void           fg_add_carry(struct fg_rt_syms *syms);  /* data-only: the carried-motion passes */
int            fg_has_carry(const uint32_t *pm4);
const uint8_t *fg_runtime_blob(size_t *len);
uint64_t       fg_setflip_sym(uint32_t pid); /* 0 = libSceAgc is not loaded yet */

#endif /* FG_HOST_H */
