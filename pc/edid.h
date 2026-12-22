#ifndef GUEST_EDID_H
#define GUEST_EDID_H
#include <stdint.h>
#include <stdbool.h>
unsigned edid_valid_bytes(const uint8_t *data,unsigned len);
typedef struct {
    unsigned width, height, horizontal_total, vertical_total, clock_khz;
    unsigned horizontal_sync_start, horizontal_sync_end;
    unsigned vertical_sync_start, vertical_sync_end;
} EdidTiming;
bool edid_detailed_timing(const uint8_t *descriptor, EdidTiming *timing);
bool edid_preferred_timing(const uint8_t *data,unsigned len,EdidTiming *timing);
bool guest_edid_set(const uint8_t *data,unsigned len);
bool guest_edid_available(void);
const uint8_t *guest_edid_page(void);
uint32_t guest_edid_read(unsigned offset,unsigned size);
bool guest_vga_bind(uint8_t *rom,unsigned size,uint32_t bdf);
#endif
