/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../../pc/ide.c"

static unsigned char ram[2 << 20];
static long bytes = sizeof ram;
static unsigned pci_cmd, irqs, fail_read;
uint8_t pci_device_get_config8(PCIDevice *d, uint8_t addr)
{
    assert(d && addr == 4);
    return pci_cmd;
}
uint64_t time_us_64(void) { return 1; }
uint32_t time_us_32(void) { return 1; }
static void irq(void *p, int n, int level)
{
    if (level)
        irqs++;
}
static uint64_t capacity(BlockDev *d) { return 1 << 20; }
static int seek_test(BlockDev *d, uint64_t pos)
{
    d->pos = pos;
    return 0;
}
static int read_test(BlockDev *d, void *buf, unsigned n)
{
    if (fail_read)
        return -1;
    for (unsigned i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = (d->pos + i) / 17;
    d->pos += n;
    return n;
}
static void check_model(const IDEState *drive, const char *model)
{
    size_t n = strlen(model);
    for (unsigned i = 0; i < 40; ++i)
        assert(drive->atapi_buf[54 + (i ^ 1)] == (i < n ? model[i] : ' '));
}

int main(void)
{
    static IDEIFState b;
    static IDEState cd;
    BlockDev dev = {.read = read_test, .seek = seek_test, .size = capacity, .readonly = 1};
    b.set_irq = irq;
    cd.dev = &dev;
    cd.ide_if = &b;
    cd.drive_kind = IDE_CD;
    static IDEState disk;
    disk.ide_if = &b;
    disk.dev = &dev;
    disk.heads = disk.cur_heads = 16;
    disk.sectors = disk.cur_sectors = 63;
    disk.nb_sectors = 1024;
    ide_identify(&disk);
    check_model(&disk, "Fenix86 HARDDISK");
    ide_atapi_identify(&cd);
    check_model(&cd, "Fenix86 CD-ROM");
    memset(cd.atapi_buf, 0, 12);
    cd.atapi_buf[0] = GPCMD_INQUIRY;
    cd.atapi_buf[4] = 36;
    cd.lcyl = 36;
    ide_atapi_cmd(&cd);
    assert(!memcmp(cd.atapi_buf + 8, "Fenix86 Fenix86 CD-ROM  ", 24));
    ide_transfer_stop(&cd);
    cd.lcyl = 0;
    for (unsigned t = 0; t < 10; t++) {
        memset(ram, 0xa5, sizeof ram);
        uint32_t prds[] = {0x2000, 34, 0x100000, 0x80000000u | 20446};
        if (t == 1)
            prds[0] = 0xa0000;
        if (t == 2)
            prds[0] = 0xfffe;
        if (t == 3)
            prds[2] = sizeof ram - 8;
        if (t == 4)
            prds[3] = 0x80000002;
        memcpy(ram + 0x1000, prds, sizeof prds);
        b.bm = (IDEBusMaster){.pci = (PCIDevice *)&b,
                              .ram = ram,
                              .ram_size = &bytes,
                              .table = 0x1000,
                              .command = BM_START | (t == 5 ? 0 : BM_FROM_DISK),
                              .status = BM_ACTIVE};
        irqs = 0;
        pci_cmd = t == 6 ? 0 : 4;
        fail_read = t == 7;
        cd.feature = 1;
        cd.status = 0;
        if (t == 8) {
            memset(cd.atapi_buf, 0x55, 64);
            ide_atapi_reply_start(&cd, 64, 64);
        } else
            ide_atapi_cmd_read(&cd, 3, 10, 2048);
        assert(b.bm.drive == &cd && !irqs);
        ide_bmdma_poll(&b);
        if (t == 9) {
            assert(b.bm.drive);
            ide_bmdma_reset(&b);
            assert(!b.bm.drive && !b.bm.regions);
            continue;
        }
        if (!t) {
            assert(b.bm.drive);
            ide_bmdma_poll(&b);
        }
        assert(!b.bm.drive && !b.bm.regions && irqs == 1 && (cd.nsector & 7) == 3);
        if (t && t != 8) {
            assert((b.bm.status & BM_ERROR) && (cd.status & ERR_STAT));
            assert(ram[0x2000] == 0xa5 && ram[0x100000] == 0xa5);
        } else {
            unsigned n = t == 8 ? 64 : 20480;
            for (unsigned i = 0; i < n; i++)
                assert(ram[i < 34 ? 0x2000 + i : 0x100000 + i - 34] ==
                       (t == 8 ? 0x55 : (unsigned char)((6144 + i) / 17)));
            assert(ram[0x2000 + 34] == 0xa5 && ram[0x100000 + n - 34] == 0xa5);
        }
    }
    assert(g_ide_dma_completed == 2);
    /* A polled packet request must not look like a completed transfer. */
    uint32_t last = 0x80000000u | (2048 - 34);
    memcpy(ram + 0x100c, &last, sizeof last);
    b.bm.table = 0x1000;
    b.bm.status = 0;
    b.cur_drive = &cd;
    cd.feature = 1;
    irqs = 0;
    idecd_exec_cmd(&cd, WIN_PACKETCMD);
    assert(!irqs && !(b.bm.status & BM_INTR) && (cd.status & DRQ_STAT));
    uint8_t cmd[12] = {GPCMD_READ_10, 0, 0, 0, 0, 3, 0, 0, 1};
    assert(ide_data_write_string(&b, cmd, 2, 6) == 6);
    assert(!irqs && !(b.bm.status & BM_INTR) && b.bm.drive == &cd);
    b.bm.port = 0xc000;
    uint32_t start = BM_FROM_DISK | BM_START;
    assert(ide_bmdma_io(&b, 0xc000, 1, true, &start));
    assert(irqs == 1 && (b.bm.status & BM_INTR) && g_ide_dma_completed == 3);
    uint32_t v = 0;
    assert(ide_bmdma_io(&b, 0xc002, 2, false, &v) && v == BM_INTR);
    assert(ide_bmdma_io(&b, 0xc000, 4, false, &v) && v == (start | (BM_INTR << 16)));
    v = BM_INTR;
    assert(ide_bmdma_io(&b, 0xc002, 2, true, &v) && !(b.bm.status & BM_INTR));
    cd.feature = 3;
    cd.nsector = 0x42;
    idecd_exec_cmd(&cd, WIN_SETFEATURES);
    assert(!(cd.status & ERR_STAT) && cd.dma_mode == 6);
    ide_atapi_identify(&cd);
    assert(cd.atapi_buf[176] == 7 && cd.atapi_buf[177] == 4);
    cd.nsector = 0x43;
    idecd_exec_cmd(&cd, WIN_SETFEATURES);
    assert((cd.status & ERR_STAT) && cd.dma_mode == 6);
    cd.nsector = 8;
    idecd_exec_cmd(&cd, WIN_SETFEATURES);
    assert(!(cd.status & ERR_STAT) && cd.dma_mode == 0);
    ide_atapi_identify(&cd);
    assert(!cd.atapi_buf[177] && !cd.atapi_buf[127]);
    cd.feature = 1;
    ide_atapi_cmd_read(&cd, 511, 2, 2048);
    assert((cd.status & ERR_STAT) && !b.bm.drive);
    cd.feature = 0;
    ide_atapi_cmd_read(&cd, 1, 1, 2048);
    assert((cd.status & DRQ_STAT) && !b.bm.drive);
    uint8_t pio_sector[2048];
    assert(ide_data_read_string(&b, pio_sector, 2, 1024) == 1024);
    assert(!(cd.status & (DRQ_STAT | ERR_STAT)));
    /* Selecting UDMA2 does not turn a subsequent PIO packet into DMA. */
    cd.feature = 3;
    cd.nsector = 0x42;
    idecd_exec_cmd(&cd, WIN_SETFEATURES);
    assert(!(cd.status & ERR_STAT) && cd.dma_mode == 6);
    cd.feature = 0;
    idecd_exec_cmd(&cd, WIN_PACKETCMD);
    assert(ide_data_write_string(&b, cmd, 2, 6) == 6);
    assert((cd.status & DRQ_STAT) && !(cd.status & ERR_STAT));
    assert(!b.bm.drive && cd.dma_mode == 6);
    assert(ide_data_read_string(&b, pio_sector, 2, 1024) == 1024);
    for (unsigned i = 0; i < sizeof pio_sector; ++i)
        assert(pio_sector[i] == (uint8_t)((3 * 2048 + i) / 17));
    assert(!(cd.status & (DRQ_STAT | ERR_STAT)) && !b.bm.drive);
    puts("PASS ATAPI DMA, PRDs, reply, IRQ, status widths, reset, transfer modes and PIO");
}

/* Unused platform entry points must never run in this memory-only test. */
void pci_device_set_config8(PCIDevice *d, uint8_t a, uint8_t v) { abort(); }
void pci_register_bar(PCIDevice *d, unsigned b, uint32_t n, int t, void *p, PCIBarSetFunc *f)
{
    abort();
}
PCIDevice *pci_register_device(PCIBus *b, const char *n, int i, uint16_t v, uint16_t d, uint8_t r,
                               uint16_t c)
{
    abort();
}
FRESULT f_open(FIL *f, const TCHAR *p, BYTE m) { abort(); }
FRESULT f_close(FIL *f) { abort(); }
FRESULT f_read(FIL *f, void *b, UINT n, UINT *r) { abort(); }
FRESULT f_lseek(FIL *f, FSIZE_t p) { abort(); }
