/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef FENIX86_HDA_DISPLAY_H
#define FENIX86_HDA_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

typedef bool (*HdaVerb)(unsigned node, unsigned command, unsigned payload, uint32_t *response);
typedef enum { HDA_NO_DISPLAY, HDA_HDMI, HDA_DISPLAYPORT } HdaDisplay;

bool bare_hda_cta_stereo(const uint8_t cta[128]);
bool bare_hda_display_capable(unsigned pin_caps);
bool bare_hda_display_present(HdaVerb verb, unsigned pin);
bool bare_hda_display_enabled(HdaVerb verb, unsigned pin);
void bare_hda_display_disable(HdaVerb verb, unsigned pin);
bool bare_hda_display_quiet(HdaVerb verb, unsigned pin, unsigned converter);
HdaDisplay bare_hda_display_sink(HdaVerb verb, unsigned pin, unsigned pin_caps,
                                  const uint8_t *monitor_id);
bool bare_hda_display_setup(HdaVerb verb, unsigned pin, unsigned converter, HdaDisplay link);

bool bare_hda_amd_display_codec(uint32_t id, uint32_t revision);
bool bare_hda_amd_display_present(HdaVerb verb, unsigned pin);
HdaDisplay bare_hda_amd_display_sink(HdaVerb verb, unsigned pin, unsigned pin_caps,
                                    const uint8_t *monitor_id);
bool bare_hda_amd_display_setup(HdaVerb verb, unsigned pin, unsigned converter);
bool bare_hda_amd_display_enabled(HdaVerb verb, unsigned pin);

#endif
