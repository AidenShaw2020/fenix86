/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Independent negative & NULL-deref tests for ACTIVE native/svm.c (x64) and bare_framebuffer_valid(). */
#include "boot.h"
#include "framebuffer.h"
#if defined(__x86_64__)
#include "svm.h"
#endif
#include <stdint.h>
#include <stddef.h>
#include <string.h>

__declspec(dllimport) void __stdcall ExitProcess(unsigned code);

void *memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

#if defined(__x86_64__)
/* Stubs for native/svm.c */
void *malloc(size_t n) { (void)n; return NULL; }
void free(void *p) { (void)p; }
void bare_serial(const char *s) { (void)s; }
void bare_serial_hex(uint64_t v) { (void)v; }
uint64_t bare_time_us(void) { return 1000; }
void bare_fault(void) { ExitProcess(98); }
void bare_set_interrupt_gate(uint8_t v, void (*h)(void)) { (void)v; (void)h; }
void bare_svm_enter(uintptr_t a, void *b, bool c, uintptr_t d) { (void)a; (void)b; (void)c; (void)d; }
void bare_svm_timer_irq(void) {}
void bare_svm_spurious_irq(void) {}
const uint8_t bare_svm_sys_code[4] = {0}, bare_svm_sys_resume[1] = {0};
const uint8_t bare_svm_sys_blocked[1] = {0}, bare_svm_sys_end[1] = {0};
void cpu_get_state(CPUI386 *c, WyseCpuState *s) { (void)c; (void)s; }
void cpu_set_state(CPUI386 *c, const WyseCpuState *s) { (void)c; (void)s; }
void cpu_step(CPUI386 *c, int n) { (void)c; (void)n; }
int cpu_get_a20(CPUI386 *c) { (void)c; return 1; }
void pc_cpu_cpuid(PC *pc, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{ (void)pc; (void)a; (void)b; (void)c; (void)d; }
bool pc_cpu_native_platform_msr(uint32_t m, bool w, uint64_t *v)
{ (void)m; (void)w; (void)v; return false; }
uint64_t bare_pci_mapping_generation(const PCIBus *bus) { (void)bus; return 0; }
bool bare_pci_vga_bar_is_exclusive(const PCIBus *bus, const PCIDevice *vga, uint32_t base, uint32_t size)
{ (void)bus; (void)vga; (void)base; (void)size; return false; }
bool i8259_irq_pending(const PicState2 *p) { (void)p; return false; }
void cpui386_import_state(CPUI386 *c, const WyseCpuState *s) { (void)c; (void)s; }
void cpui386_export_state(CPUI386 *c, WyseCpuState *s) { (void)c; (void)s; }
bool cpui386_deliver(CPUI386 *c, int no, bool pusherr, uint32_t err, int ext)
{ (void)c; (void)no; (void)pusherr; (void)err; (void)ext; return false; }
unsigned cpui386_step_device(CPUI386 *c, bool vga_burst, unsigned repeat_limit)
{ (void)c; (void)vga_burst; (void)repeat_limit; return 0; }
PicState2 *i8259_init(void (*r)(void *, PicState2 *), void *b) { (void)r; (void)b; return NULL; }
PITState *i8254_init(int irq, void *pic, void (*s)(void *, int, int))
{ (void)irq; (void)pic; (void)s; return NULL; }
void i8259_ioport_write(PicState2 *p, uint32_t a, uint32_t v) { (void)p; (void)a; (void)v; }
void i8254_ioport_write(PITState *p, uint32_t a, uint32_t v) { (void)p; (void)a; (void)v; }
void i8254_update_irq(PITState *p) { (void)p; }
uint32_t i8259_debug_master(PicState2 *p) { (void)p; return 0; }
CMOS *cmos_init(long a, int irq, void *b, void (*c)(void *, int, int))
{ (void)a; (void)irq; (void)b; (void)c; return NULL; }
void cmos_ioport_write(CMOS *p, int a, uint8_t v) { (void)p; (void)a; (void)v; }
uint8_t cmos_ioport_read(CMOS *p, int a) { (void)p; (void)a; return 0; }
void i8259_set_irq(PicState2 *p, int i, int l) { (void)p; (void)i; (void)l; }
#endif

static void fail(unsigned code) { ExitProcess(code); }

void start(void)
{
#if defined(__x86_64__)
    /* Previously bare_svm_step(NULL) matched live_svm.pc == NULL and crashed on pc->cpu->cb! */
    if (bare_svm_step(NULL)) fail(10);
    /* Previously bare_svm_reset(NULL) crashed on pc->vga->direct_vram! */
    bare_svm_reset(NULL);
    /* Previously bare_svm_start(NULL) crashed on pc->phys_mem_size! */
    if (bare_svm_start(NULL)) fail(11);
    /* Partial PC with NULL phys_mem/vga/cpu must fail cleanly */
    static PC partial_pc;
    memset(&partial_pc, 0, sizeof(partial_pc));
    if (bare_svm_start(&partial_pc)) fail(12);
    /* bare_svm_reset on non-active PC must be safe no-op */
    bare_svm_reset(&partial_pc);
#endif
    ExitProcess(0);
}
