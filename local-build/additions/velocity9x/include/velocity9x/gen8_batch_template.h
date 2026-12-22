#ifndef VELOCITY9X_GEN8_BATCH_TEMPLATE_H
#define VELOCITY9X_GEN8_BATCH_TEMPLATE_H
#include "velocity9x/intel_gen8_3d.h"

#define V9X_GEN8_BATCH_KEY_WORDS 36u

/* Every builder input except the relocated slot, vertex address and count.
 * Explicit fields keep padding and the 16/32-bit C layouts out of the key. */
static void v9x_gen8_batch_key(v9x_u32 *key, const struct v9x_gen8_draw *draw)
{
    unsigned int i = 0u;
#define V9X_GEN8_KEY(field) key[i++] = (v9x_u32)draw->field
    V9X_GEN8_KEY(state_bytes); V9X_GEN8_KEY(kernel_base);
    V9X_GEN8_KEY(kernel_bytes); V9X_GEN8_KEY(kernel);
    V9X_GEN8_KEY(binding_table); V9X_GEN8_KEY(binding_entries);
    V9X_GEN8_KEY(samplers); V9X_GEN8_KEY(sampler);
    V9X_GEN8_KEY(blend); V9X_GEN8_KEY(cc);
    V9X_GEN8_KEY(cc_viewport); V9X_GEN8_KEY(sf_clip_viewport);
    V9X_GEN8_KEY(uv1); V9X_GEN8_KEY(flat); V9X_GEN8_KEY(cull);
    V9X_GEN8_KEY(width); V9X_GEN8_KEY(height);
    V9X_GEN8_KEY(x0); V9X_GEN8_KEY(y0); V9X_GEN8_KEY(x1); V9X_GEN8_KEY(y1);
    V9X_GEN8_KEY(fragment.enable); V9X_GEN8_KEY(fragment.src);
    V9X_GEN8_KEY(fragment.dst); V9X_GEN8_KEY(fragment.alpha_test);
    V9X_GEN8_KEY(fragment.alpha_func); V9X_GEN8_KEY(fragment.write_disable);
    V9X_GEN8_KEY(depth); V9X_GEN8_KEY(depth_pitch);
    V9X_GEN8_KEY(depth_format); V9X_GEN8_KEY(depth_test);
    V9X_GEN8_KEY(depth_write); V9X_GEN8_KEY(depth_func);
    V9X_GEN8_KEY(color_key); V9X_GEN8_KEY(color_key_low);
    V9X_GEN8_KEY(color_key_high);
#undef V9X_GEN8_KEY
}

/* Parse complete packets, never search payload values for an opcode.
 * Only the existing builder's three dynamic packets are relocated. Reject
 * malformed/duplicate packets before modifying any word. Packet layouts
 * are the same Gen8 fields documented beside gen8_3d.c's builder. */
struct v9x_gen8_batch_layout {
    v9x_u32 used, sba, vb, primitive;
};

static int v9x_gen8_batch_layout(const v9x_u32 *words, v9x_u32 used,
                                 struct v9x_gen8_batch_layout *layout)
{
    v9x_u32 at = 0ul, size, header, sba = used, vb = used, primitive = used;
    int ended = 0;
    if (layout == 0) {
        return 0;
    }
    layout->used = 0ul;
    if (words == 0) {
        return 0;
    }
    while (at < used) {
        header = words[at];
        if (header == 0x05000000ul) {
            ++at;
            if (at < used && words[at] == 0ul) {
                ++at;
            }
            ended = at == used;
            break;
        }
        if (header == 0x69040000ul || header == 0x680b0001ul) {
            ++at;
            continue;
        }
        size = (header & 255ul) + 2ul;
        if ((header >> 29) != 3ul || size > used - at) {
            return 0;
        }
        if (header == 0x6101000eul) {
            if (sba != used) {
                return 0;
            }
            sba = at;
        } else if (header == 0x78080003ul) {
            if (vb != used) {
                return 0;
            }
            vb = at;
        } else if (header == 0x7b000005ul) {
            if (primitive != used) {
                return 0;
            }
            primitive = at;
        }
        at += size;
    }
    if (!ended || sba == used || vb == used || primitive == used) {
        return 0;
    }
    layout->sba = sba;
    layout->vb = vb;
    layout->primitive = primitive;
    layout->used = used;
    return 1;
}

/* The cached layout was parsed once from the immutable template. Validate
 * its packet bounds and dynamic inputs before making any of the five writes. */
static int v9x_gen8_batch_relocate(v9x_u32 *words, v9x_u32 used,
                                   const struct v9x_gen8_draw *draw,
                                   const struct v9x_gen8_batch_layout *layout)
{
    if (words == 0 || draw == 0 || layout == 0 || used != layout->used ||
        layout->sba > used || used - layout->sba < 16ul ||
        layout->vb > used || used - layout->vb < 5ul ||
        layout->primitive > used || used - layout->primitive < 7ul ||
        words[layout->sba] != 0x6101000eul ||
        words[layout->vb] != 0x78080003ul ||
        words[layout->primitive] != 0x7b000005ul ||
        (draw->state_base & 4095ul) != 0ul ||
        (draw->vertices & 3ul) != 0ul || draw->vertex_count == 0ul ||
        draw->vertex_count % 3ul != 0ul) {
        return 0;
    }
    words[layout->sba + 4ul] = draw->state_base | 1ul;
    words[layout->sba + 6ul] = draw->state_base | 1ul;
    words[layout->vb + 2ul] = draw->vertices;
    words[layout->vb + 4ul] = draw->vertex_count *
        (draw->uv1 ? V9X_GEN8_TL2_VERTEX_BYTES : V9X_GEN8_TL_VERTEX_BYTES);
    words[layout->primitive + 2ul] = draw->vertex_count;
    return 1;
}
#endif
