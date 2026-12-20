#include "emu_fast3d.h"

#include "upgx.h"
#include "upgx_tev.h"
#include "upgx_util.h"
#include "upgx_serialize.h"

#include "phos/log.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define FB_WIDTH  320
#define FB_HEIGHT 240

static const char* TAG = "EMU_FAST32";

// Double buffer framebuffers and attachments
upgx_util_framebuffer_t framebuffers[2];
upgx_engine_attachment_t attachments[2];

int frame_index = 0;

void emu_fast3d_init() {
    frame_index = 0;

    upgx_err_t err;
    err = upgx_initialize();
    if(err != UPGX_ERR_OK) {
        phos_loge(TAG, "upgx_initialize() failed: %s\n",
               upgx_util_err_to_str(err));

        exit(-1);
    }

    for(int i = 0; i < 2; i++) {
        err = upgx_util_framebuffer_create(&framebuffers[i], FB_WIDTH, FB_HEIGHT);
        if(err != UPGX_ERR_OK) {
            phos_loge(TAG, "upgx_util_framebuffer_create() failed: %s\n",
                   upgx_util_err_to_str(err));
            exit(-1);
        }

        err = upgx_util_attachment_create(&attachments[i], &framebuffers[i]);
        if(err != UPGX_ERR_OK) {
            phos_loge(TAG, "upgx_util_attachment_create() failed: %s\n",
                   upgx_util_err_to_str(err));
            exit(-1);
        }
    }
}

int next_index(int index) {
    return index ? 0 : 1;
}

/* ----------------------- VERTEX SHADER ----------------------------- */

typedef struct UPGX_ALIGN(4) {
    uint8_t tmp;
} vertex_uniform_t;

typedef struct {
    float x, y, z, w;
    u8 clip;
    u8 col[3];   // Shade colour (vertex colour, or the lit colour)
    float s, t;  // In rsp.vbuf: texture coords after G_TEXTURE scale, 10.5 texel units (texels * 32).
                 // In the FIFO: upGX UVs, 256 = one texture width (submit_triangle converts).
} XVtx;

static vertex_uniform_t uniform;

static inline int32_t to_fx16(float v) {
    v *= 65536.0f;
    if (v >  2147483520.0f) return INT32_MAX;
    if (v < -2147483520.0f) return INT32_MIN;
    return (int32_t)v;
}

// upGX UV (S7.8, 256 = one texture width), saturated to the int16 range
static inline int16_t to_uv(float v) {
    if (v >  32767.0f) return  32767;
    if (v < -32768.0f) return -32768;
    return (int16_t)lrintf(v);   // Round: a G_TEXTURE scale of 0xFFFF is just under 1.0
}

static void shader_function(const uint32_t* attributes_in,
                            upgx_engine_attributes_t* out) {

    const XVtx* v = (const XVtx*)attributes_in;

    out->pos[0] = to_fx16(v->x);
    out->pos[1] = to_fx16(v->y);
    out->pos[2] = to_fx16((v->z + v->w) * 0.5f);   // GL [-w, w] -> engine [0, w]
    out->pos[3] = to_fx16(v->w);

    out->col[0] = v->col[0];
    out->col[1] = v->col[1];
    out->col[2] = v->col[2];

    out->uv0[0] = to_uv(v->s);
    out->uv0[1] = to_uv(v->t);
}

const upgx_vertex_shader_t vertex_shader = (upgx_vertex_shader_t) {
    .uniform_memory = (uint32_t*)&uniform,
    .uniforms_words = UPGX_WORDS(sizeof(uniform)),
    .shader_func = shader_function
};


/* ----------------------- DISPLAY LIST PROCESSING ------------------- */

typedef struct {
    float mv[11][4][4]; // Matrix stack
    int mv_top;

    float proj[4][4];
    float mvp[4][4]; // mv[mv_top] * proj

    XVtx vbuf[16];
    u32  geomMode;

    // Lighting (G_MOVEMEM G_MV_L0.., G_MOVEWORD G_MW_NUMLIGHT)
    u8    light_col[8][3];   // Slots 0..num_lights-1 directional, slot num_lights ambient
    s8    light_dir[8][3];   // Eye space, as the game wrote them
    int   num_lights;        // Directional light count
    float light_obj[7][3];   // Directions in object space for the current modelview, normalised
    bool  lights_dirty;      // Lights or modelview changed since light_obj was computed

    // Fog factors (G_MOVEWORD G_MW_FOG), used once vertex alpha exists
    s16   fog_mul, fog_off;

    // G_TEXTURE
    bool  tex_on;
    u32   tex_tile;          // Render tile for triangles
    u16   tex_scale_s, tex_scale_t;   // 0.16 fixed point

    // Look-at axes for G_TEXTURE_GEN (G_MOVEMEM G_MV_LOOKATX/Y), eye space and object space
    s8    lookat_dir[2][3];
    float lookat_obj[2][3];
} rsp_state_t;

static rsp_state_t rsp;

//#define LOG_UNIMPLEMENTED

#ifdef LOG_UNIMPLEMENTED
#define LOG_UI(cmd) phos_logd(TAG, "%s unimplemented", cmd);
#else
#define LOG_UI(cmd)
#endif

#define C0(pos, width) (((u32) dl->words.w0 >> (pos)) & ((1u << (width)) - 1))
#define C1(pos, width) (((u32) dl->words.w1 >> (pos)) & ((1u << (width)) - 1))

static void mat_mul(float out[4][4], const float a[4][4], const float b[4][4]) {
    float r[4][4];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            r[i][j] = a[i][0] * b[0][j]
            + a[i][1] * b[1][j]
            + a[i][2] * b[2][j]
            + a[i][3] * b[3][j];
        }
    }
    memcpy(out, r, sizeof(r));
}

// Rotate eye-space light directions into object space so untransformed normals can be dotted
// with them, like the RSP. Row vectors (v_eye = v_obj * MV), so object = MV * eye (transpose).
static void update_lights(void) {
    const float (*m)[4] = (const float (*)[4])rsp.mv[rsp.mv_top];

    for (int i = 0; i < rsp.num_lights; i++) {
        float l[3] = {
            rsp.light_dir[i][0] / 127.0f,
            rsp.light_dir[i][1] / 127.0f,
            rsp.light_dir[i][2] / 127.0f,
        };
        float *o = rsp.light_obj[i];
        for (int r = 0; r < 3; r++)
            o[r] = m[r][0] * l[0] + m[r][1] * l[1] + m[r][2] * l[2];

        float len = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        if (len > 0.0f) {
            o[0] /= len; o[1] /= len; o[2] /= len;
        }
    }

    // Look-at axes for texture generation go through the same eye -> object rotation
    for (int i = 0; i < 2; i++) {
        float l[3] = {
            rsp.lookat_dir[i][0] / 127.0f,
            rsp.lookat_dir[i][1] / 127.0f,
            rsp.lookat_dir[i][2] / 127.0f,
        };
        float *o = rsp.lookat_obj[i];
        for (int r = 0; r < 3; r++)
            o[r] = m[r][0] * l[0] + m[r][1] * l[1] + m[r][2] * l[2];

        float len = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        if (len > 0.0f) {
            o[0] /= len; o[1] /= len; o[2] /= len;
        }
    }
    rsp.lights_dirty = false;
}

// Shade colour of a lit vertex: ambient + sum of max(0, n . L) * colour, capped at 255
static void light_vertex(const signed char nrm[3], u8 out[3]) {
    if (rsp.lights_dirty)
        update_lights();

    float nx = nrm[0] / 127.0f, ny = nrm[1] / 127.0f, nz = nrm[2] / 127.0f;
    const u8 *amb = rsp.light_col[rsp.num_lights];
    float c[3] = { amb[0], amb[1], amb[2] };

    for (int l = 0; l < rsp.num_lights; l++) {
        const float *L = rsp.light_obj[l];
        float dp = nx * L[0] + ny * L[1] + nz * L[2];
        if (dp > 0.0f) {
            c[0] += dp * rsp.light_col[l][0];
            c[1] += dp * rsp.light_col[l][1];
            c[2] += dp * rsp.light_col[l][2];
        }
    }

    for (int k = 0; k < 3; k++)
        out[k] = (u8)(c[k] > 255.0f ? 255.0f : c[k]);
}

// Vp component (quarter pixels) -> s15.16. Multiply, don't shift: vscale can be negative.
static inline int32_t vp_to_fx16(short v) {
    return (int32_t) v * (1 << 14);
}

static int s_cull = -1;

// upGX always depth-tests and writes Z, but the N64 draws with G_ZBUFFER off in painter's order
// (skybox and menu backgrounds first, HUD/text/transitions last). Until upGX has depth enable
// bits, those triangles get a depth that drops by one per triangle: at the back before any
// z-buffered geometry this frame, at the front after it. Later ones always win, like painter's.
#define NZ_BACK_START   0xFFFEu   // Cleared Z is 0xFFFF and the test is z < zbuf
#define NZ_FRONT_START  0x0800u   // Only geometry within ~1.03x the near plane is nearer
static u32  s_nz_back, s_nz_front;
static bool s_seen_zbuffer;

// RDP state for fill rectangles
static uintptr_t s_cimg, s_zimg;       // Current colour and depth images (G_SETCIMG / G_SETZIMG)
static u32       s_fill_raw;           // G_SETFILLCOLOR word as sent
static u16       s_fill_rgb565;        // Decoded for upGX
static bool      s_drawn_any;          // Any triangle this frame (a fill before that is a clear)
static float     s_vp[4];              // Current viewport in pixels: scale x, y, translate x, y

// Fill colour for a 16-bit colour image: two identical RGBA5551 pixels packed in one word
// (GPACK_RGBA5551(r, g, b, a) << 16 | same). Alpha is dropped, green widens 5 -> 6 bits.
static u16 rgba5551_to_rgb565(u16 c) {
    u16 r = (c >> 11) & 0x1F;
    u16 g = (c >>  6) & 0x1F;
    u16 b = (c >>  1) & 0x1F;
    return (u16)(r << 11 | ((g << 1) | (g >> 4)) << 5 | b);
}

/* ----------------------- TEXTURES ---------------------------------- */

// RDP tile descriptor (G_SETTILE + G_SETTILESIZE)
typedef struct {
    u32 fmt, siz, line, tmem;           // line in 64-bit words, tmem in 64-bit words
    u32 cms, cmt, masks, maskt, shifts, shiftt;
    u32 uls, ult, lrs, lrt;             // 10.2 fixed point
} rdp_tile_t;

// What a G_LOADBLOCK / G_LOADTILE put at a TMEM address. TMEM itself is not modelled:
// textures are read straight from the source in RAM when first used.
typedef struct {
    u32 tmem;
    const u8* src;      // First texel loaded
    u32 pitch;          // Bytes per row in the source, 0 = contiguous (use the render tile's line)
} rdp_load_t;

#define MAX_LOADS 8

static struct {
    struct { const u8* addr; u32 fmt, siz, width; } timg;    // G_SETTIMG
    rdp_tile_t tiles[8];
    rdp_load_t loads[MAX_LOADS];
    int        load_count;
    u32        othermode_h;
    u32        combine_w0, combine_w1;
} rdp;

// Converted and uploaded texture, keyed by where it came from
typedef struct {
    const u8* src;
    u32 key;                // fmt | siz | width | height
    u32 pitch;
    bool used;              // Slot taken
    bool valid;             // Upload worked (failures are cached too, so they're only logged once)
    upgx_texture_t tex;
} tex_entry_t;

#define TEX_CACHE_SIZE 4096   // Power of two. SM64 US has ~1,500 textures plus skybox tiles.
static tex_entry_t s_tex_cache[TEX_CACHE_SIZE];
static bool s_tex_cache_full_logged;

// Texture resolved for the current tile state, so it's not looked up per triangle
static struct {
    bool valid;             // Cached result below is current
    int  tile;              // For this tile
    const tex_entry_t* entry;
    float uls, ult;         // Tile origin in texels
    float scale_s, scale_t; // 2^-shift
    float inv_w, inv_h;     // 256 / size: texels -> upGX UV
} s_resolved;

static const tex_entry_t* s_attached_tex;   // Last texture given to upGX this frame
static int s_tev_textured = -1;             // Which TEV program is attached

static void texture_state_changed(void) {
    s_resolved.valid = false;
}

static u32 texel_bits(u32 siz) {
    return 4u << siz;   // G_IM_SIZ_4b = 0 .. G_IM_SIZ_32b = 3
}

// N64 texture data (big-endian, first 4-bit texel in the high nibble) -> upGX layout
// (little-endian 16-bit texels, first 4-bit texel in the low nibble, as upgx_util reads it).
// Returns a malloc'd buffer of tightly packed rows, or NULL for unsupported formats.
static u8* convert_texture(const u8* src, u32 fmt, u32 siz, u32 w, u32 h, u32 pitch,
                           upgx_texture_format_t* out_fmt) {
    u32 out_bpp_bits;
    switch (siz) {
        case G_IM_SIZ_16b: out_bpp_bits = 16; break;
        case G_IM_SIZ_32b: out_bpp_bits = 16; break;   // RGBA32 -> RGBA5551
        case G_IM_SIZ_8b:  out_bpp_bits = 8;  break;
        default:           out_bpp_bits = 4;  break;
    }

    if      (fmt == G_IM_FMT_RGBA && siz == G_IM_SIZ_16b) *out_fmt = UPGX_TEXTURE_RGBA5551;
    else if (fmt == G_IM_FMT_RGBA && siz == G_IM_SIZ_32b) *out_fmt = UPGX_TEXTURE_RGBA5551;
    else if (fmt == G_IM_FMT_IA   && siz == G_IM_SIZ_16b) *out_fmt = UPGX_TEXTURE_IA88;
    else if (fmt == G_IM_FMT_IA   && siz == G_IM_SIZ_8b)  *out_fmt = UPGX_TEXTURE_IA44;
    else if (fmt == G_IM_FMT_IA   && siz == G_IM_SIZ_4b)  *out_fmt = UPGX_TEXTURE_IA31;
    else if (fmt == G_IM_FMT_I    && siz == G_IM_SIZ_8b)  *out_fmt = UPGX_TEXTURE_I8;
    else if (fmt == G_IM_FMT_I    && siz == G_IM_SIZ_4b)  *out_fmt = UPGX_TEXTURE_I4;
    else return NULL;   // CI (needs the TLUT) and YUV: SM64 US doesn't use them

    size_t row_out = (size_t)w * out_bpp_bits / 8;
    u8* out = malloc(row_out * h);
    if (out == NULL)
        return NULL;

    for (u32 y = 0; y < h; y++) {
        const u8* in = src + (size_t)y * pitch;
        u8* o = out + (size_t)y * row_out;

        if (siz == G_IM_SIZ_16b) {
            for (u32 x = 0; x < w; x++) {      // Byte swap: same bit layout, other endianness
                o[x * 2]     = in[x * 2 + 1];
                o[x * 2 + 1] = in[x * 2];
            }
        } else if (siz == G_IM_SIZ_32b) {
            for (u32 x = 0; x < w; x++) {      // R, G, B, A bytes -> RGBA5551, little-endian
                const u8* p = in + x * 4;
                u16 c = (u16)((p[0] >> 3) << 11 | (p[1] >> 3) << 6 | (p[2] >> 3) << 1 | (p[3] >> 7));
                o[x * 2]     = (u8)c;
                o[x * 2 + 1] = (u8)(c >> 8);
            }
        } else if (siz == G_IM_SIZ_8b) {
            memcpy(o, in, w);                   // IA44 / I8: identical
        } else {
            for (u32 x = 0; x < w / 2; x++)     // Swap nibbles: first texel moves to the low one
                o[x] = (u8)(in[x] << 4 | in[x] >> 4);
        }
    }
    return out;
}

static u32 tex_hash(const u8* src, u32 key) {
    uintptr_t p = (uintptr_t)src;
    u32 h = (u32)(p ^ (p >> 17)) * 0x9E3779B1u ^ key * 0x85EBCA6Bu;
    return h & (TEX_CACHE_SIZE - 1);
}

// Find or create the upGX texture for this source and shape
static const tex_entry_t* texture_lookup(const u8* src, u32 fmt, u32 siz, u32 w, u32 h, u32 pitch) {
    u32 key = fmt << 29 | siz << 27 | w << 9 | h;
    u32 i = tex_hash(src, key);

    for (u32 probe = 0; probe < TEX_CACHE_SIZE; probe++, i = (i + 1) & (TEX_CACHE_SIZE - 1)) {
        tex_entry_t* e = &s_tex_cache[i];
        if (e->used) {
            if (e->src == src && e->key == key && e->pitch == pitch)
                return e->valid ? e : NULL;
            continue;
        }

        // New texture
        e->used = true;
        e->src = src;
        e->key = key;
        e->pitch = pitch;
        e->valid = false;

        if (w == 0 || h == 0 || w > 255 || h > 255) {
            phos_loge(TAG, "Texture %p is %ux%u, upGX allows up to 255x255", (const void*)src, w, h);
            return NULL;
        }

        upgx_texture_format_t ufmt;
        u8* buf = convert_texture(src, fmt, siz, w, h, pitch, &ufmt);
        if (buf == NULL) {
            phos_loge(TAG, "Texture %p: format %u size %u not supported", (const void*)src, fmt, siz);
            return NULL;
        }

        upgx_err_t err = upgx_util_texture_from_buffer(&e->tex, buf, w, h, ufmt);
        free(buf);
        if (err != UPGX_ERR_OK) {
            phos_loge(TAG, "Texture %p upload failed: %s", (const void*)src, upgx_util_err_to_str(err));
            return NULL;
        }

        e->valid = true;
        return e;
    }

    if (!s_tex_cache_full_logged) {
        phos_loge(TAG, "Texture cache full (%d entries)", TEX_CACHE_SIZE);
        s_tex_cache_full_logged = true;
    }
    return NULL;
}

// Shift field: 0 none, 1..10 divide by 2^n, 11..15 multiply by 2^(16-n)
static float shift_scale(u32 shift) {
    if (shift == 0)  return 1.0f;
    if (shift <= 10) return 1.0f / (float)(1u << shift);
    return (float)(1u << (16 - shift));
}

// Work out which texture a tile shows. Returns false if there is none to draw with.
static bool resolve_texture(int tile) {
    if (s_resolved.valid && s_resolved.tile == tile)
        return s_resolved.entry != NULL;

    s_resolved.valid = true;
    s_resolved.tile = tile;
    s_resolved.entry = NULL;

    const rdp_tile_t* t = &rdp.tiles[tile];

    const rdp_load_t* load = NULL;
    for (int i = 0; i < rdp.load_count; i++) {
        if (rdp.loads[i].tmem == t->tmem) {
            load = &rdp.loads[i];
            break;
        }
    }
    if (load == NULL || load->src == NULL)
        return false;

    u32 w = ((t->lrs - t->uls) >> 2) + 1;
    u32 h = ((t->lrt - t->ult) >> 2) + 1;

    // A wrap mask smaller than the tile means the texture repeats inside it
    if (t->masks && (1u << t->masks) < w) w = 1u << t->masks;
    if (t->maskt && (1u << t->maskt) < h) h = 1u << t->maskt;

    u32 pitch = load->pitch ? load->pitch : t->line * 8;
    if (pitch == 0)
        pitch = w * texel_bits(t->siz) / 8;

    s_resolved.entry = texture_lookup(load->src, t->fmt, t->siz, w, h, pitch);
    s_resolved.uls = (float)t->uls / 4.0f;
    s_resolved.ult = (float)t->ult / 4.0f;
    s_resolved.scale_s = shift_scale(t->shifts);
    s_resolved.scale_t = shift_scale(t->shiftt);
    s_resolved.inv_w = 256.0f / (float)w;
    s_resolved.inv_h = 256.0f / (float)h;
    return s_resolved.entry != NULL;
}

// Does the colour combiner read a texel for the colour output? (Alpha isn't supported yet.)
static bool combiner_uses_texture(void) {
    u32 w0 = rdp.combine_w0, w1 = rdp.combine_w1;
    u32 sel[8] = {
        (w0 >> 20) & 0xF, (w1 >> 28) & 0xF, (w0 >> 15) & 0x1F, (w1 >> 15) & 0x7,   // cycle 1 a b c d
        (w0 >>  5) & 0xF, (w1 >> 24) & 0xF, (w0 >>  0) & 0x1F, (w1 >>  6) & 0x7,   // cycle 2 a b c d
    };
    for (int i = 0; i < 8; i++) {
        if (sel[i] == G_CCMUX_TEXEL0 || sel[i] == G_CCMUX_TEXEL1)
            return true;
        if ((i == 2 || i == 6) && (sel[i] == G_CCMUX_TEXEL0_ALPHA || sel[i] == G_CCMUX_TEXEL1_ALPHA))
            return true;
    }
    return false;
}

static bool copy_mode(void) {
    return (rdp.othermode_h & (3u << G_MDSFT_CYCLETYPE)) == G_CYC_COPY;
}

static void use_tev(bool textured);

// Hand one triangle to upGX. Without G_ZBUFFER, depth is replaced to fake painter's order.
// tile >= 0 draws it textured from that tile; s and t are then in 10.5 texel units.
static void submit_triangle(const XVtx* a, const XVtx* b, const XVtx* c, bool zbuf, int tile) {
    bool textured = tile >= 0 && resolve_texture(tile);

    if (textured && s_attached_tex != s_resolved.entry) {
        upgx_attach_texture(&s_resolved.entry->tex);
        s_attached_tex = s_resolved.entry;
    }
    use_tev(textured);

    XVtx* o = (XVtx*)upgx_begin_triangles(3, UPGX_WORDS(sizeof(XVtx)),
        textured ? UPGX_VERTEX_GEN_Z_RGB_UV : UPGX_VERTEX_GEN_Z_RGB);

    o[0] = *a;
    o[1] = *b;
    o[2] = *c;

    for (int k = 0; k < 3; k++) {
        if (textured) {
            // 10.5 -> texels, shift, subtract the tile origin, then 256 per texture width
            o[k].s = (o[k].s / 32.0f * s_resolved.scale_s - s_resolved.uls) * s_resolved.inv_w;
            o[k].t = (o[k].t / 32.0f * s_resolved.scale_t - s_resolved.ult) * s_resolved.inv_h;
        } else {
            o[k].s = o[k].t = 0.0f;
        }
    }

    if (zbuf) {
        s_seen_zbuffer = true;
    } else {
        u32* counter = s_seen_zbuffer ? &s_nz_front : &s_nz_back;
        // Want z/w = d after the shader's (z + w) / 2, so z = (2d - 1) * w
        float d = (float)*counter / 65536.0f;
        if (*counter > 1) (*counter)--;
        for (int k = 0; k < 3; k++)
            o[k].z = (2.0f * d - 1.0f) * o[k].w;
    }

    upgx_end_triangles();
    s_drawn_any = true;
}

static void update_cull(void) {
    int mode = UPGX_CULL_NONE;
    if (rsp.geomMode & G_CULL_FRONT) mode |= UPGX_CULL_FRONT;
    if (rsp.geomMode & G_CULL_BACK)  mode |= UPGX_CULL_BACK;   // Both bits: cull everything

    if (mode != s_cull) {
        s_cull = mode;
        upgx_cull((upgx_cull_mode_t)mode);
    }
}

static void run_dl(const Gfx* dl) {
    while(true) {
        uint8_t opcode = dl->words.w0 >> 24;

        switch (opcode) {
            /* CONTROL COMMANDS */

            case (u8)G_DL: {
                uint8_t no_push = (dl->words.w0 >> 16) & 0xFF;
                if(no_push == G_DL_PUSH) {
                    // call
                    run_dl((const Gfx*)dl->words.w1);
                } else {
                    dl = (const Gfx*)dl->words.w1 - 1;
                }
            }
            break;

            case (u8)G_ENDDL:
                return;

            case (u8)G_CULLDL:
                LOG_UI("G_CULLDL");
                break;;

            case (u8)G_NOOP:
            case (u8)G_SPNOOP:
                break;;

            /* GEOMETRY COMMANDS */
            case (u8)G_TRI1: {
                // Three points of a triangle (F3D_OLD indices are vertex * 10)
                u32 ia = C1(16, 8) / 10, ib = C1(8, 8) / 10, ic = C1(0, 8) / 10;
                if (ia >= 16 || ib >= 16 || ic >= 16) {
                    phos_loge(TAG, "G_TRI1 vertex index out of range: %u %u %u", ia, ib, ic);
                    break;
                }

                XVtx *a = &rsp.vbuf[ia];
                XVtx *b = &rsp.vbuf[ib];
                XVtx *c = &rsp.vbuf[ic];

                bool zbuf = (rsp.geomMode & G_ZBUFFER) != 0;

                // All three outside the same frustum plane. Without the Z buffer depth is
                // replaced below, so the near/far bits don't count.
                if (a->clip & b->clip & c->clip & (zbuf ? 0x3F : 0x0F)) break;

                bool textured = rsp.tex_on && combiner_uses_texture();
                submit_triangle(a, b, c, zbuf, textured ? (int)rsp.tex_tile : -1);
                break;
            }

            case (u8)G_VTX: {
                // Load triangles into the internal RSP buffer
                const Vtx* src = (const Vtx*) dl->words.w1;
                u32 n = C0(0, 16) / sizeof(Vtx);

                u32 v0 = C0(16, 4);
                for(u32 i = 0; i < n && v0 + i < 16; i++) {
                    const float *o = src[i].v.ob;
                    XVtx *d = &rsp.vbuf[v0 + i];
                    float (*M)[4] = rsp.mvp;

                    // Transform it by the MVP matrix
                    d->x = o[0]*M[0][0] + o[1]*M[1][0] + o[2]*M[2][0] + M[3][0];
                    d->y = o[0]*M[0][1] + o[1]*M[1][1] + o[2]*M[2][1] + M[3][1];
                    d->z = o[0]*M[0][2] + o[1]*M[1][2] + o[2]*M[2][2] + M[3][2];
                    d->w = o[0]*M[0][3] + o[1]*M[1][3] + o[2]*M[2][3] + M[3][3];

                    d->clip = (d->x < -d->w) << 0 | (d->x > d->w) << 1 |    // which planes it's outside
                    (d->y < -d->w) << 2 | (d->y > d->w) << 3 |
                    (d->z < -d->w) << 4 | (d->z > d->w) << 5;

                    // Shade colour: lit vertices hold a normal in cn[0..2], unlit ones a colour
                    if (rsp.geomMode & G_LIGHTING) {
                        light_vertex(src[i].n.n, d->col);
                    } else {
                        d->col[0] = src[i].v.cn[0];
                        d->col[1] = src[i].v.cn[1];
                        d->col[2] = src[i].v.cn[2];
                    }

                    // Texture coordinates, scaled here like the RSP does (10.5 texel units).
                    // G_TEXTURE_GEN (environment mapping) makes them from the normal instead:
                    // its dot with each look-at axis, mapped to [0, 0.5] and scaled, as in sm64-port.
                    if ((rsp.geomMode & (G_TEXTURE_GEN | G_LIGHTING)) == (G_TEXTURE_GEN | G_LIGHTING)) {
                        if (rsp.lights_dirty) update_lights();
                        const signed char* nrm = src[i].n.n;
                        float nx = nrm[0] / 127.0f, ny = nrm[1] / 127.0f, nz = nrm[2] / 127.0f;
                        const float* lx = rsp.lookat_obj[0];
                        const float* ly = rsp.lookat_obj[1];
                        float dx = nx * lx[0] + ny * lx[1] + nz * lx[2];
                        float dy = nx * ly[0] + ny * ly[1] + nz * ly[2];
                        d->s = (dx + 1.0f) * 0.25f * rsp.tex_scale_s;
                        d->t = (dy + 1.0f) * 0.25f * rsp.tex_scale_t;
                    } else {
                        d->s = src[i].v.tc[0] * (float)rsp.tex_scale_s / 65536.0f;
                        d->t = src[i].v.tc[1] * (float)rsp.tex_scale_t / 65536.0f;
                    }
                }
                break;
            }

            case (u8)G_MTX: {
                float (*m)[4] = (float (*)[4])dl->words.w1;

                u32 flags = C0(16, 8);
                if(flags & G_MTX_PROJECTION) {
                    // Handle projection matrix
                    if (flags & G_MTX_LOAD) {
                        memcpy(rsp.proj, m, sizeof(rsp.proj));
                    } else {
                        mat_mul(rsp.proj, m, rsp.proj);
                    }
                } else {
                    if (flags & G_MTX_PUSH) {
                        if (rsp.mv_top < 10) {
                            rsp.mv_top++;
                            memcpy(rsp.mv[rsp.mv_top], rsp.mv[rsp.mv_top - 1], sizeof(rsp.mv[0]));
                        } else {
                            phos_loge(TAG, "Matrix stack overflow");
                        }
                    }

                    if(flags & G_MTX_LOAD) {
                        memcpy(rsp.mv[rsp.mv_top], m, sizeof(rsp.mv[rsp.mv_top]));
                    } else {
                        mat_mul(rsp.mv[rsp.mv_top], m, rsp.mv[rsp.mv_top]);
                    }
                    rsp.lights_dirty = true;
                }

                mat_mul(rsp.mvp, rsp.mv[rsp.mv_top], rsp.proj);
                break;;
            }

            case (u8)G_POPMTX:
                if (rsp.mv_top > 0) rsp.mv_top--;
                mat_mul(rsp.mvp, rsp.mv[rsp.mv_top], rsp.proj);
                rsp.lights_dirty = true;
                break;;


            case (u8)G_SETGEOMETRYMODE:
                rsp.geomMode |=  (u32)dl->words.w1;
                update_cull();
                break;
            case (u8)G_CLEARGEOMETRYMODE:
                rsp.geomMode &= ~(u32)dl->words.w1;
                update_cull();
                break;

            case (u8) G_MOVEMEM:
                if (C0(16, 8) == G_MV_VIEWPORT) {
                    const Vp_t *vp = &((const Vp *) dl->words.w1)->vp;
                    const int32_t viewport_matrix[2][2] = {
                        {  vp_to_fx16(vp->vscale[0]), vp_to_fx16(vp->vtrans[0]) },   // x: scale, translate
                        { -vp_to_fx16(vp->vscale[1]), vp_to_fx16(vp->vtrans[1]) },   // y: negated scale (see below)
                    };
                    upgx_set_view_matrix(viewport_matrix);

                    s_vp[0] = vp->vscale[0] / 4.0f;  s_vp[1] = vp->vscale[1] / 4.0f;
                    s_vp[2] = vp->vtrans[0] / 4.0f;  s_vp[3] = vp->vtrans[1] / 4.0f;
                } else if (C0(16, 8) >= G_MV_L0 && C0(16, 8) <= G_MV_L7) {
                    // Light slot: 0x86, 0x88, ... SM64's gsSPSetLights1 puts the directional
                    // light in slot 0 and the ambient in slot 1. Ambient_t shares Light_t's start.
                    int n = (int)(C0(16, 8) - G_MV_L0) / 2;
                    const Light_t *l = &((const Light *)dl->words.w1)->l;
                    memcpy(rsp.light_col[n], l->col, 3);
                    memcpy(rsp.light_dir[n], l->dir, 3);
                    rsp.lights_dirty = true;
                } else if (C0(16, 8) == G_MV_LOOKATX || C0(16, 8) == G_MV_LOOKATY) {
                    // F3D_OLD: LOOKATX = 0x84, LOOKATY = 0x82. SM64 sets them every frame
                    // from guLookAtReflect (rendering_graph_node.c:147).
                    int axis = C0(16, 8) == G_MV_LOOKATX ? 0 : 1;
                    const Light_t *l = &((const Light *)dl->words.w1)->l;
                    memcpy(rsp.lookat_dir[axis], l->dir, 3);
                    rsp.lights_dirty = true;
                } else {
                    LOG_UI("G_MOVEMEM");
                }
                break;

            case (u8)G_MOVEWORD:
                switch (C0(0, 8)) {   // F3D_OLD: index in the low byte
                    case G_MW_NUMLIGHT: {
                        // NUML(n) = (n + 1) * 32 + 0x80000000
                        int n = (int)(((u32)dl->words.w1 - 0x80000000u) / 32) - 1;
                        rsp.num_lights = n < 0 ? 0 : n > 7 ? 7 : n;
                        rsp.lights_dirty = true;
                        break;
                    }
                    case G_MW_FOG:
                        rsp.fog_mul = (s16)((u32)dl->words.w1 >> 16);
                        rsp.fog_off = (s16)(u32)dl->words.w1;
                        break;
                    default:   // G_MW_SEGMENT is a no-op with NO_SEGMENTED_MEMORY
                        LOG_UI("G_MOVEWORD");
                        break;
                }
                break;

            case (u8)G_TEXTURE:
                // w0: level (11, 3), tile (8, 3), on (0, 8). w1: s scale, t scale (0.16).
                rsp.tex_on      = C0(0, 8) != 0;
                rsp.tex_tile    = C0(8, 3);
                rsp.tex_scale_s = (u16)C1(16, 16);
                rsp.tex_scale_t = (u16)C1(0, 16);
                break;

            case (u8)G_RDPHALF_1:   // Fast3D gSPPerspNormalize(s): w1 = W scale for the RSP's fixed-point divide.
                break;              // Not needed with float math.

            /* TEXTURES */
            case (u8)G_SETTIMG:
                rdp.timg.addr  = (const u8*)dl->words.w1;
                rdp.timg.fmt   = C0(21, 3);
                rdp.timg.siz   = C0(19, 2);
                rdp.timg.width = C0(0, 12) + 1;
                break;

            case (u8)G_SETTILE: {
                rdp_tile_t* t = &rdp.tiles[C1(24, 3)];
                t->fmt    = C0(21, 3);
                t->siz    = C0(19, 2);
                t->line   = C0(9, 9);
                t->tmem   = C0(0, 9);
                t->cmt    = C1(18, 2);
                t->maskt  = C1(14, 4);
                t->shiftt = C1(10, 4);
                t->cms    = C1(8, 2);
                t->masks  = C1(4, 4);
                t->shifts = C1(0, 4);
                texture_state_changed();
                break;
            }

            case (u8)G_SETTILESIZE: {
                rdp_tile_t* t = &rdp.tiles[C1(24, 3)];
                t->uls = C0(12, 12);
                t->ult = C0(0, 12);
                t->lrs = C1(12, 12);
                t->lrt = C1(0, 12);
                texture_state_changed();
                break;
            }

            case (u8)G_LOADBLOCK:
            case (u8)G_LOADTILE: {
                // Record what lands at the load tile's TMEM address. LOADBLOCK copies texels
                // in a run (uls is the first texel); LOADTILE copies a rectangle (10.2 coords).
                const rdp_tile_t* lt = &rdp.tiles[C1(24, 3)];
                u32 bits = texel_bits(rdp.timg.siz);
                u32 uls = C0(12, 12), ult = C0(0, 12);
                rdp_load_t load = { .tmem = lt->tmem };

                if (opcode == (u8)G_LOADBLOCK) {
                    load.src = rdp.timg.addr + ((size_t)ult * rdp.timg.width + uls) * bits / 8;
                    load.pitch = 0;
                } else {
                    load.src = rdp.timg.addr + ((size_t)(ult >> 2) * rdp.timg.width + (uls >> 2)) * bits / 8;
                    load.pitch = rdp.timg.width * bits / 8;
                }

                int slot = rdp.load_count;
                for (int i = 0; i < rdp.load_count; i++) {
                    if (rdp.loads[i].tmem == load.tmem) { slot = i; break; }
                }
                if (slot == MAX_LOADS) {          // Full: drop the oldest
                    memmove(&rdp.loads[0], &rdp.loads[1], sizeof(rdp.loads[0]) * (MAX_LOADS - 1));
                    slot = MAX_LOADS - 1;
                } else if (slot == rdp.load_count) {
                    rdp.load_count++;
                }
                rdp.loads[slot] = load;
                texture_state_changed();
                break;
            }

            case (u8)G_LOADTLUT:
                LOG_UI("G_LOADTLUT");   // Palettes: SM64 US has no CI textures
                break;

            case (u8)G_RDPHALF_2:     // Only meaningful after G_TEXRECT, which consumes it
            case (u8)G_RDPHALF_CONT:
                break;

            /* COLOR BLENDING */

            case (u8)G_SETCOMBINE:
                // Only used to tell whether a draw is textured, for now
                rdp.combine_w0 = (u32)dl->words.w0 & 0x00FFFFFF;
                rdp.combine_w1 = (u32)dl->words.w1;
                break;

            case (u8)G_SETOTHERMODE_L:
                LOG_UI("G_SETOTHERMODE_L");
                break;

            case (u8)G_SETOTHERMODE_H: {
                // F3D_OLD: shift (8, 8), length (0, 8); w1 holds the new bits in place
                u32 sft = C0(8, 8), len = C0(0, 8);
                u32 mask = (len >= 32 ? 0xFFFFFFFFu : ((1u << len) - 1)) << sft;
                rdp.othermode_h = (rdp.othermode_h & ~mask) | ((u32)dl->words.w1 & mask);
                break;
            }

            case 0xFB: // SETENVCOLOR
                LOG_UI("SETENVCOLOR");
                break;

            case 0xFA: // SETPRIMCOLOR
                LOG_UI("SETPRIMCOLOR");
                break;

            case 0xF8: // SETFOGCOLOR
                LOG_UI("SETFOGCOLOR");
                break;

            case 0xF9: // SETBLENDCOLOR
                LOG_UI("SETBLENDCOLOR");
                break;

            case (u8)G_SETFILLCOLOR:
                // Only meaningful for the next G_FILLRECT. When the colour image is the Z buffer
                // this is a depth value (GPACK_ZDZ), not a colour; the fill rect handles that.
                s_fill_raw = (u32)dl->words.w1;
                s_fill_rgb565 = rgba5551_to_rgb565((u16)(s_fill_raw & 0xFFFF));
                break;

            /* RECTS, RENDER TARGETS, SYNCS */
            case (u8)G_FILLRECT: {
                // F3D_OLD: integer pixels at bit 14 (10.2 fixed point). In fill mode the
                // lower-right corner is inclusive.
                int lrx = C0(14, 10), lry = C0(2, 10);
                int ulx = C1(14, 10), uly = C1(2, 10);

                // Z buffer clear: upGX clears depth per tile on its own
                if (s_zimg != 0 && s_cimg == s_zimg)
                    break;

                // A screen-wide fill before anything is drawn is the frame clear
                if (!s_drawn_any && ulx <= 0 && lrx >= FB_WIDTH - 1 && (lry - uly) >= FB_HEIGHT / 2) {
                    upgx_set_clear_color(s_fill_rgb565);
                    break;
                }

                // Anything else (screen borders, backgrounds over geometry): two triangles in
                // clip space through the current viewport, w = 1, no culling.
                if (s_vp[0] == 0.0f || s_vp[1] == 0.0f)
                    break;

                float x0 = ((float)ulx        - s_vp[2]) / s_vp[0];
                float x1 = ((float)lrx + 0.5f - s_vp[2]) / s_vp[0];   // +0.5 floors to lrx: inclusive
                float y0 = (s_vp[3] - (float)uly)        / s_vp[1];   // View matrix flips y
                float y1 = (s_vp[3] - (float)lry - 0.5f) / s_vp[1];

                XVtx q[4] = {0};
                float px[4] = { x0, x1, x1, x0 };
                float py[4] = { y0, y0, y1, y1 };
                for (int k = 0; k < 4; k++) {
                    q[k].x = px[k];  q[k].y = py[k];  q[k].z = 0.0f;  q[k].w = 1.0f;
                    q[k].col[0] = (u8)(((s_fill_rgb565 >> 11) & 0x1F) << 3);
                    q[k].col[1] = (u8)(((s_fill_rgb565 >>  5) & 0x3F) << 2);
                    q[k].col[2] = (u8)(( s_fill_rgb565        & 0x1F) << 3);
                }

                int saved_cull = s_cull;
                if (saved_cull != UPGX_CULL_NONE) upgx_cull(UPGX_CULL_NONE);
                submit_triangle(&q[0], &q[1], &q[2], false, -1);
                submit_triangle(&q[0], &q[2], &q[3], false, -1);
                if (saved_cull != UPGX_CULL_NONE) upgx_cull((upgx_cull_mode_t)saved_cull);
                break;
            }

            case (u8)G_TEXRECT:
            case (u8)G_TEXRECTFLIP: {
                // Three commands: TEXRECT, RDPHALF_2 (s, t), RDPHALF_CONT (dsdx, dtdy)
                const Gfx *st = dl + 1;
                const Gfx *dd = dl + 2;
                u32 lrx  = C0(12, 12),        lry  = C0(0, 12);    // 10.2 fixed point
                int tile = (int)C1(24, 3);
                u32 ulx  = C1(12, 12),        uly  = C1(0, 12);
                s16 s    = (s16)(st->words.w1 >> 16), t    = (s16) st->words.w1;   // s10.5
                s16 dsdx = (s16)(dd->words.w1 >> 16), dtdy = (s16) dd->words.w1;   // s5.10
                bool flip = opcode == (u8)G_TEXRECTFLIP;
                dl += 2;

                if (s_vp[0] == 0.0f || s_vp[1] == 0.0f)
                    break;

                // Copy mode writes 4 pixels a clock, so dsdx is 4x and the corner is inclusive.
                // In 1/2-cycle mode the lower-right edge is exclusive.
                bool copy = copy_mode();
                float ds = dsdx / 32.0f, dt = dtdy / 32.0f;          // 10.5 units per pixel
                if (copy) ds /= 4.0f;

                float x0 = ulx / 4.0f, y0 = uly / 4.0f;
                float last_x = copy ? (float)(lrx >> 2) : ceilf(lrx / 4.0f) - 1.0f;
                float last_y = copy ? (float)(lry >> 2) : ceilf(lry / 4.0f) - 1.0f;
                if (last_x < x0 || last_y < y0)
                    break;

                float spanx = last_x - x0, spany = last_y - y0;   // Pixels to the last column/row

                // Corners: top-left, top-right, bottom-right, bottom-left. Flip swaps the axes.
                float px[4] = { x0, last_x + 0.5f, last_x + 0.5f, x0 };
                float py[4] = { y0, y0, last_y + 0.5f, last_y + 0.5f };
                float cs[4], ct[4];
                for (int k = 0; k < 4; k++) {
                    float fx = (k == 1 || k == 2) ? spanx : 0.0f;
                    float fy = (k >= 2) ? spany : 0.0f;
                    cs[k] = s + (flip ? fy : fx) * ds;
                    ct[k] = t + (flip ? fx : fy) * dt;
                }

                XVtx q[4] = {0};
                for (int k = 0; k < 4; k++) {
                    q[k].x = (px[k] - s_vp[2]) / s_vp[0];
                    q[k].y = (s_vp[3] - py[k]) / s_vp[1];   // View matrix flips y
                    q[k].z = 0.0f;
                    q[k].w = 1.0f;
                    q[k].col[0] = q[k].col[1] = q[k].col[2] = 255;   // White: the texel shows as is
                    q[k].s = cs[k];
                    q[k].t = ct[k];
                }

                bool textured = copy || combiner_uses_texture();

                int saved_cull = s_cull;
                if (saved_cull != UPGX_CULL_NONE) upgx_cull(UPGX_CULL_NONE);
                submit_triangle(&q[0], &q[1], &q[2], false, textured ? tile : -1);
                submit_triangle(&q[0], &q[2], &q[3], false, textured ? tile : -1);
                if (saved_cull != UPGX_CULL_NONE) upgx_cull((upgx_cull_mode_t)saved_cull);
                break;
            }

            case (u8)G_SETCIMG:
                s_cimg = (uintptr_t)dl->words.w1;
                break;

            case (u8)G_SETZIMG:
                s_zimg = (uintptr_t)dl->words.w1;
                break;

            case (u8)G_SETSCISSOR:
                upgx_scissor(
                    C0(12, 12) >> 2, C0(0, 12) >> 2,    // ulx, uly
                    C1(12, 12) >> 2, C1(0, 12) >> 2);   // lrx, lry (exclusive)
                break;

            case 0xE7:
            case 0xE6:
            case 0xE8:
            case 0xE9: // Syncs
                break;

            default:
                phos_loge(TAG, "Unknown Opcode: %d", opcode);
                break;
        }

        dl++;
    }
}

const upgx_tev_stage_t tev_stages[] = {
    // Just show vertex colors
    (upgx_tev_stage_t) {
        .instr = UPGX_TEV_INSTR_BYPASS_A | UPGX_TEV_INSTR_COMPLMENT_B |
        UPGX_TEV_INSTR_BREAK,
        .fld_a = {0},
        .fld_b = {0},
    }
};

const upgx_tev_program_t tev_program = {
    .stage_count = sizeof(tev_stages) / sizeof(tev_stages[0]),
    .stages = tev_stages
};

// Textured draws. TODO: replace this stage with one that outputs the texel (or texel x vertex
// colour, which is SM64's usual G_CC_MODULATERGB). Until then textured geometry shows the
// vertex colour only. The full colour combiner mapping comes later.
const upgx_tev_stage_t tev_stages_textured[] = {
    (upgx_tev_stage_t) {
        .instr = UPGX_TEV_INSTR_BYPASS_A | UPGX_TEV_INSTR_BYPASS_B |
        UPGX_TEV_INSTR_BREAK,
        .fld_a = {0},
        .fld_b = {0},
    }
};

const upgx_tev_program_t tev_program_textured = {
    .stage_count = sizeof(tev_stages_textured) / sizeof(tev_stages_textured[0]),
    .stages = tev_stages_textured
};

static void use_tev(bool textured) {
    if ((int)textured != s_tev_textured) {
        upgx_attach_tev_program(textured ? &tev_program_textured : &tev_program);
        s_tev_textured = textured;
    }
}

int frame = 0;

void emu_fast3d_exec_display_list(Gfx* dl) {
    upgx_engine_attachment_t* attr = &attachments[frame_index];

    upgx_begin_tiles(attr);

    upgx_set_clear_color(UPGX_TO_RGB565(230, 230, 250));

    upgx_attach_tev_program(&tev_program);
    s_tev_textured = 0;

    upgx_use_vertex_shader(&vertex_shader);

    // Fresh RSP state each frame: identity matrices, no geometry mode
    memset(&rsp, 0, sizeof(rsp));
    rsp.lights_dirty = true;   // No lights yet: ambient slot 0 is black
    for (int i = 0; i < 4; i++) {
        rsp.mv[0][i][i] = 1.0f;
        rsp.proj[i][i]  = 1.0f;
        rsp.mvp[i][i]   = 1.0f;
    }
    s_cull = -1;
    update_cull();

    s_nz_back = NZ_BACK_START;
    s_nz_front = NZ_FRONT_START;
    s_seen_zbuffer = false;
    s_drawn_any = false;
    s_cimg = s_zimg = 0;
    s_fill_raw = 0;
    s_fill_rgb565 = 0;

    // Texture state: the engine starts every frame with a fresh pipeline state, so the
    // first textured draw must attach again. The texture cache itself persists.
    memset(&rdp, 0, sizeof(rdp));
    s_attached_tex = NULL;
    texture_state_changed();

    run_dl(dl);

    upgx_end_tiles();

    upgx_flush();

    // 4250

    phos_logi(TAG, "%d", frame++);

    if(frame == 4250) {
        upgx_serialize_attach(attr, "/home/rainbain/Documents/personal_projects/Phone/software/phosphorus/fpga/upGX/control.hex", "/home/rainbain/Documents/personal_projects/Phone/software/phosphorus/fpga/upGX/vram.bin");
    } else {
        upgx_serialize_attach(attr, NULL, NULL);
    }

    frame_index = next_index(frame_index);
    upgx_util_framebuffer_present(&framebuffers[frame_index]);
}
