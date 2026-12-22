// A single virtual PC on the bootstrap processor, run with VT-x.
#ifndef VM_H
#define VM_H

#include "vmx.h"
#include "x87_store.h"
#ifdef FENIX86_BUILD
#include "i386.h"
typedef struct {
    uint32_t base, size;
    uint8_t *memory;
} GuestVideoWindow;
#endif

typedef struct {
    uint8_t *ram;               // guest physical 0 .. ram_size, host-identity-mapped buffer
    uint64_t ram_size;
    guest_regs_t regs;
    bool launched;
#ifdef FENIX86_BUILD
    bool blocked, halted, a20_enabled, interrupted_event;
    bool chain_window;
    GuestVideoWindow video[2]; /* VGA framebuffer and WGPU RAM */
    CPUI386 *pc_cpu;
    int cpu_gen;
    uint32_t cr2;
#endif

    // last exit
    uint32_t exit_reason;
    uint64_t exit_qual;
    uint64_t exit_gpa;
    uint64_t exit_gla;
    uint32_t exit_instr_len;
    uint32_t exit_intr_info;
} vm_t;

// Host side: VMXON on this CPU. Returns NULL on success or an error string.
const char *vmx_host_init(void);

// Allocate guest RAM and build EPT + VMCS. The VGA window 0xA0000-0xBFFFF is left
// unmapped (EPT violations) unless vm_map() maps it.
const char *vm_create(vm_t *vm, void *ram, uint64_t ram_size);

// Map guest-physical [gpa, gpa+size) to host memory (4 KB granularity), or unmap
// it when host == NULL. Flushes EPT.
void vm_map(vm_t *vm, uint64_t gpa, void *host, uint64_t size, bool writable);

// The guest's cached translations gone (INVEPT, which takes the combined
// linear mappings too): what a CR3 load does on the real thing
void vm_flush_tlb(void);

// Let the guest's IN/OUT on `port` reach the hardware (trap = false), or exit again
void vm_io_trap(uint16_t port, bool trap);

// Map guest-physical [gpa, gpa+size) onto host-physical device memory, uncached
// whatever the guest's page tables say (the Atom's own VGA at A0000).
void vm_map_mmio(vm_t *vm, uint64_t gpa, uint64_t hpa, uint64_t size);

// Map guest-physical [gpa, gpa+size) onto host RAM write-combining, whatever
// the guest's page tables say: memory the GPU reads without snooping (the
// render channel's aperture), as a graphics card's aperture is.
void vm_map_wc(vm_t *vm, uint64_t gpa, void *host, uint64_t size);

// Real-mode reset state with CS:IP as given (CS base = cs << 4).
void vm_reset_real(vm_t *vm, uint16_t cs, uint16_t ip);

// Run until the next VM exit. Returns false if VM entry failed (vm->exit_reason
// then holds the VM-instruction error).
bool vm_run(vm_t *vm);
bool vm_x87_store_prepare(uint64_t *bits, bool wide, bool pop, WyseFxState *next);
void vm_x87_store_commit(const WyseFxState *next);

// Advance guest RIP past the exiting instruction.
void vm_skip_instr(vm_t *vm);
#ifdef FENIX86_BUILD
/* Scalar device I/O only; string instructions remain on the device emulator. */
bool bare_vmx_scalar_io(vm_t *vm, const CPU_CB *bus);
/* Bind the PC CPU model that owns the A20 gate and configured CPU profile. */
void bare_vmx_bind_pc_cpu(vm_t *vm, CPUI386 *cpu);
bool bare_vmx_reset_guest(vm_t *vm);
bool bare_vmx_rebind_host(vm_t *vm);

typedef enum {
    BARE_VMX_SLICE_YIELD,
    BARE_VMX_SLICE_HOST_INTERRUPT,
    BARE_VMX_SLICE_HALTED,
    BARE_VMX_SLICE_EXIT_PENDING,
    BARE_VMX_SLICE_FAILED
} BareVmxSliceResult;

/* timer_ticks uses the VMX preemption timer's hardware units. On HALTED the
 * HLT has retired; another slice enters only after a guest event is ready.
 * EXIT_PENDING preserves the VM-exit information for the caller to handle.
 * FAILED must not be retried on the same guest state. */
struct PC;
BareVmxSliceResult bare_vmx_run_slice(vm_t *vm, const struct PC *pc, uint32_t timer_ticks);
#endif


uint64_t vm_read(uint64_t field);
void vm_write(uint64_t field, uint64_t value);

#endif
