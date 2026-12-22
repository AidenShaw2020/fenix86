/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_BOOT_H
#define FENIX86_BOOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BARE_BOOT_MAGIC 0x36385242u
#define BARE_BOOT_VERSION 22
#define BARE_MAX_RANGES 2048
#define BARE_AP_PAGES 16
#define BARE_DISK_OVERLAY_SPANS 24
#define BARE_DISPLAY_DTD_BYTES 18
#define BARE_DCE_HPD_COUNT 6

enum { BARE_UEFI = 1, BARE_BIOS };
enum { BARE_RESERVED, BARE_USABLE, BARE_ACPI_RECLAIM, BARE_ACPI_NVS, BARE_MMIO };
enum { BARE_PIXELS_NONE, BARE_PIXELS_RGBX, BARE_PIXELS_BGRX, BARE_VGA_TEXT,
       BARE_PIXELS_RGB565, BARE_PIXELS_BGR565 };

typedef struct {
    uint64_t base;
    uint64_t size;
} BareSpan;

typedef struct {
    BareSpan span;
    uint32_t kind;
    uint32_t reserved;
} BareRange;

typedef struct {
    BareSpan span;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint32_t format;
} BareFramebuffer;

typedef struct {
    uint16_t object_id;
    uint8_t ddc;
    uint8_t gpio; /* Verified DCE10 DDC pad, one-based. */
} BareDceConnector;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t firmware;
    uint32_t cpu_bits;
    uint64_t rsdp;
    BareFramebuffer framebuffer;
    BareSpan image;
    BareSpan memory;
    BareSpan rom;
    BareSpan video_rom;
    BareSpan disk;
    BareSpan ap_pages;
    uint32_t range_count;
    uint32_t flags;
    uint32_t guest_mib;
    uint32_t display_mmio;
    BareRange ranges[BARE_MAX_RANGES];
    uint32_t edid_bytes;
    uint8_t edid[256];
    BareSpan disk_overlay[BARE_DISK_OVERLAY_SPANS];
    uint32_t display_kind;
    uint8_t panel_dtd[BARE_DISPLAY_DTD_BYTES];
    uint16_t panel_ssc_mhz;
    uint32_t display_fb_offset;
    uint8_t display_aux[4]; /* DDI port B through E. Zero means no trusted AUX mapping. */
    uint8_t display_ddc[3]; /* DDI port B through D. One-based GPIO index, zero if unknown. */
    uint32_t display_pci;
    BareDceConnector dce_connectors[BARE_DCE_HPD_COUNT];
    uint32_t dce_unspread_vco_khz; /* Verified ATOM GPU PLL clock, zero if unknown or spread. */
    uint32_t disk_overlay_mib;
    bool persistent_disk;
    bool usb_optical;
    bool usb_floppy;
    bool fdc_floppy, fdc_floppy_write;
    BareSpan wake_page; /* Dedicated low-memory firmware wake entry page. */
    uint32_t display_i945_gtt; /* Mapped Mobile 945 translation-table BAR, or zero. */
    uint32_t display_ddi_ggtt; /* Mapped Skylake aperture translation entries, or zero. */
    uint32_t volume_id;
    bool local_disk, setup_test, setup_ftp, setup_debug;
    bool emmc_guest;
    uint32_t emmc_base;
} BareBoot;

_Static_assert(offsetof(BareBoot, ranges) == 168, "boot info layout");
_Static_assert(sizeof(BareBoot) <= UINT16_MAX, "boot info size field");

extern uintptr_t bare_scanout_root;
void bare_scanout_cache_init(void);
void bare_serial_init(void);
void bare_serial(const char *line);
void bare_serial_hex(uint64_t value);
void bare_timer_init(const BareBoot *boot);
void bare_timer_after_s3(void);
void bare_timer_retry_after_s3(const BareBoot *boot);
bool bare_timer_retry_without_audio_after_s3(const BareBoot *boot);
void bare_timer_retry_before_workers(const BareBoot *boot);
void bare_timer_before_workers(void);
bool bare_timer_fast(void);
uint32_t bare_timer_sync_limit(void);
void bare_timer_enable_shared(uint32_t limit);
const uint8_t *bare_acpi_table(const BareBoot *boot, const char *signature);
uint64_t bare_time_us(void);
void bare_load_idt(void);
void bare_set_interrupt_gate(uint8_t vector, void (*handler)(void));
bool bare_framebuffer_valid(const BareFramebuffer *fb);
bool bare_heap_init(BareSpan memory);

_Noreturn void bare_enter(const BareBoot *boot, uintptr_t page_root, uintptr_t stack_top);
_Noreturn void bare_runtime(const BareBoot *boot);
_Noreturn void bare_guest(const BareBoot *boot, const BareFramebuffer *framebuffer);
_Noreturn void bare_halt(void);
void bare_fault(void);

#endif
