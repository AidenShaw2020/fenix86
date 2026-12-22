#ifndef VOODOO2_GPU_H
#define VOODOO2_GPU_H
/*
 * Voodoo2 triangles on an Intel Gen8 GPU (Cherryview), portable half.
 *
 * Every triangle the 86Box core would rasterize is turned into one draw of a
 * pixel shader generated from the board's mode registers. The shader repeats
 * the core's per-pixel pipeline (vid_voodoo_render.c, voodoo_half_triangle)
 * with the same integer arithmetic: iterated colours and Z, texture fetch and
 * the texture combine units, colour/alpha combine, chroma key, fog, alpha
 * test, depth test, alpha blending and dithering. It reads the destination
 * colour and depth from the Voodoo2 frame buffer itself and writes them back
 * there, so the frame buffer in RAM stays the only copy and the CPU renderer
 * can take over for any triangle at any time (after voodoo2_gpu_finish).
 *
 * Coverage is exact too: the CPU computes each line's span as the core does
 * (vertices, edges, clipping) and the shader drops pixels outside it; the
 * GPU only rasterizes the bounding rectangle.
 *
 * Differences from the CPU renderer (documented in docs/voodoo2.md):
 * S, T and W are iterated in float (the core: 64-bit integers), the
 * perspective division and the LOD logarithm use the GPU's math unit, and
 * the per-span-part LOD of perspective textures is evaluated per pixel.
 *
 * The GPU half (efi/platform/gpu3d.c, or the simulator in tools/tests)
 * implements V2gBackend.
 */
#include <stdbool.h>
#include <stdint.h>

/* Binding table of every draw (the backend sets up these surfaces). */
enum {
    V2G_BT_COLOR = 0,      /* render target: R16_UINT, the draw buffer */
    V2G_BT_AUX = 1,        /* render target: R16_UINT, the aux (depth/alpha) buffer */
    V2G_BT_FB = 2,         /* buffer R16_UINT: the whole frame buffer, element = byte offset / 2 */
    V2G_BT_TEX = 3,        /* buffer R32_UINT: decoded textures (see tex_index) */
    V2G_BT_TABLES = 4,     /* buffer R8_UINT: voodoo2_gpu_tables() */
    V2G_BT_DATA = 5,       /* buffer R32_UINT: per-batch data (alloc_data) */
    V2G_BT_DATA4 = 6,      /* buffer R32G32B32A32_UINT over the same data, element = 16 bytes */
    V2G_BT_COUNT = 7,      /* bindings needed by the basic renderer */
    V2G_BT_FRAGMENT = 7,   /* optional R16_UINT result surface */
};

enum {
    V2G_FRAGMENT_UNCOVERED,
    V2G_FRAGMENT_WRITTEN,
    V2G_FRAGMENT_DEPTH,
    V2G_FRAGMENT_CHROMA,
    V2G_FRAGMENT_ALPHA_MASK,
    V2G_FRAGMENT_ALPHA_TEST,
    V2G_FRAGMENT_STIPPLE,
    V2G_FRAGMENT_COUNT,
};

/* Per-draw constants (push constants, 10 registers from g6). */
#define V2G_RECORD_DWORDS 80

typedef struct {
    const uint32_t *code;  /* kernel, 16 bytes per instruction */
    unsigned code_bytes;
    unsigned key_id;       /* the same kernel always has the same id */
    uint32_t record[V2G_RECORD_DWORDS];
    int x0, y0, x1, y1;    /* frame-buffer rectangle, inclusive, to rasterize */
    uint32_t draw_offset, aux_offset, row_width;   /* render targets */
    uint32_t rows;         /* render-target height */
    uint32_t covered_pixels;
    /* Coverage for validating the private result surface. Spans are valid
     * only during the isolated callback and follow logical raster order. */
    const uint32_t *fragment_spans;
    int fragment_first_row, fragment_row_step;
    unsigned fragment_span_count;
    bool patterned_stipple;
    bool rotating_stipple, stipple_right_to_left;
    bool no_fragment_rejection; /* Statistics are exactly the coverage count. */
    bool hazard;           /* reads pixels an earlier draw since the last barrier wrote */
    uint32_t cpu_lo, cpu_hi;   /* frame-buffer bytes the CPU wrote since the GPU last ran */
    uint32_t constants[3]; /* Gen4 record and two origin scalars read by this kernel */
    bool read_color, read_aux, write_color, write_aux;
    unsigned texture_words[2]; /* exclusive upper bounds per decoded entry */
} V2gDraw;

typedef struct {
    uint32_t pixels_in, pixels_out, chroma_fail, depth_fail, alpha_fail;
} V2gDrawCounters;

typedef enum {
    V2G_DRAW_DECLINED, /* This draw can be retried on the CPU. */
    V2G_DRAW_COMPLETE,
    V2G_DRAW_FAILED   /* Fall back to the CPU for the rest of the session. */
} V2gDrawStatus;

struct voodoo_params_t;
typedef struct V2gBackend {
    void *ctx;
    /* room for dwords of per-batch data; *index: its element index in V2G_BT_DATA.
     * NULL when full (the frontend then finishes the batch and retries). */
    uint32_t *(*alloc_data)(void *ctx, unsigned dwords, unsigned align_dwords, uint32_t *index);
    /* element index in V2G_BT_TEX of texture_cache[tmu][entry].data[0] */
    uint32_t (*tex_index)(void *ctx, unsigned tmu, unsigned entry);
    /* false when the batch is full: finish and retry */
    bool (*draw)(void *ctx, const V2gDraw *draw);
    /* For batched draws, run and wait. For isolated draws, discard per-draw
     * data allocations. This also runs when a draw never reached the backend.
     * An unfenced device may still own its private buffers after failure. */
    void (*finish)(void *ctx);
    /* optional: the CPU rewrote texture_cache[tmu][entry].data[first, end) */
    void (*texture_written)(void *ctx, unsigned tmu, unsigned entry, uint32_t first, uint32_t end);
    /* Alternative to draw. Submit synchronously using private targets. Only
     * COMPLETE may copy results to the board or supply committed counters.
     * On failure even unfinished device writes must remain private. */
    V2gDrawStatus (*draw_isolated)(void *ctx, const V2gDraw *draw, V2gDrawCounters *counters);
    /* Isolated backend binds a private V2G_BT_FRAGMENT surface. */
    bool fragment_results;
    /* Optional private batch. Charge coverage immediately for stipple
     * rotation, commit remaining counters only at the render barrier. */
    bool (*defer)(void *, const V2gDraw *, const struct voodoo_params_t *);
    void (*drain)(void *);

} V2gBackend;

/* Copy a draw rectangle in both linear planes between disjoint framebuffer
 * images with the same layout. Invalid geometry copies nothing. */
bool voodoo2_gpu_copy_targets(const V2gDraw *draw, uint8_t *dst, const uint8_t *src, uint32_t bytes);

/* Read a private R16 result surface in framebuffer coordinates and pitch.
 * The bounding rectangle must match the exact expected coverage. Counters
 * are assigned only after the whole result has been validated. */
bool voodoo2_gpu_count_region(const V2gDraw *draw, const uint16_t *surface, uint32_t bytes,
                              uint32_t origin_x, uint32_t origin_y, uint32_t pitch,
                              V2gDrawCounters *counts);
bool voodoo2_gpu_count_fragments(const V2gDraw *draw, const uint16_t *surface, uint32_t bytes,
                                 V2gDrawCounters *counts);

struct voodoo_t;
struct voodoo_params_t;
typedef struct V2gState V2gState;

V2gState *voodoo2_gpu_create(const V2gBackend *backend);
/* Host-selected ISA. Requires private targets and validated fragment counts. */
V2gState *voodoo2_gpu_create_gm965(const V2gBackend *backend);
void voodoo2_gpu_destroy(V2gState *state);

/* The decoded entry includes the board's mip chain and padding. */
#define V2G_DECODED_TEXTURE_ELEMENTS (256 * 256 + 256 * 256 + 128 * 128 + 64 * 64 + 32 * 32 + 16 * 16 + 8 * 8 + 4 * 4 + 2 * 2)

/* Whole-image checks on a private, zero-initialized board with two 4 KiB
 * planes and one writable decoded texture entry at TMU0 entry 0. */
#define V2G_QUALIFICATION_BYTES (2u * 4096u)
bool voodoo2_gpu_qualify(V2gState *state, struct voodoo_t *scratch);
/* True: the triangle is queued or completed. False: the CPU must render it
 * (the GPU has then been finished, so the frame buffer is current) */
bool voodoo2_gpu_triangle(V2gState *state, struct voodoo_t *voodoo, struct voodoo_params_t *params);
/* run what is queued and wait, then release the textures it used */
void voodoo2_gpu_finish(V2gState *state, struct voodoo_t *voodoo);
bool voodoo2_gpu_pending(const V2gState *state);
bool voodoo2_gpu_batched(const V2gState *state);
/* the CPU wrote frame-buffer bytes [lo, hi): the GPU must see them */
void voodoo2_gpu_cpu_wrote(V2gState *state, uint32_t lo, uint32_t hi);
void voodoo2_gpu_texture_decoded(V2gState *state, unsigned tmu, unsigned entry, uint32_t first, uint32_t end);
/* The fixed tables behind V2G_BT_TABLES. */
const uint8_t *voodoo2_gpu_tables(unsigned *bytes);

typedef struct {
    uint64_t triangles, cpu_triangles, draws, barriers, finishes, kernels, kernel_bytes;
    uint64_t spans, pixels;
    uint64_t setup_us, draw_us, finish_us;   /* frontend, backend draw, finish (incl. GPU wait) */
    uint32_t last_fallback;   /* why the last CPU triangle was not drawn here (V2G_WHY_x) */
} V2gStats;
V2gStats voodoo2_gpu_stats(const V2gState *state);

enum { V2G_WHY_NONE, V2G_WHY_STIPPLE, V2G_WHY_TILED, V2G_WHY_NO_WRITE, V2G_WHY_RANGE, V2G_WHY_LFB_COLOR,
       V2G_WHY_KERNEL, V2G_WHY_BATCH, V2G_WHY_SLI, V2G_WHY_ISOLATED_DECLINE, V2G_WHY_DEVICE };

#endif
