/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "x86_translate.h"
#include "boot.h"
#include "x86.h"
#include "i386.h"
#include "ide.h"
#include <stdio.h>
#include <string.h>

enum { BLOCKS = 256, SOURCE_BYTES = 32, CODE_BYTES = 256, STATUS_FLAGS = 0x8d5, AUX_CARRY = 0x10, CARRY = 1 };
enum {
    ADD = 0x01, OR = 0x09, AND = 0x21, SUB = 0x29, XOR = 0x31, CMP = 0x39,
    INC_REG = 0x40, DEC_REG = 0x48, ALU_BYTE = 0x80, ALU_IMM = 0x81, ALU_IMM8 = 0x83,
    TEST = 0x85, MOV = 0x89, NOP = 0x90,
    X87_D8 = 0xd8, X87_D9 = 0xd9, X87_DD = 0xdd, GROUP5 = 0xff
};

typedef struct {
    uint32_t physical;
    uint8_t length, instructions, last_offset, checked_bytes;
    bool code16;
    uint16_t flag_mask;
    uint8_t source[SOURCE_BYTES];
} Block;

#if defined(__i386__)
typedef uint32_t (__attribute__((fastcall)) *RunBlock)(void *registers);
#else
typedef uint32_t (*RunBlock)(void *registers);
#endif

/* Only the bootstrap CPU emits or executes code. It is emitted from a fixed
 * set of instructions that can address only its eight guest register slots. */
static Block cache[BLOCKS];
static _Alignas(4096) uint8_t generated[BLOCKS][CODE_BYTES];
bool bare_x86_translate_enabled;
bool bare_x86_direct_mov_enabled;
bool bare_x86_direct_rmw_enabled;
bool bare_x86_profile_enabled;
unsigned bare_x86_profile_countdown = 32;
uint32_t bare_x86_profile_ram_reads;
static uint32_t interpreter_samples[256];
static const uint8_t profiled_operands[] = {0x8b, GROUP5, 0x84, 0x80, 0xd0, X87_D8, X87_D9, X87_DD};
static struct {
    uint32_t reg, mem, unknown;
} operand_samples[sizeof(profiled_operands)];
/* FF uses the ModRM reg field to select the operation. Keep separate
 * counters for register and memory forms so their handling can be prioritized. */
static uint32_t group5_samples[2][8];
/* D9 register encodings can select a different operation in each r/m slot. */
static uint32_t x87_d8_samples[2][8], x87_d9_memory_samples[8];
static uint32_t x87_d9_register_samples[64];
static uint32_t x87_dd_samples[2][8];
static uint32_t translated_instructions, translated_blocks;
static struct {
    uint32_t calls, too_short, new_key, evicted_code, short_window;
    uint32_t scans, rescans, rejected, rejected_hits, budget, reused;
} block_profile;
static uint32_t checksum_words[2], packed_pixels, dropped_ip_samples;
static struct {
    uint32_t address, samples;
} ip_samples[256];
_Static_assert(CODE_BYTES >= 4 * SOURCE_BYTES + 3, "code slot holds the maximum expansion");

void bare_x86_profile_batch(uint32_t linear, unsigned items, bool checksum)
{
    if (checksum)
        checksum_words[linear >> 31] += items;
    else
        packed_pixels += items;
}

static void sample_instruction_address(uint32_t linear)
{
    const uint32_t block = linear >> 6;
    const uint32_t hash = block * UINT32_C(0x9e3779b9) >> 24;
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned slot = (hash + i) & 255u;
        if (!ip_samples[slot].samples || ip_samples[slot].address == block) {
            ip_samples[slot].address = block;
            ++ip_samples[slot].samples;
            return;
        }
    }
    ++dropped_ip_samples;
}

void bare_x86_profile_opcode(const CPUI386 *cpu, uint8_t opcode)
{
    static uint32_t state = 1;
    ++interpreter_samples[opcode];
    if (g_ide_dma_completed)
        sample_instruction_address(cpu->seg[SEG_CS].base + cpu->ip);
    for (unsigned i = 0; i < sizeof(operand_samples) / sizeof(operand_samples[0]); ++i) {
        if (profiled_operands[i] != opcode)
            continue;
        /* Inspect only an already cached byte, without advancing the guest or
         * requesting another instruction fetch (which could fault or hit MMIO). */
        uint32_t address = cpu->seg[SEG_CS].base + cpu->next_ip;
        uint32_t offset = address - cpu->prefetch_base;
        if (cpu->prefetch_base == UINT32_MAX || offset >= sizeof(cpu->prefetch) ||
            cpu->next_ip > cpu->seg[SEG_CS].hi || (cpu->code16 && cpu->next_ip > 0xffff))
            ++operand_samples[i].unknown;
        else {
            uint8_t modrm = cpu->prefetch[offset];
            bool memory = modrm < 0xc0;
            if (memory)
                ++operand_samples[i].mem;
            else
                ++operand_samples[i].reg;
            unsigned operation = (modrm >> 3) & 7;
            if (opcode == GROUP5)
                ++group5_samples[memory][operation];
            else if (opcode == X87_D8)
                ++x87_d8_samples[memory][operation];
            else if (opcode == X87_D9) {
                if (memory)
                    ++x87_d9_memory_samples[operation];
                else
                    ++x87_d9_register_samples[modrm - 0xc0];
            } else if (opcode == X87_DD)
                ++x87_dd_samples[memory][operation];
        }
        break;
    }
    state = state * UINT32_C(1664525) + UINT32_C(1013904223);
    bare_x86_profile_countdown = 32 + (state >> 26);
}

static void clear_profile_window(void)
{
    translated_instructions = translated_blocks = bare_x86_profile_ram_reads = 0;
    memset(&block_profile, 0, sizeof(block_profile));
    checksum_words[0] = checksum_words[1] = packed_pixels = dropped_ip_samples = 0;
    memset(ip_samples, 0, sizeof(ip_samples));
    memset(interpreter_samples, 0, sizeof(interpreter_samples));
    memset(operand_samples, 0, sizeof(operand_samples));
    memset(group5_samples, 0, sizeof(group5_samples));
    memset(x87_d8_samples, 0, sizeof(x87_d8_samples));
    memset(x87_d9_memory_samples, 0, sizeof(x87_d9_memory_samples));
    memset(x87_d9_register_samples, 0, sizeof(x87_d9_register_samples));
    memset(x87_dd_samples, 0, sizeof(x87_dd_samples));
}

static void report_operand_groups(const char *label, const uint32_t counts[8])
{
    uint32_t total = 0;
    for (unsigned operation = 0; operation < 8; ++operation)
        total += counts[operation];
    if (total) {
        printf(" %s[0..7]=%u", label, counts[0]);
        for (unsigned operation = 1; operation < 8; ++operation)
            printf("/%u", counts[operation]);
    }
}

void bare_x86_profile_report(CPUI386 *cpu, uint64_t now)
{
    static uint64_t previous_time, previous_tick, idle_us;
    static uint32_t previous_cycle;
    static bool previously_halted;

    if (previous_tick && previously_halted)
        idle_us += now - previous_tick;
    previous_tick = now;
    previously_halted = cpu->halt;
    if (!previous_time) {
        previous_time = now;
        previous_cycle = (uint32_t)cpu->cycle;
        clear_profile_window();
        return;
    }
    if (now - previous_time < 5000000)
        return;

    uint32_t cycle = (uint32_t)cpu->cycle;
    printf("Fenix86: x86 profile %u ms ip=%08x decoded=%u translated=%u blocks=%u",
           (unsigned)((now - previous_time) / 1000), (unsigned)cpu->ip,
           cycle - previous_cycle, translated_instructions, translated_blocks);
    printf(" ram=%u linear=%08x mode=%u cr0=%08x cpl=%u",
           bare_x86_profile_ram_reads, (unsigned)(cpu->seg[SEG_CS].base + cpu->ip),
           cpu->code16 ? 16u : 32u, (unsigned)cpu->cr0, (unsigned)cpu->cpl);
    /* Select the most frequently sampled first instruction bytes. */
    for (unsigned count = 0; count < 7; ++count) {
        unsigned best = 0;
        for (unsigned opcode = 1; opcode < 256; ++opcode)
            if (interpreter_samples[opcode] > interpreter_samples[best])
                best = opcode;
        if (!interpreter_samples[best])
            break;
        printf(" %02x:%u", best, interpreter_samples[best]);
        interpreter_samples[best] = 0;
    }
    for (unsigned i = 0; i < sizeof(operand_samples) / sizeof(operand_samples[0]); ++i) {
        if (operand_samples[i].reg || operand_samples[i].mem || operand_samples[i].unknown) {
            printf(" %02x[r/m/?]=%u/%u/%u", (unsigned)profiled_operands[i],
                   operand_samples[i].reg, operand_samples[i].mem, operand_samples[i].unknown);
        }
    }
    report_operand_groups("ff-r", group5_samples[0]);
    report_operand_groups("ff-m", group5_samples[1]);
    report_operand_groups("d8-r", x87_d8_samples[0]);
    report_operand_groups("d8-m", x87_d8_samples[1]);
    report_operand_groups("d9-m", x87_d9_memory_samples);
    for (unsigned slot = 0; slot < 64; ++slot)
        if (x87_d9_register_samples[slot])
            printf(" d9-%02x=%u", 0xc0 + slot, x87_d9_register_samples[slot]);
    report_operand_groups("dd-r", x87_dd_samples[0]);
    report_operand_groups("dd-m", x87_dd_samples[1]);
    printf(" idle_ms=%u checksum[low/high]=%u/%u pack=%u",
           (unsigned)(idle_us / 1000), checksum_words[0], checksum_words[1], packed_pixels);
    if (g_ide_dma_completed) {
        printf(" dropped_ip=%u", dropped_ip_samples);
        for (unsigned i = 0; i < 4; ++i) {
            unsigned best = 0;
            for (unsigned slot = 1; slot < 256; ++slot)
                if (ip_samples[slot].samples > ip_samples[best].samples)
                    best = slot;
            if (!ip_samples[best].samples)
                break;
            printf(" %08x:%u", ip_samples[best].address << 6, ip_samples[best].samples);
            ip_samples[best].samples = 0;
        }
    }
    printf("\n");
    if (bare_x86_translate_enabled) {
        unsigned ready = 0, rejected = 0;
        for (unsigned slot = 0; slot < BLOCKS; ++slot) {
            ready += cache[slot].length != 0;
            rejected += !cache[slot].length && cache[slot].checked_bytes != 0;
        }
        printf("Fenix86: x86 cache calls=%u short=%u new=%u evicted=%u window=%u "
               "scans=%u rescans=%u rejected=%u negative=%u budget=%u run=%u reused=%u "
               "slots=%u/%u/%u\n",
               block_profile.calls, block_profile.too_short, block_profile.new_key,
               block_profile.evicted_code, block_profile.short_window, block_profile.scans,
               block_profile.rescans, block_profile.rejected, block_profile.rejected_hits,
               block_profile.budget, translated_blocks, block_profile.reused, ready, rejected,
               (unsigned)BLOCKS);
    }
    previous_time = now;
    previous_cycle = cycle;
    idle_us = 0;
    clear_profile_window();
}

static unsigned reg_offset(unsigned reg, bool byte)
{
    /* AL..BL use byte zero of A/C/D/B. AH..BH use byte one. */
    return byte ? (reg & 3) * 4 + (reg >> 2) : reg * 4;
}

static uint8_t *emit_reg_op(uint8_t *out, uint8_t opcode, bool code16,
                            unsigned source, unsigned target)
{
    bool byte = !(opcode & 1);
    *out++ = byte ? 0x8a : 0x8b; /* mov al/eax, [cx + offset] */
    *out++ = 0x41;
    *out++ = reg_offset(source, byte);
    if (!byte && code16)
        *out++ = 0x66;
    *out++ = opcode;
    *out++ = 0x41; /* [cx + offset], al/ax/eax */
    *out++ = reg_offset(target, byte);
    return out;
}

static unsigned register_flags(uint8_t opcode)
{
    switch (opcode | 1u) {
    case ADD: case SUB: case CMP: return STATUS_FLAGS;
    case OR: case AND: case XOR: case TEST: return STATUS_FLAGS & ~AUX_CARRY;
    default: return 0;
    }
}

const uint8_t bare_x86_block_start[256] = {
    [INC_REG ... DEC_REG + 7] = BARE_X86_BLOCK_SINGLE,
    [NOP] = BARE_X86_BLOCK_SINGLE,
    [0xb0 ... 0xbf] = BARE_X86_BLOCK_IMMEDIATE,
    [ALU_BYTE] = BARE_X86_BLOCK_MODRM,
    [ALU_IMM] = BARE_X86_BLOCK_MODRM,
    [ALU_IMM8] = BARE_X86_BLOCK_MODRM,
#define REG_PAIR(op) [op - 1 ... op + 2] = BARE_X86_BLOCK_MODRM
    REG_PAIR(ADD), REG_PAIR(OR), REG_PAIR(AND), REG_PAIR(SUB),
    REG_PAIR(XOR), REG_PAIR(CMP), REG_PAIR(MOV),
#undef REG_PAIR
    [TEST - 1 ... TEST] = BARE_X86_BLOCK_MODRM /* 86/87 are XCHG. */
};

static void compile(Block *block, uint8_t *out, const uint8_t *source, unsigned bytes, bool code16)
{
    unsigned pos = 0;
    while (pos < bytes) {
        uint8_t opcode = source[pos];
        unsigned length;
        if (opcode >= 0xb0 && opcode <= 0xbf) {
            bool byte = opcode < 0xb8;
            unsigned width = byte ? 1 : code16 ? 2 : 4;
            length = width + 1;
            if (length > bytes - pos)
                break;
            if (!byte && code16)
                *out++ = 0x66;
            *out++ = byte ? 0xc6 : 0xc7; /* mov [cx + offset], immediate */
            *out++ = 0x41;
            *out++ = reg_offset(opcode & 7, byte);
            memcpy(out, source + pos + 1, width);
            out += width;
        } else if (opcode >= INC_REG && opcode < DEC_REG + 8) {
            length = 1;
            if (code16)
                *out++ = 0x66;
            *out++ = GROUP5;
            *out++ = opcode < DEC_REG ? 0x41 : 0x49; /* inc/dec [cx + 4*reg] */
            *out++ = (opcode & 7) * 4;
            block->flag_mask |= STATUS_FLAGS & ~CARRY;
        } else if (opcode == NOP) {
            length = 1;
        } else {
            if (bytes - pos < 2 || source[pos + 1] < 0xc0)
                break;
            unsigned reg = (source[pos + 1] >> 3) & 7, rm = source[pos + 1] & 7;
            length = 2;
            if (!code16 && opcode == 0xf7 && reg == 3) {
                /* NEG r32. The only memory operand refers to the register file. */
                *out++ = 0xf7;
                *out++ = 0x59;
                *out++ = rm * 4;
                block->flag_mask = STATUS_FLAGS;
            } else if (!code16 && (opcode == 0xd1 || opcode == 0xc1 || opcode == 0x69 || opcode == 0x6b)) {
                /* Shift and multiply leave some flags undefined. Fuse only
                 * with a following arithmetic or logical op that defines the
                 * live status flags. AF stays unspecified for logical ops. */
                bool shift = opcode == 0xd1 || opcode == 0xc1;
                if (shift && (reg != 4 && reg != 5 && reg != 7))
                    break;
                unsigned immediate = opcode == 0xd1 ? 0 : opcode == 0x69 ? 4 : 1;
                length += immediate;
                if (length + 2 > bytes - pos)
                    break;
                const uint8_t *next = source + pos + length;
                unsigned group = (next[1] >> 3) & 7;
                unsigned following = next[0] == ALU_IMM ? 6 : next[0] == ALU_IMM8 ? 3 : 2;
                if (next[1] < 0xc0 || length + following > bytes - pos ||
                    (following == 2 ? (bare_x86_block_start[next[0]] != BARE_X86_BLOCK_MODRM ||
                                       !register_flags(next[0] & ~2u)) :
                                      (group == 2 || group == 3)))
                    break;
                if (shift) {
                    *out++ = opcode;
                    *out++ = 0x41 | (reg << 3);
                    *out++ = rm * 4;
                } else {
                    *out++ = opcode;
                    *out++ = 0x41;  /* imul eax, [cx + source], immediate */
                    *out++ = rm * 4;
                }
                memcpy(out, source + pos + 2, immediate);
                out += immediate;
                if (!shift) {
                    *out++ = 0x89;
                    *out++ = 0x41;
                    *out++ = reg * 4;
                }
            } else if (opcode == ALU_BYTE || opcode == ALU_IMM || opcode == ALU_IMM8) {
                static const uint8_t alu_group[8] = {ADD, OR, 0, 0, AND, SUB, XOR, CMP};
                bool byte = opcode == ALU_BYTE;
                unsigned width = opcode == ALU_IMM ? (code16 ? 2 : 4) : 1;
                length += width;
                if (!alu_group[reg] || length > bytes - pos)
                    break;
                if (!byte && code16)
                    *out++ = 0x66;
                *out++ = opcode;
                *out++ = 0x41 | (reg << 3); /* [cx + offset], immediate */
                *out++ = reg_offset(rm, byte);
                memcpy(out, source + pos + 2, width);
                out += width;
                block->flag_mask = register_flags(alu_group[reg]);
            } else {
                if (bare_x86_block_start[opcode] != BARE_X86_BLOCK_MODRM)
                    break;
                bool reverse = opcode & 2;
                opcode &= (uint8_t)~2u;
                unsigned mask = register_flags(opcode);
                if (!mask && (opcode | 1u) != MOV)
                    break;
                out = emit_reg_op(out, opcode, code16, reverse ? rm : reg, reverse ? reg : rm);
                if (mask)
                    block->flag_mask = mask;
            }
        }
        ++block->instructions;
        block->last_offset = pos;
        pos += length;
    }

    if (block->instructions < 3) {
        block->instructions = 0;
        return;
    }
    *out++ = 0x9c; /* pushf[d/q] */
    *out++ = 0x58; /* pop ax/eax/rax in the native mode (never a guest stack) */
    *out = 0xc3;
    block->length = pos;

    uint32_t serializing[4];
    cpuid(0, 0, serializing);
}

unsigned bare_x86_translate(CPUI386 *cpu, const uint8_t *source, uint32_t physical,
                            unsigned bytes, unsigned budget)
{
    _Static_assert(sizeof(cpu->gprx[0]) == 4, "guest register slot size");
    const bool profiling = bare_x86_profile_enabled;
    if (profiling)
        ++block_profile.calls;
    if (bytes < 3 || bytes > SOURCE_BYTES || budget < 3) {
        if (profiling)
            ++block_profile.too_short;
        return 0;
    }

    unsigned slot = (physical ^ (physical >> 8) ^ (physical >> 16)) & (BLOCKS - 1);
    Block *block = &cache[slot];
    if (block->physical != physical || block->code16 != cpu->code16) {
        if (profiling) {
            ++block_profile.new_key;
            block_profile.evicted_code += block->length != 0;
        }
        *block = (Block){.physical = physical, .code16 = cpu->code16};
        return 0; /* Translate on repeat, not on the first visit. */
    }
    if (block->length > bytes) {
        if (profiling)
            ++block_profile.short_window;
        return 0;
    }
    unsigned checked = block->length ? block->length : block->checked_bytes;
    bool needs_compile = !checked || checked > bytes || memcmp(source, block->source, checked) ||
                         (!block->length && checked != bytes);
    if (needs_compile) {
        if (profiling) {
            ++block_profile.scans;
            block_profile.rescans += checked != 0;
        }
        block->length = 0;
        block->instructions = 0;
        block->flag_mask = 0;
        block->checked_bytes = bytes;
        memcpy(block->source, source, bytes);
        compile(block, generated[slot], source, bytes, cpu->code16);
    }
    if (!block->instructions) {
        if (profiling) {
            block_profile.rejected += needs_compile;
            block_profile.rejected_hits += !needs_compile;
        }
        return 0;
    }
    if (block->instructions > budget) {
        if (profiling)
            ++block_profile.budget;
        return 0;
    }

    RunBlock run = (RunBlock)(uintptr_t)generated[slot];
    uint32_t flags = run(cpu->gprx);
    if (block->flag_mask) {
        /* INC and DEC can leave carry only in the interpreter's lazy state. */
        if (!(block->flag_mask & CARRY))
            (void)cpu_getflags(cpu);
        /* Logical operations leave the interpreter's stored AF unchanged. */
        cpu->flags = (cpu->flags & ~block->flag_mask) | (flags & block->flag_mask);
        cpu->cc.mask = 0;
    }
    cpu->ip = cpu->next_ip + block->last_offset;
    cpu->next_ip += block->length;
    static bool announced[2];
    if (!announced[cpu->code16]) {
        announced[cpu->code16] = true;
        bare_serial(cpu->code16 ? "Fenix86: translated 16-bit guest x86 block executed\n" :
                                  "Fenix86: translated 32-bit guest x86 block executed\n");
    }
    if (profiling) {
        translated_instructions += block->instructions;
        ++translated_blocks;
        block_profile.reused += !needs_compile;
    }
    return block->instructions;
}
