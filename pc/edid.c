/* Read-only PCI VGA BAR2. SeaVGABIOS exports this through VBE/DDC 4F15h. */
#include "edid.h"
#include <string.h>
static uint8_t page[4096] __attribute__((aligned(4096)));
unsigned edid_valid_bytes(const uint8_t *data,unsigned len) {
    static const uint8_t magic[8]={0,255,255,255,255,255,255,0};
    if (!data || len<128 || memcmp(data,magic,8)) return 0;
    unsigned sum=0;for (unsigned i=0;i<128;i++) sum+=data[i];
    if (sum&255) return 0;
    unsigned blocks=1;
    if (data[126] && len>=256) {
        sum=0;for (unsigned i=128;i<256;i++) sum+=data[i];
        if (!(sum&255)) blocks=2;
    }
    return 128*blocks;
}
bool edid_detailed_timing(const uint8_t *d, EdidTiming *timing)
{
    const unsigned clock = (d[0] | (unsigned)d[1] << 8) * 10;
    const unsigned width = d[2] | (unsigned)(d[4] & 0xf0) << 4;
    const unsigned height = d[5] | (unsigned)(d[7] & 0xf0) << 4;
    const unsigned hblank = d[3] | (unsigned)(d[4] & 0x0f) << 8;
    const unsigned vblank = d[6] | (unsigned)(d[7] & 0x0f) << 8;
    const unsigned hsync_offset = d[8] | (unsigned)(d[11] & 0xc0) << 2;
    const unsigned hsync_width = d[9] | (unsigned)(d[11] & 0x30) << 4;
    const unsigned vsync_offset = (d[10] >> 4) | (unsigned)(d[11] & 0x0c) << 2;
    const unsigned vsync_width = (d[10] & 0x0f) | (unsigned)(d[11] & 0x03) << 4;
    if (!clock || width < 64 || height < 64 || (d[17] & 0xe0) ||
        !hsync_width || !vsync_width || hsync_offset + hsync_width > hblank ||
        vsync_offset + vsync_width > vblank)
        return false;

    *timing = (EdidTiming){
        .width = width, .height = height, .clock_khz = clock,
        .horizontal_total = width + hblank, .vertical_total = height + vblank,
        .horizontal_sync_start = width + hsync_offset,
        .horizontal_sync_end = width + hsync_offset + hsync_width,
        .vertical_sync_start = height + vsync_offset,
        .vertical_sync_end = height + vsync_offset + vsync_width,
    };
    return true;
}

bool edid_preferred_timing(const uint8_t *data, unsigned len, EdidTiming *timing)
{
    return edid_valid_bytes(data, len) && data[18] == 1 &&
           (data[19] >= 4 || (data[24] & 2)) && edid_detailed_timing(data + 54, timing);
}

bool guest_edid_set(const uint8_t *data,unsigned len) {
    unsigned bytes=edid_valid_bytes(data,len);
    if (!bytes) return false;
    unsigned blocks=bytes/128;
    unsigned sum;
    memset(page,0,sizeof(page));memcpy(page,data,bytes);
    /* SeaVGABIOS can return two 128-byte blocks. Advertise only those. */
    if (page[126]!=blocks-1) {
        page[126]=blocks-1;page[127]=0;sum=0;
        for (unsigned i=0;i<127;i++) sum+=page[i];page[127]=-sum;
    }
    return true;
}
const uint8_t *guest_edid_page(void) { return page; }
bool guest_edid_available(void) { return page[1] == 255; }
/* This ROM is entered by the legacy BIOS with AX=0, instead of its PCI BDF.
 * Seed its existing VgaBDF variable so standard SeaVGABIOS reads BAR0/BAR2.
 * Match the supported ROM's instructions/data; never patch an unknown ROM. */
bool guest_vga_bind(uint8_t *rom,unsigned size,uint32_t bdf) {
    static const uint8_t read_bdf[]={0x2e,0x66,0x8b,0x0e,0x94,0x98};
    static const uint8_t pci_id[]={0x50,0x43,0x49,0x52,0x34,0x12,0x11,0x11};
    if (!rom || (size!=39936 && size!=40448) || bdf>65535 ||
        rom[0]!=0x55 || rom[1]!=0xaa || (unsigned)rom[2]*512!=size ||
        memcmp(rom+0x36b4,read_bdf,sizeof(read_bdf)) ||
        memcmp(rom+0x98a0,pci_id,sizeof(pci_id)) ||
        memcmp(rom+0x9894,"\xff\xff\xff\xff",4)) return false;
    unsigned sum=0;
    for (unsigned i=0;i<size;i++) sum+=rom[i];
    if (sum&255) return false;
    unsigned previous=4*255;
    memcpy(rom+0x9894,&bdf,4);
    unsigned next=rom[0x9894]+rom[0x9895];
    rom[size-1]+=(uint8_t)(previous-next);
    return true;
}
uint32_t guest_edid_read(unsigned off,unsigned size) {
    uint32_t v=0;for (unsigned i=0;i<size && i<4;i++)
        v|=(uint32_t)(off+i<4096?page[off+i]:255)<<(8*i);
    return v;
}
