/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_X86_TRANSLATE_H
#define FENIX86_X86_TRANSLATE_H

#include <stdbool.h>
#include <stdint.h>

extern bool bare_x86_translate_enabled;
extern bool bare_x86_direct_mov_enabled;
extern bool bare_x86_direct_rmw_enabled;
extern bool bare_x86_profile_enabled;
extern unsigned bare_x86_profile_countdown;
extern uint32_t bare_x86_profile_ram_reads;
enum {
    BARE_X86_BLOCK_NONE,
    BARE_X86_BLOCK_SINGLE,
    BARE_X86_BLOCK_MODRM,
    BARE_X86_BLOCK_IMMEDIATE
};

extern const uint8_t bare_x86_block_start[256];

static inline bool bare_x86_block_candidate(const uint8_t *source)
{
    unsigned kind = bare_x86_block_start[source[0]];
    if (kind == BARE_X86_BLOCK_SINGLE)
        return bare_x86_block_start[source[1]] != BARE_X86_BLOCK_NONE;
    return kind == BARE_X86_BLOCK_IMMEDIATE ||
           (kind == BARE_X86_BLOCK_MODRM && source[1] >= 0xc0);
}

struct CPUI386;
void bare_x86_profile_opcode(const struct CPUI386 *cpu, uint8_t opcode);
void bare_x86_profile_batch(uint32_t linear, unsigned items, bool checksum);
void bare_x86_profile_report(struct CPUI386 *cpu, uint64_t now);
unsigned bare_x86_translate(struct CPUI386 *cpu, const uint8_t *source,
                            uint32_t physical, unsigned bytes, unsigned budget);

#endif
