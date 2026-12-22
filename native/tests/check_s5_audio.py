# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual S5 audio gates with simulated MMIO and parked workers."""
from pathlib import Path
import tempfile
import subprocess
import os

root = Path(__file__).resolve().parents[2]


def extract(path, begin, end):
    source = (root / path).read_text()
    start = source.index(begin)
    return source[start:source.index(end, start)]


code = r'''
#include <stdbool.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define AUD_CONFIG 0
#define SSP2_BASE 0
#define SSCR0 0
static bool use_lpe, use_ssp, pcm_handoff_uncertain, analog_on, running;
static unsigned pump_lock, feeder_busy, block, stops, starts, touches;
static uint32_t digital, analog;
static uint32_t *aud = &digital;
static bool lpe_active(void) { return running; }
static uint32_t ard(unsigned r) { assert(!r); ++touches; return digital; }
static uint32_t r32(unsigned r) { assert(!r); ++touches; return analog; }
static void awr(unsigned r,uint32_t v) { assert(!r); if (!(block&1)) digital=v; }
static void w32(unsigned r,uint32_t v) { assert(!r); if (!(block&2)) analog=v; }
static bool stop_hda(unsigned port, bool power_off) { assert(power_off); ++stops; return port==7; }
static bool bare_s3_audio_resume(void) { ++starts; return true; }
static void bare_serial(const char *s) { (void)s; assert(0); }
''' + extract('efi/platform/lpe.c','bool lpe_power_gate(', '#endif') + extract(
    'efi/platform/analog.c', 'bool analog_power_gate(', '#endif') + extract(
    'native/hda.c', 'bool bare_s5_audio_stop(', 'bool bare_s3_audio_ready(') + r'''
int main(void) {
    for(unsigned i=0;i<4;i++) {
        running=use_lpe=i&1;
        analog_on=use_ssp=(i&2)!=0;
        digital=0x9a81;
        analog=0x810000bf;
        unsigned before=touches;
        assert(bare_s5_audio_stop(7));
        assert(digital==0x9a81u-use_lpe);
        assert(analog==0x810000bfu-128u*use_ssp);
        assert(bare_s5_audio_restart());
        assert(analog==0x810000bf && digital==0x9a81);
        if(!i)assert(touches==before);
        assert(stops==1 && starts==1);
    }
    for (unsigned i=1;i<=5;i++) {
        block=i<3?i:0;
        pump_lock=i==3;
        feeder_busy=i==4;
        pcm_handoff_uncertain=i==5;
        assert(!bare_s5_audio_stop(7));
        assert(analog==0x810000bf && digital==0x9a81);
    }
    pcm_handoff_uncertain=false;
    analog=UINT32_MAX;
    assert(!bare_s5_audio_stop(7) && digital==0x9a81);
    digital=UINT32_MAX;
    assert(!bare_s5_audio_stop(7));
    puts("S5 audio routing, stop, readback, rollback and busy paths PASS");
}
'''
with tempfile.TemporaryDirectory() as test:
    src = Path(test) / 'test.c'
    exe = Path(test) / 'test.exe'
    src.write_text(code)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
