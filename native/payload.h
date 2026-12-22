/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_PAYLOAD_H
#define FENIX86_PAYLOAD_H

#include "boot.h"

#define BARE_PAYLOAD_MAGIC 0x33443842u
#define BARE_EMMC_MAGIC 0x4d453842u /* B8EM: eMMC guest container */
#define BARE_HEAP_OVERHEAD_MIB 32u
#define BARE_VOODOO2_HEAP_MIB 112u
#define BARE_MAX_DISK (64u * 1024u * 1024u)
#define BARE_EXTERNAL_IDE 1u
#define BARE_EXTERNAL_ATAPI 2u
#define BARE_INLINE_HDD 4u
#define BARE_INLINE_FDD 8u
#define BARE_HDA_AUDIO 16u
#define BARE_ETHERNET 32u
#define BARE_EXTERNAL_AHCI 64u
#define BARE_EXTERNAL_NVME 128u
#define BARE_USB_KEYBOARD 256u
#define BARE_EXTERNAL_USB 512u
#define BARE_USB_MOUSE 1024u
#define BARE_NT5_PROFILE 2048u
#define BARE_VOODOO2 4096u
#define BARE_DISPLAY_AUDIO 8192u
#define BARE_SETTINGS_DISK 16384u
#define BARE_SMT_DISPLAY 32768u
#define BARE_X86_TRANSLATE 65536u
#define BARE_X86_TRANSLATE_PROFILE 131072u
#define BARE_X86_BLOCKS 262144u
#define BARE_X86_DIRECT_MOV 524288u
#define BARE_X86_DIRECT_RMW 1048576u
/* The original AMD-V opt-in also selects VT-x on Intel. */
#define BARE_GUEST_HARDWARE 2097152u
#define BARE_FAST_HOST_TIMING 4194304u
#define BARE_RENDER_RECTANGLES 8388608u
#define BARE_LARGE_DISK_OVERLAY 16777216u
#define BARE_EXPERIMENTAL_GEN8 33554432u
/* Index into the ordered workspace sizes. Zero preserves existing payloads. */
#define BARE_WGPU_WORKSPACE_SHIFT 26u
#define BARE_WGPU_WORKSPACE_MASK (3u << BARE_WGPU_WORKSPACE_SHIFT)
#define BARE_WGPU_SMP (1u << 28)
#define BARE_PCI_GAMES (1u << 29)
#define BARE_USB_AUDIO (1u << 30)
#define BARE_NATIVE_DISPLAY (1u << 31)
#define BARE_LARGE_OVERLAY_MIB 32u
#define BARE_PAYLOAD_OVERLAY_SHIFT 16u
#define BARE_PAYLOAD_PERSISTENT_DISK (1u << 15)
#define BARE_PAYLOAD_USB_OPTICAL (1u << 31)
#define BARE_PAYLOAD_USB_FLOPPY (1u << 30)
#define BARE_PAYLOAD_FDC_FLOPPY (1u << 29)
#define BARE_PAYLOAD_FDC_WRITE (1u << 28)
#define BARE_PAYLOAD_FLOPPY_MASK (BARE_PAYLOAD_USB_FLOPPY | BARE_PAYLOAD_FDC_FLOPPY)
#define BARE_PAYLOAD_MEDIA_MASK (BARE_PAYLOAD_USB_OPTICAL | BARE_PAYLOAD_FLOPPY_MASK | BARE_PAYLOAD_FDC_WRITE)
#define BARE_PAYLOAD_LOCAL (1u << 14)
#define BARE_PAYLOAD_TEST (1u << 13)
#define BARE_PAYLOAD_GUEST_MIB_MASK 0x1fffu
#define BARE_AUDIO_FLAGS (BARE_HDA_AUDIO | BARE_DISPLAY_AUDIO)
#define BARE_EXTERNAL_PCI (BARE_EXTERNAL_AHCI | BARE_EXTERNAL_NVME)
#define BARE_EXTERNAL_DISKS (BARE_EXTERNAL_IDE | BARE_EXTERNAL_PCI | BARE_EXTERNAL_USB)
#define BARE_USE_XHCI (BARE_USB_KEYBOARD | BARE_USB_MOUSE | BARE_EXTERNAL_USB | BARE_USB_AUDIO)
#define BARE_INLINE_TYPE (BARE_INLINE_HDD | BARE_INLINE_FDD)

typedef struct {
    uint32_t magic;
    uint32_t rom_size;
    uint32_t video_rom_size;
    uint32_t disk_size;
    uint32_t flags;
    /* Low 13 bits are guest RAM. Bits 13 and 14 select setup tests or local storage.
     * Bit 15 enables a prepared companion disk.
     * Bit 28 enables host FDC writes. Bits 29–31 select host FDC floppy, USB floppy
     * and USB optical. Bits 16–27 set the overlay size. */
    uint32_t memory_mib;
} BarePayload;

static inline size_t bare_payload_bytes(const BarePayload *payload)
{
    uint32_t external = payload->flags & BARE_EXTERNAL_DISKS;
    unsigned guest_mib = payload->memory_mib & BARE_PAYLOAD_GUEST_MIB_MASK;
    unsigned overlay_mib = (payload->memory_mib & ~BARE_PAYLOAD_MEDIA_MASK) >> BARE_PAYLOAD_OVERLAY_SHIFT;
    const bool emmc = payload->magic == BARE_EMMC_MAGIC;
    const bool persistent = (payload->memory_mib & BARE_PAYLOAD_PERSISTENT_DISK) != 0;
    if ((!emmc && payload->magic != BARE_PAYLOAD_MAGIC) ||
        (emmc && (external || payload->disk_size ||
                  (persistent == !!(payload->flags & BARE_LARGE_DISK_OVERLAY)) ||
                  (payload->flags & (BARE_SETTINGS_DISK | BARE_INLINE_TYPE | BARE_PCI_GAMES)) ||
                  (payload->memory_mib & (BARE_PAYLOAD_LOCAL | BARE_PAYLOAD_TEST)))) ||
        payload->rom_size < 16 || payload->rom_size > 256u * 1024u ||
        payload->video_rom_size > 128u * 1024u ||
        payload->disk_size > BARE_MAX_DISK || (payload->disk_size & 511) ||
        (payload->flags & ~(BARE_EXTERNAL_DISKS | BARE_EXTERNAL_ATAPI | BARE_INLINE_TYPE |
                            BARE_AUDIO_FLAGS | BARE_ETHERNET | BARE_USE_XHCI | BARE_NT5_PROFILE |
                            BARE_VOODOO2 | BARE_SETTINGS_DISK | BARE_SMT_DISPLAY |
                            BARE_X86_TRANSLATE | BARE_X86_TRANSLATE_PROFILE |
                            BARE_X86_BLOCKS | BARE_X86_DIRECT_MOV | BARE_X86_DIRECT_RMW |
                            BARE_GUEST_HARDWARE | BARE_FAST_HOST_TIMING | BARE_RENDER_RECTANGLES |
                            BARE_WGPU_WORKSPACE_MASK | BARE_LARGE_DISK_OVERLAY | BARE_EXPERIMENTAL_GEN8 |
                            BARE_WGPU_SMP | BARE_PCI_GAMES | BARE_NATIVE_DISPLAY)) ||
        ((payload->flags & BARE_PCI_GAMES) && !(external & BARE_EXTERNAL_PCI)) ||
        ((payload->flags & BARE_USB_AUDIO) && !(payload->flags & BARE_HDA_AUDIO)) ||
        ((payload->flags & (BARE_EXPERIMENTAL_GEN8 | BARE_WGPU_WORKSPACE_MASK | BARE_WGPU_SMP)) &&
         !(payload->flags & BARE_RENDER_RECTANGLES)) ||
        ((payload->memory_mib & BARE_PAYLOAD_USB_OPTICAL) &&
         (payload->flags & BARE_EXTERNAL_ATAPI)) ||
        ((payload->memory_mib & BARE_PAYLOAD_FDC_WRITE) &&
         !(payload->memory_mib & BARE_PAYLOAD_FDC_FLOPPY)) ||
        ((payload->memory_mib & BARE_PAYLOAD_FLOPPY_MASK) == BARE_PAYLOAD_FLOPPY_MASK) ||
        ((payload->memory_mib & BARE_PAYLOAD_FLOPPY_MASK) && payload->disk_size &&
         !(payload->flags & BARE_INLINE_HDD)) ||
        ((payload->memory_mib & BARE_PAYLOAD_LOCAL) &&
         (external || payload->disk_size || (payload->memory_mib & (BARE_PAYLOAD_TEST | BARE_PAYLOAD_PERSISTENT_DISK)))) ||
        ((payload->memory_mib & BARE_PAYLOAD_TEST) &&
         ((payload->flags & ~BARE_RENDER_RECTANGLES) != (BARE_INLINE_FDD | BARE_ETHERNET | BARE_HDA_AUDIO | BARE_USB_AUDIO |
                             BARE_USB_KEYBOARD | BARE_USB_MOUSE | BARE_VOODOO2) ||
          payload->memory_mib != (BARE_PAYLOAD_TEST | 32) || payload->disk_size != 1440 * 1024)) ||
        (external & (external - 1)) ||
        (external && payload->disk_size) ||
        ((payload->memory_mib & BARE_PAYLOAD_PERSISTENT_DISK) &&
         !external && !emmc) ||
        (payload->flags & BARE_INLINE_TYPE) == BARE_INLINE_TYPE ||
        ((payload->flags & BARE_INLINE_TYPE) && !payload->disk_size) ||
        ((payload->flags & BARE_INLINE_FDD) &&
         (payload->disk_size < 160u * 1024u || payload->disk_size > 2880u * 1024u)) ||
        guest_mib < 4 || guest_mib > 256 ||
        (overlay_mib && (!(payload->flags & BARE_LARGE_DISK_OVERLAY) || (!external && !emmc) ||
                         (overlay_mib != 64 && overlay_mib != 128))))
        return 0;
    return sizeof(*payload) + payload->rom_size + payload->video_rom_size + payload->disk_size;
}

static inline bool bare_payload_bind(BareBoot *boot, BareSpan span)
{
    if (span.size < sizeof(BarePayload) ||
        span.base > UINTPTR_MAX || span.size > UINTPTR_MAX - span.base)
        return false;
    const BarePayload *payload = (const void *)(uintptr_t)span.base;
    size_t bytes = bare_payload_bytes(payload);
    if (!bytes || bytes > span.size)
        return false;
    uint64_t base = span.base + sizeof(*payload);
    boot->rom = (BareSpan){base, payload->rom_size};
    base += payload->rom_size;
    boot->video_rom = (BareSpan){base, payload->video_rom_size};
    base += payload->video_rom_size;
    boot->disk = (BareSpan){base, payload->disk_size};
    if (payload->magic == BARE_EMMC_MAGIC && boot->firmware != BARE_UEFI)
        return false;
    boot->emmc_guest = payload->magic == BARE_EMMC_MAGIC;
    boot->emmc_base = 0;
    boot->flags = payload->flags;
    boot->guest_mib = payload->memory_mib & BARE_PAYLOAD_GUEST_MIB_MASK;
    boot->local_disk = (payload->memory_mib & BARE_PAYLOAD_LOCAL) != 0;
    boot->setup_test = (payload->memory_mib & BARE_PAYLOAD_TEST) != 0;
    boot->persistent_disk = (payload->memory_mib & BARE_PAYLOAD_PERSISTENT_DISK) != 0;
    boot->usb_optical = (payload->memory_mib & BARE_PAYLOAD_USB_OPTICAL) != 0;
    boot->usb_floppy = (payload->memory_mib & BARE_PAYLOAD_USB_FLOPPY) != 0;
    boot->fdc_floppy = (payload->memory_mib & BARE_PAYLOAD_FDC_FLOPPY) != 0;
    boot->fdc_floppy_write = (payload->memory_mib & BARE_PAYLOAD_FDC_WRITE) != 0;
    boot->disk_overlay_mib = (payload->memory_mib & ~BARE_PAYLOAD_MEDIA_MASK) >> BARE_PAYLOAD_OVERLAY_SHIFT;
    if (!boot->disk_overlay_mib && (boot->flags & BARE_LARGE_DISK_OVERLAY))
        boot->disk_overlay_mib = BARE_LARGE_OVERLAY_MIB;
    return true;
}

static inline unsigned bare_wgpu_workspace_mib(uint32_t flags)
{
    static const uint8_t sizes[] = {1, 32, 64, 128};
    return (flags & BARE_RENDER_RECTANGLES) ?
        sizes[(flags & BARE_WGPU_WORKSPACE_MASK) >> BARE_WGPU_WORKSPACE_SHIFT] : 0;
}

static inline unsigned bare_overlay_heap_mib(unsigned overlay_mib)
{
    /* Sector headers, batch alignment and the last batch of two disks. */
    return overlay_mib + overlay_mib / 16;
}

static inline size_t bare_payload_heap_bytes(const BareBoot *boot)
{
    unsigned graphics_mib = (boot->flags & BARE_VOODOO2) ? BARE_VOODOO2_HEAP_MIB : 0;
    unsigned render_mib = bare_wgpu_workspace_mib(boot->flags);
    /* Preserve an independent 1024x768 BGRA scanout under the OSD across S3. */
    if (render_mib)
        render_mib += 4;
    unsigned overlay_mib = bare_overlay_heap_mib(boot->disk_overlay_mib);
    return (size_t)(boot->guest_mib + BARE_HEAP_OVERHEAD_MIB + graphics_mib + render_mib + overlay_mib) << 20;
}

/* eMMC guests have neither an embedded image nor the local-disk flag.
 * Try the guarded host clock for both overlay and persistent eMMC boots. */
static inline bool bare_default_host_timing(const BareBoot *boot)
{
    return !boot->setup_ftp &&
           (boot->local_disk || boot->emmc_guest || boot->setup_test || boot->disk.size);
}

#endif
