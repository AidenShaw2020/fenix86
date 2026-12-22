/* One HDA controller can feed multiple converters with one PCM stream.
 * Keep the display route intact. Only the BSP issues codec commands. */
typedef struct {
    HdaController *owner;
    HdaRoute route[4];
    unsigned mask, enabled, initialized;
    uint64_t next;
    int preference, host;
    bool screen, display_off;
} HdaOutputs;
static HdaOutputs sinks;

static bool compatible_paths(const HdaRoute *a, const HdaRoute *b)
{
    if (!a->length || !b->length) return false;
    if (a->codec != b->codec) return true;
    if (a->path[0].node == b->path[0].node) return false;
    for (unsigned i = 0; i + 1 < a->length; ++i)
        for (unsigned j = 0; j + 1 < b->length; ++j)
            if (a->path[i].node == b->path[j].node &&
                a->path[i].connection != b->path[j].connection) return false;
    return true;
}

static unsigned sense_outputs(void)
{
    unsigned connected = 0;
    for (unsigned i = 1; i <= 3; ++i) {
        const HdaRoute *r = &sinks.route[i];
        if (!r->length) continue;
        command->codec = r->codec;
        unsigned rank = analog_pin_priority(r->path[0].node, r->pin_caps, i);
        if (rank == ANALOG_CONNECTED || rank == ANALOG_FIXED) connected |= 1u << i;
    }
    return connected;
}

static unsigned pick_outputs(unsigned connected, int pref)
{
    const unsigned speaker = 1u << BARE_HDA_ANALOG_SPEAKER;
    const unsigned phones = 1u << BARE_HDA_ANALOG_HEADPHONES;
    const unsigned line = 1u << BARE_HDA_ANALOG_LINE_OUT;
    if (pref == BARE_HDA_ANALOG_BOTH) return connected & (speaker | phones);
    if (pref > 0 && pref <= 3 && (connected & (1u << pref))) return 1u << pref;
    if (connected & phones) return phones;
    if (connected & line) return line;
    return connected & speaker;
}

static bool enable_analog_pin(const HdaRoute *r)
{
    command->codec = r->codec;
    uint32_t stream, ctl;
    return setup_route(r->group, r->path, r->length, r->pin_caps, HDA_NO_DISPLAY, false, false) &&
           verb(r->path[r->length-1].node, 0xf06, 0, &stream) && stream == 0x10 &&
           verb(r->path[0].node, 0xf07, 0, &ctl) && ctl != UINT32_MAX && (ctl & 0x40);
}

static bool change_analog_pins(unsigned wanted)
{
    const unsigned before = sinks.enabled;
    for (unsigned i = 1; i <= 3; ++i) {
        unsigned bit = 1u << i;
        if (!(wanted & bit) || ((before & bit) && (sinks.initialized & bit))) continue;
        if (!enable_analog_pin(&sinks.route[i])) {
            for (unsigned j = 1; j <= i && !command->command_failed; ++j) {
                if (!((wanted & ~before) & (1u << j))) continue;
                command->codec = sinks.route[j].codec;
                verb(sinks.route[j].path[0].node, 0x707, 0, NULL);
            }
            return false;
        }
    }
    for (unsigned i = 1; i <= 3; ++i) {
        if (!((before & ~wanted) & (1u << i))) continue;
        command->codec = sinks.route[i].codec;
        if (!verb(sinks.route[i].path[0].node, 0x707, 0, NULL)) return false;
    }
    sinks.enabled = sinks.initialized = wanted;
    __atomic_store_n(&shared_analog, wanted != 0, __ATOMIC_RELEASE);
    return true;
}

static void update_outputs(uint64_t now)
{
    if (!output || sinks.owner != output || output->command_failed) return;
    const int host = bare_settings_audio_get();
    if (sinks.preference == (int)analog_preference && sinks.host == host && now < sinks.next)
        return;
    sinks.next = now + ANALOG_POLL_US;
    sinks.preference = analog_preference;
    sinks.host = host;
    command = output;
    unsigned saved = command->codec;
    unsigned connected = sense_outputs();
    unsigned wanted = pick_outputs(connected, analog_preference);
    bool analog_on = !sinks.screen || host == BARE_AUDIO_ANALOG || host == BARE_AUDIO_BOTH ||
                     (host == BARE_AUDIO_AUTO && display_muted);
    if (!analog_on || host == BARE_AUDIO_OFF) wanted = 0;
    if (change_analog_pins(wanted) && sinks.screen) {
        const HdaRoute *r = &command->route;
        bool off = host == BARE_AUDIO_OFF || (host == BARE_AUDIO_ANALOG && wanted);
        if (off != sinks.display_off && r->length) {
            command->codec = r->codec;
            if (verb(r->path[r->length-1].node, 0x706, off ? 0 : 0x10, NULL))
                sinks.display_off = off;
        }
    }
    command->codec = saved;
    command = NULL;
}

static void discover_outputs(bool screen)
{
    multi_pin_active = false;
    memset(&sinks, 0, sizeof(sinks));
    if (!output || output->command_failed) return;
    command = output;
    unsigned saved = command->codec;
    for (unsigned c = 0; c < 15 && !command->command_failed; ++c) {
        if (!(command->codecs & (1u << c)) || (screen && c == command->route.codec)) continue;
        command->codec = c;
        unsigned groups = parameter(0, 4), first = (groups >> 16) & 255;
        for (unsigned g = first; g < first + (groups & 255) && g < 128; ++g) {
            if ((parameter(g, 5) & 255) != 1 || !power_d0(g, false)) continue;
            unsigned nodes = parameter(g, 4), start = (nodes >> 16) & 255;
            for (unsigned p = start; p < start + (nodes & 255) && p < 128; ++p) {
                unsigned caps = parameter(p, 9);
                if (((caps >> 20) & 15) != 4 || (caps & (1u << 9))) continue;
                unsigned pin = parameter(p, 12), cfg, ctl;
                if (pin == UINT32_MAX || !(pin & 16) || !output_pin_config(p, &cfg) ||
                    (cfg >> 30) == PIN_UNCONNECTED || ((cfg >> 20) & 15) > 2) continue;
                unsigned mode = ((cfg >> 20) & 15) + 1;
                if (sinks.route[mode].length) continue;
                if ((cfg >> 30) == PIN_EXTERNAL && (!can_sense_analog(p, pin) ||
                    (cfg & PIN_NO_DETECT))) continue;
                HdaRoute r = {.codec = c, .group = g, .pin_caps = pin, .headphones = mode == BARE_HDA_ANALOG_HEADPHONES};
                r.length = find_converter(g, p, r.path, 0, false);
                if (!r.length || !verb(p, 0xf07, 0, &ctl) || ctl == UINT32_MAX) continue;
                sinks.route[mode] = r;
                sinks.mask |= 1u << mode;
                if (ctl & 0x40) sinks.enabled |= 1u << mode;
            }
        }
    }
    command->codec = saved;
    command = NULL;
    if (!sinks.mask || output->command_failed) return;
    if (compatible_paths(&sinks.route[BARE_HDA_ANALOG_SPEAKER], &sinks.route[BARE_HDA_ANALOG_HEADPHONES]))
        sinks.mask |= 1u << BARE_HDA_ANALOG_BOTH;
    if (!screen && !(sinks.mask & (1u << BARE_HDA_ANALOG_BOTH))) return;
    multi_pin_active = true;
    sinks.owner = output;
    sinks.screen = screen;
    sinks.host = -1;
    analog.next_poll = 0;
    bare_settings_hda_outputs(sinks.mask);
    update_outputs(bare_time_us());
}
