/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host-side preflight. PCI mechanism 1 reads only, no device reconfiguration. */
#ifndef FENIX86_SETUP_HOST_H
#define FENIX86_SETUP_HOST_H
static unsigned config_read(unsigned address)
{
    unsigned v;
    __asm__ volatile("outl %0,%%dx" :: "a"(address), "d"(0xcf8));
    __asm__ volatile("inl %%dx,%0" : "=a"(v) : "d"(0xcfc));
    return v;
}

static void inventory(void)
{
    static const char *const names[] = {"DISPLAY", "AUDIO  ", "USB    ", "ETH    ", "STORAGE"};
    unsigned ids[5] = {0}, counts[5] = {0}, saved;
    __asm__ volatile("inl %%dx,%0" : "=a"(saved) : "d"(0xcf8));
    for (unsigned a = 0x80000000; a < 0x81000000; a += 256) {
        unsigned id = config_read(a);
        if ((id & 0xffff) == 0xffff || !id) {
            if (!(a & 0x700))
                a += 0x700;
            continue;
        }
        unsigned cls = config_read(a + 8) >> 16;
        unsigned index = cls >> 8 == 3 ? 0 : cls == 0x403 || cls == 0x401 ? 1 :
                         cls == 0xc03 ? 2 : cls == 0x200 ? 3 : cls >> 8 == 1 ? 4 : 5;
        if (index < 5 && !counts[index]++)
            ids[index] = id;
    }
    __asm__ volatile("outl %0,%%dx" :: "a"(saved), "d"(0xcf8));
    for (int i = 0; i < 5; ++i) {
        char label[60];
        char *p = append(append(label, names[i]), "     ");
        if (!counts[i]) {
            append(p, "Not seen on PCI bus");
        } else {
            for (int j = 0; j < 8; ++j) {
                if (j == 4) *p++ = ':';
                *p++ = "0123456789ABCDEF"[(ids[i] >> ((j ^ 3) * 4)) & 15];
            }
            p = number_text(append(p, "     Found "), counts[i]);
            append(p, "    ");
        }
        line(22 + i, label, counts[i] ? WHITE : MUTED);
        trace(label);
        trace("\n");
    }
}

static bool host_tests(volatile uint32_t *scratch, Choice *items, unsigned count)
{
    static const char *const labels[] = {"Virtual PC tests", "Processor", "Memory",
                                         "Firmware disk read", "PCI devices", "Main menu"};
    unsigned pos = 0;
    for (;;) {
        clear_panel();
        heading(21, "HARDWARE TEST");
        trace("Fenix86 installer: host ready\n");
        pos = menu(labels, 6, 360, 16, pos);
        if (pos == CANCEL || pos == 5) return false;
        if (!pos) return true;
        popup(labels[pos]);
        if (pos == 3) {
            bool ok = true;
            for (unsigned i = 0; i < count; ++i) {
                InstallIo *io = &items[i].disk;
                uint64_t last = items[i].last;
                ok &= io->read(io->context, 0, 1, (void *)scratch) &&
                      io->read(io->context, last >> 1, 1, (void *)scratch) &&
                      io->read(io->context, last, 1, (void *)scratch);
            }
            const char *status = !count ? "DISK   No eligible disk" :
                ok ? "DISK   First, middle, last sectors   [  PASS  ]" : "DISK   Read failed";
            line(24, status, ok && count ? CYAN : WARNING);
            line(26, "See Virtual PC tests for Native disk test.", WHITE);
            trace(status);
            trace("\n");
        } else if (pos == 4) {
            inventory();
        } else {
            bool cpu = pos == 1, ok = true;
            if (cpu) {
                for (unsigned i = 0; i < 1024; ++i)
                    if (~install_crc_update(UINT32_MAX, (const uint8_t *)"123456789", 9) != 0xcbf43926)
                        ok = false;
            } else {
                for (unsigned j = 0; j < 2; ++j) {
                    unsigned pattern = j ? 0xaaaaaaaa : 0x55555555;
                    for (unsigned i = 0; i < 4096; ++i) scratch[i] = pattern ^ i;
                    for (unsigned i = 0; i < 4096; ++i)
                        if (scratch[i] != (pattern ^ i)) ok = false;
                }
            }
            char result[48];
            append(append(result, cpu ? "CPU   CRC32       " : "RAM   16 KiB      "), ok ? "[  PASS  ]" : "[  FAIL  ]");
            line(24, result, ok ? WHITE : WARNING);
            trace(result);
            trace("\n");
        }
        trace("Fenix86 installer: test result\n");
        buttons("OK", 0, 0);
    }
}
#endif
