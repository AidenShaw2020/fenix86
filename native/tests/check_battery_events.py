# SPDX-License-Identifier: GPL-3.0-or-later
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
src = (root / "native/laptop/guest_power.c").read_text()
events = (root / "native/laptop/events.c").read_text()
code = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define FENIX86_LAPTOP_ACPI 1
#include "guest_power.h"
#include "events.h"
typedef struct uacpi_namespace_node {unsigned id;} uacpi_namespace_node;
typedef void *uacpi_handle;
typedef uint64_t uacpi_u64;
typedef int uacpi_status;
enum { UACPI_STATUS_OK=0 };
static DebugEvents counters;
static uint8_t changes;
static unsigned metadata, readings, present=1, unit=1, charge=500;
static uacpi_namespace_node bay;
static AcpiPower snapshot;
uacpi_namespace_node *bare_event_node(unsigned c,unsigned i){return i?NULL:&bay;}
bool bare_event_overflow(unsigned c){return false;}
BareAcPower bare_laptop_ac_read(void){return BARE_AC_ONLINE;}
int uacpi_eval_sta(uacpi_namespace_node *n,uint32_t *s){*s=present?31:15;return 0;}
void bare_laptop_battery_static(uacpi_namespace_node *n,uint32_t *v){
    metadata++; memset(v,0,9*sizeof(*v));v[0]=unit;v[2]=1000;v[4]=12000;
}
static bool battery_package(uacpi_namespace_node *n,const char *name,const uint8_t *ix,
                            uint32_t *v,unsigned count){
    assert(!strcmp(name,"_BST")); readings++; v[0]=1; v[1]=100; v[2]=charge; v[3]=11000;
    return true;
}
''' + events[events.index('static uacpi_status notify('):events.index('/* Discover devices')] + src[src.index("static uint32_t convert_charge_units"):] + r'''
int main(void){
    BareLaptopPower osd={0};
    const AcpiPower *p=bare_guest_power_sample(&osd,EVENT_POWER);
    assert(metadata==1 && readings==1 && osd.battery[0].percent==50);
    assert(p->battery[0].value[ACPI_BAT_REMAINING]==6000);
    charge=300;
    notify((void*)EVENT_BATTERY,&bay,0x80);
    bare_guest_power_sample(&osd,changes);changes=0;
    assert(metadata==1 && readings==2 && osd.battery[0].percent==30);
    assert(p->battery[0].value[ACPI_BAT_REMAINING]==3600);
    unit=0;
    notify((void*)EVENT_BATTERY,&bay,0x81);
    notify((void*)EVENT_BATTERY,&bay,0x80);
    bare_guest_power_sample(&osd,changes);changes=0;
    assert(metadata==2 && readings==3 && p->battery[0].value[ACPI_BAT_REMAINING]==300);
    present=0;bare_guest_power_sample(&osd,EVENT_BATTERY);
    assert(!osd.battery_count);
    present=1;bare_guest_power_sample(&osd,EVENT_BATTERY);
    assert(metadata==3 && readings==4);
    bare_guest_power_sample(&osd,EVENT_AC);
    assert(metadata==3 && readings==4);
    puts("Battery status, metadata change, units, removal and AC isolation PASS");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    c = Path(tmp) / "battery.c"
    exe = c.with_suffix(".exe")
    c.write_text(code)
    subprocess.run([os.environ.get("CC","cc"), "-std=c11", "-Inative/laptop", "-Ipc",
                    str(c), "-o", str(exe)], cwd=root, check=True)
    subprocess.run([str(exe)], check=True)
