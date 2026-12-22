/* ACPI 1.0 fixed hardware and read-only fw_cfg for the guest SeaBIOS.
 * Tables are allocated/reserved/relocated by the BIOS table-loader, never
 * inserted into guest-owned RAM or arbitrary padding inside its ROM. */
#include "pc.h"
#include "acpi.h"
#include <stdio.h>
#include <string.h>
#include "acpi_tables.h"
#ifdef FENIX86_LAPTOP_ACPI
#define acpi_tables acpi_laptop_tables
#define acpi_rsdp acpi_laptop_rsdp
#define acpi_loader acpi_laptop_loader
#include "acpi_laptop_tables.h"
#undef acpi_tables
#undef acpi_rsdp
#undef acpi_loader
#endif
#ifdef FENIX86_BUILD
#include "blockdev.h"
#include "disk.h"
#include "pci.h"
#endif

static PC *machine;
static uint16_t selector,pm_status,pm_enable,pm_control;
#ifdef FENIX86_LAPTOP_ACPI
enum {
    LID_PRESENT = 1, LID_OPEN = 2, GPE_LID_CHANGED = 1, GPE_LID_ADDED = 2,
    GPE_AC_CHANGED = 4, GPE_BAT_CHANGED = 8,
    POWER_LATCH = 0x620, POWER_LATCH_END = POWER_LATCH + ACPI_BAT_FIELDS * 4,
    BATTERY_TRIP_BASE = 0x660, BATTERY_TRIP_END = BATTERY_TRIP_BASE + ACPI_BATTERY_COUNT * 4,
};
typedef struct {
    uint32_t point;
    int8_t side;
} AcpiBatteryTrip;

static bool laptop_profile;
static AcpiBatteryTrip battery_trip[ACPI_BATTERY_COUNT];
static AcpiBattery battery_latch;
static uint8_t battery_info_changed, battery_status_changed, adapter_added;
static uint8_t gpe_status, gpe_enable;
#endif
static uint32_t offset,last_us,timer_value;
static uint64_t timer_phase;
static uint8_t apm_command;
static unsigned enables,sleep_writes,fw_reads;
typedef struct { const char *name;const uint8_t *data;unsigned len; } fw_file;
#ifdef FENIX86_BUILD
static char bios_geometry[256];

/* Infer the translated head count from exact MBR endpoints on 63-sector
 * tracks. Ignore saturated CHS and keep existing BIOS defaults when the
 * partition table has no usable evidence or its entries disagree. */
static unsigned mbr_translated_heads(BlockDev *disk)
{
    uint8_t mbr[512];
    uint64_t sectors = blk_size(disk) / sizeof(mbr);
    if (!sectors || blk_pread(disk, 0, mbr, sizeof(mbr)) != sizeof(mbr) ||
        mbr[510] != 0x55 || mbr[511] != 0xaa)
        return 0;

    unsigned heads = 0;
    for (unsigned i = 0; i < 4; i++) {
        const uint8_t *entry = mbr + 446 + 16 * i;
        if (!entry[4] || entry[4] == 0xee) continue;
        uint32_t start, length;
        memcpy(&start, entry + 8, sizeof(start));
        memcpy(&length, entry + 12, sizeof(length));
        uint64_t end = (uint64_t)start + length;
        if (!start || !length || end > sectors) continue;

        for (unsigned j = 0; j < 2; j++) {
            const uint8_t *chs = entry + 1 + 4 * j;
            unsigned cylinder = chs[2] | ((chs[1] & 0xc0) << 2);
            unsigned sector = chs[1] & 63;
            unsigned head = chs[0];
            uint64_t lba = j ? end - 1 : start;
            if (!sector || cylinder == 1023 || head == 255) continue;
            if (lba % 63 + 1 != sector || lba / 63 < head) return 0;
            uint64_t tracks = lba / 63 - head;
            if (!cylinder) {
                if (tracks) return 0;
                continue;
            }
            uint64_t inferred = tracks / cylinder;
            if (tracks % cylinder || inferred <= head || inferred > 255 ||
                (heads && inferred != heads))
                return 0;
            heads = (unsigned)inferred;
        }
    }
    return heads > 16 ? heads : 0;
}
#endif

static fw_file files[]={
    {"etc/acpi/tables",acpi_tables,sizeof(acpi_tables)},
    {"etc/acpi/rsdp",acpi_rsdp,sizeof(acpi_rsdp)},
    {"etc/table-loader",acpi_loader,sizeof(acpi_loader)},
#ifdef FENIX86_BUILD
    {"bios-geometry", (const uint8_t *)bios_geometry, 0},
#endif
};
static unsigned file_count = 3;

#ifdef FENIX86_LAPTOP_ACPI
void acpi_select_laptop_profile(bool enabled)
{
    laptop_profile = enabled;
    files[0].data = enabled ? acpi_laptop_tables : acpi_tables;
    files[0].len = enabled ? sizeof(acpi_laptop_tables) : sizeof(acpi_tables);
    files[1].data = enabled ? acpi_laptop_rsdp : acpi_rsdp;
    files[1].len = enabled ? sizeof(acpi_laptop_rsdp) : sizeof(acpi_rsdp);
    files[2].data = enabled ? acpi_laptop_loader : acpi_loader;
    files[2].len = enabled ? sizeof(acpi_laptop_loader) : sizeof(acpi_loader);
}
#endif

#ifdef FENIX86_BUILD
static void fw_set_bios_geometry(PC *pc)
{
    unsigned length = 0;
    int devfn = pci_device_get_devfn(pc->pci_ide);
    for (unsigned i = 0; i < 4; i++) {
        if (ata_is_cdrom(i)) continue;
        BlockDev *disk = ata_get_dev(i);
        unsigned heads = mbr_translated_heads(disk);
        if (!heads) continue;
        uint64_t cylinders = blk_size(disk) / (512u * 63u * heads);
        if (!cylinders) continue;
        if (cylinders > 1024) cylinders = 1024;
        if (length) bios_geometry[length++] = '\n';
        /* SeaBIOS uses the PCI IDE controller, channel, and drive selector. */
        length += snprintf(bios_geometry + length, sizeof(bios_geometry) - length,
                           "/pci@i0cf8/ide@%x,%x/drive@%u/disk@%u %u %u 63",
                           devfn >> 3, devfn & 7, i / 2, i % 2,
                           (unsigned)cylinders, heads);
    }
    files[3].len = length;
    file_count = length ? 4 : 3;
}
#endif

static uint8_t directory_byte(unsigned p) {
    if (p<4) return p==3?file_count:0; // big-endian count
    p-=4;unsigned i=p/64,k=p%64;if (i>=file_count) return 0;
    if (k<4) return files[i].len>>(8*(3-k));
    if (k<6) return k==5?0x20+i:0;
    if (k<8) return 0;
    k-=8;return k<strlen(files[i].name)?files[i].name[k]:0;
}
static uint8_t fw_byte(void) {
    unsigned p=offset++;fw_reads++;
    if (selector==0) return p<4?"QEMU"[p]:0;
    if (selector==1) return p==0?1:0; // PIO supported, DMA not advertised
    if (selector==3) return p<8?(uint64_t)machine->phys_mem_size>>(p*8):0;
    if (selector==5 || selector==0x0f || selector==0x0e) return p==0?1:0;
    if (selector==0x19) return directory_byte(p);
    if (selector>=0x20 && selector<0x20+file_count) {
        const fw_file *f=&files[selector-0x20];return p<f->len?f->data[p]:0;
    }
    return 0;
}
static void sci_update(void) {
    bool pending = (pm_status & pm_enable & 0x0501) != 0;
#ifdef FENIX86_LAPTOP_ACPI
    pending |= (gpe_status & gpe_enable) != 0;
#endif
    if (machine) i8259_set_irq(machine->pic,9,(pm_control&1) && pending);
}
#ifdef FENIX86_LAPTOP_ACPI
bool acpi_guest_controls_power(void)
{
    return (pm_control & 1) != 0;
}

void acpi_power_button(void)
{
    pm_status |= 1u << 8;
    sci_update();
}

void acpi_set_lid_state(PC *pc, bool open, bool before_guest_start)
{
    const uint8_t state = LID_PRESENT | (open ? LID_OPEN : 0);
    if (pc->acpi_lid_state == state)
        return;
    if (pc == machine && (pc->acpi_lid_state || !before_guest_start))
        gpe_status |= pc->acpi_lid_state ? GPE_LID_CHANGED : GPE_LID_ADDED;
    pc->acpi_lid_state = state;
    if (pc == machine)
        sci_update();
}

static bool battery_trip_sample(AcpiBatteryTrip *trip, const uint32_t *battery)
{
    if (!trip->point)
        return false;
    if (!(battery[ACPI_BAT_STATUS] & 0x10)) {
        trip->side = 0;
        return false;
    }

    const uint32_t remaining = battery[ACPI_BAT_REMAINING];
    if (remaining == UINT32_MAX)
        return false;
    const int8_t side = (remaining > trip->point) - (remaining < trip->point);
    const bool reached = trip->side && side != trip->side;
    trip->side = side;
    return reached;
}

void acpi_set_power(PC *pc, const AcpiPower *power)
{
    if (pc == machine && pc->acpi_power_sampled) {
        if (pc->acpi_power.adapter != power->adapter) {
            adapter_added |= pc->acpi_power.adapter == ACPI_ADAPTER_UNKNOWN;
            gpe_status |= GPE_AC_CHANGED;
        }
        for (unsigned i = 0; i < ACPI_BATTERY_COUNT; ++i) {
            const uint32_t *old = pc->acpi_power.battery[i].value;
            const uint32_t *next = power->battery[i].value;
            if (memcmp(old, next, ACPI_BAT_STATE * sizeof(*old)))
                battery_info_changed |= 1u << i;
            const bool reached_trip = battery_trip_sample(&battery_trip[i], next);
            if (reached_trip || memcmp(old + ACPI_BAT_STATE, next + ACPI_BAT_STATE,
                                      (ACPI_BAT_FIELDS - ACPI_BAT_STATE) * sizeof(*old)))
                battery_status_changed |= 1u << i;
        }
        if (battery_info_changed || battery_status_changed)
            gpe_status |= GPE_BAT_CHANGED;
    }
    pc->acpi_power_sampled = true;
    pc->acpi_power = *power;
    if (pc == machine)
        sci_update();
}
#endif
/* Keep fractional ticks across samples, including the 24-bit wrap.
 * The high bit changes twice per cycle. Latch TMR_STS even when a
 * delayed dispatch crosses both edges before the next register read. */
#define PM_HZ 3579545u
#define PM_EDGE (UINT64_C(0x800000) * 1000000u)

void acpi_step(void) {
    if (!machine) return;
    uint32_t now = get_uticks();
    uint64_t advance = (uint64_t)(uint32_t)(now - last_us) * PM_HZ;
    last_us = now;
    uint64_t edge = timer_phase < PM_EDGE ? PM_EDGE : 2 * PM_EDGE;
    timer_phase += advance;
    if (timer_phase >= edge) {
        pm_status |= 1;
        if (timer_phase >= 2 * PM_EDGE)
            timer_phase %= 2 * PM_EDGE;
        sci_update();
    }
    timer_value = (uint32_t)(timer_phase / 1000000u);
}

uint32_t acpi_timer_delay_us(void) {
    acpi_step();
    uint64_t edge = timer_phase < PM_EDGE ? PM_EDGE : 2 * PM_EDGE;
    return (uint32_t)((edge - timer_phase + PM_HZ - 1) / PM_HZ);
}
void acpi_reset(PC *pc) {
    machine=pc;selector=offset=0;pm_status=pm_enable=pm_control=0;
#ifdef FENIX86_LAPTOP_ACPI
    gpe_status = gpe_enable = 0;
    battery_info_changed = battery_status_changed = adapter_added = 0;
    battery_latch = (AcpiBattery){0};
    memset(battery_trip, 0, sizeof(battery_trip));
#endif
#ifdef FENIX86_BUILD
    fw_set_bios_geometry(pc);
#endif
    last_us=get_uticks();timer_phase=timer_value=0;apm_command=0;
    enables=sleep_writes=fw_reads=0;sci_update();
}
bool acpi_io_read(uint16_t port,unsigned size,uint32_t *value) {
    if (port==0x511 && size==1) { *value=fw_byte();return true; }
    if (port==0xb2 && size==1) { *value=apm_command;return true; }
#ifdef FENIX86_LAPTOP_ACPI
    if (laptop_profile && size==4 && port>=BATTERY_TRIP_BASE && port<BATTERY_TRIP_END && !(port & 3)) {
        *value=battery_trip[(port-BATTERY_TRIP_BASE)/4].point;
        return true;
    }
    const unsigned acpi_limit = laptop_profile ? POWER_LATCH_END : 0x640;
#else
    const unsigned acpi_limit = 0x640;
#endif
    if (port<0x600 || (unsigned)port+size>acpi_limit || (size!=1 && size!=2 && size!=4)) return false;
    acpi_step();uint32_t v=0;
    for (unsigned i=0;i<size;i++) {
        unsigned p=port-0x600+i;uint8_t b=0;
        /* DSDT SBAU._STA reads the fixed Sound Blaster presence bit. */
        if (p==0x0c && machine && machine->sb16_enabled) b=1;
        if (p==0x0d && machine) b=machine->floppy_drives;
#ifdef FENIX86_LAPTOP_ACPI
        if (laptop_profile) {
            if (p==0x0e && machine) b=machine->acpi_lid_state;
            if (p==0x10) b=gpe_status;
            if (p==0x11) b=gpe_enable;
            if (p==0x12 && machine) b=machine->acpi_power.adapter;
            if (p==0x13) { b=adapter_added; adapter_added=0; }
            if (p==0x14) { b=battery_info_changed; battery_info_changed=0; }
            if (p==0x15) { b=battery_status_changed; battery_status_changed=0; }
            if (machine && p>=0x18 && p<0x18+ACPI_BATTERY_COUNT)
                b=machine->acpi_power.battery[p-0x18].value[ACPI_BAT_STATUS];
            if (p>=POWER_LATCH-0x600) {
                const unsigned byte = p-(POWER_LATCH-0x600);
                b=battery_latch.value[byte/4]>>(8*(byte%4));
            }
        }
#endif
        if (p<2) b=pm_status>>(8*p);
        else if (p<4) b=pm_enable>>(8*(p-2));
        else if (p<6) b=pm_control>>(8*(p-4));
        else if (p>=8 && p<12) b=timer_value>>(8*(p-8));
        v|=(uint32_t)b<<(8*i);
    }
    *value=v;return true;
}
bool acpi_io_write(uint16_t port,unsigned size,uint32_t value) {
    if (port==0x510 && size==2) { selector=value;offset=0;return true; }
    if (port==0x511 && size==1) return true;
    if (port==0xb2 && size==1) {
        apm_command=value;
        if (value==0xf1) { pm_control|=1;enables++;printf("acpi: OS enabled SCI\n"); }
        if (value==0xf0) pm_control&=~1;
        sci_update();return true;
    }
#ifdef FENIX86_LAPTOP_ACPI
    if (laptop_profile && size==4 && port>=BATTERY_TRIP_BASE && port<BATTERY_TRIP_END && !(port & 3)) {
        if (machine && value<=INT32_MAX) {
            const unsigned slot = (port-BATTERY_TRIP_BASE)/4;
            battery_trip[slot] = (AcpiBatteryTrip){.point = value};
            /* Establish the side without generating an SCI on programming. */
            battery_trip_sample(&battery_trip[slot], machine->acpi_power.battery[slot].value);
        }
        return true;
    }
#endif
    if (port<0x600 || (unsigned)port+size>0x640 || (size!=1 && size!=2 && size!=4)) return false;
    acpi_step();uint16_t cnt=pm_control;bool cnt_written=false;
    for (unsigned i=0;i<size;i++) {
        unsigned p=port-0x600+i;uint8_t b=value>>(8*i);
        if (p<2) pm_status&=~((uint16_t)b<<(8*p)); // W1C
        else if (p<4) { unsigned sh=8*(p-2);pm_enable=(pm_enable&~(0xffu<<sh))|((uint16_t)b<<sh); }
        else if (p<6) { unsigned sh=8*(p-4);cnt=(cnt&~(0xffu<<sh))|((uint16_t)b<<sh);cnt_written=true; }
#ifdef FENIX86_LAPTOP_ACPI
        else if (laptop_profile && p==0x10) gpe_status&=~b;
        else if (laptop_profile && p==0x11) gpe_enable=b&(GPE_LID_CHANGED|GPE_LID_ADDED|GPE_AC_CHANGED|GPE_BAT_CHANGED);
        else if (laptop_profile && p==0x17 && machine && b<ACPI_BATTERY_COUNT)
            battery_latch=machine->acpi_power.battery[b];
#endif
    }
    if (cnt_written) {
        pm_control=(cnt&0x1c00)|(pm_control&1); // SLP_EN write-only, SCI_EN read-only
        if (cnt&0x2000) {
            unsigned type=(cnt>>10)&7;sleep_writes++;
            /* Match _S5 and the PIIX4 fixed-hardware interface used by
             * SeaBIOS APM. Both ACPI and legacy APM reach the same S5. */
            printf("acpi: SLP_EN, type %u%s\n",type,type==0?" (S5 shutdown)":" unsupported");
            if (type==0) {
                machine->poweroff_s5 = 1;
                pc_request_poweroff(machine);
            }
        }
    }
    sci_update();return true;
}
void acpi_report(void) {
    acpi_step();
    printf("acpi: PM 0600, status %04x enable %04x control %04x timer %06x, SCI enables %u sleep writes %u fw reads %u\n",
           pm_status,pm_enable,pm_control,timer_value,enables,sleep_writes,fw_reads);
    if (!machine) return;
    /* Read-only verification of the RSDP actually installed by SeaBIOS. */
    for (unsigned p=0xe0000;p+20<=0x100000;p+=16) {
        const uint8_t *r=(const uint8_t *)machine->phys_mem+p;
        if (memcmp(r,"RSD PTR ",8)) continue;
        unsigned sum=0;for (unsigned i=0;i<20;i++) sum+=r[i];
        uint32_t rsdt;memcpy(&rsdt,r+16,4);
        printf("acpi: RSDP at %05x checksum %s, RSDT %08x\n",p,(sum&255)?"BAD":"PASS",rsdt);
    }
}
