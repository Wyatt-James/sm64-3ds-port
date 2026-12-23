#ifdef TARGET_N3DS

#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <stddef.h>

#include "gfx_citro3d_constants.h"
#include "gfx_citro3d_emulator.h"
#include "gfx_citro3d_alt.h"
#include "gfx_citro3d_screens.h"
#include "gfx_citro3d_helpers.h"
#include "gfx_citro3d_wrappers.h"
#include "gfx_citro3d_fog_cache.h"
#include "gfx_citro3d_internal_types.h"
#include "gfx_citro3d_context.h"

#include "src/pc/bit_flag.h"
#include "src/pc/pc_macros.h"

#include "src/pc/n3ds/n3ds_hid.h"
#include "src/pc/n3ds/n3ds_config.h"

#include "src/pc/gfx/gfx_pc.h"
#include "src/pc/gfx/windowing_apis/3ds/gfx_3ds.h"
#include "src/pc/gfx/shader_programs/gfx_n3ds_shprog_emu64.h"

#include "src/pc/gfx/gfx_cc.h"
#include "src/pc/gfx/gfx_rendering_api.h"

#include "src/pc/gfx/color_formats.h"
#include "src/pc/gfx/color_conversion.h"
#include "src/pc/gfx/texture_conversion.h"

#if !N3DS_DEBUG
#define printf(...) do {} while(0)
#endif

#define VERTEX_BUFFER_NUM_BYTES (VERTEX_BUFFER_NUM_VERTS * EMU64_STRIDE_UNIT_SIZE) // 1MB

#define OPT_ON 1
#define OPT_SELECTABLE 2
#define OPT_OFF 3

#define OPTIMIZATION_SETTING OPT_ON

#if OPTIMIZATION_SETTING == OPT_ON
#define ENABLE_OPTIMIZATIONS          true  // If disabled, optimizations are forced OFF.
#define FORCE_OPTIMIZATIONS           true  // If enabled, optimizations are forced ON, unless ENABLE_OPTIMIZATIONS is false.

#elif OPTIMIZATION_SETTING == OPT_SELECTABLE
#define ENABLE_OPTIMIZATIONS          true  // If disabled, optimizations are forced OFF.
#define FORCE_OPTIMIZATIONS           false // If enabled, optimizations are forced ON, unless ENABLE_OPTIMIZATIONS is false.

#elif OPTIMIZATION_SETTING == OPT_OFF
#define ENABLE_OPTIMIZATIONS          false // If disabled, optimizations are forced OFF.
#define FORCE_OPTIMIZATIONS           false // If enabled, optimizations are forced ON, unless ENABLE_OPTIMIZATIONS is false.

#else
#error Invalid OPTIMIZATION_SETTING
#endif

#define CTX_NOTIFY(flag_)   FLAG_SET(ctx.flags, flag_)
#define CTX_CLEAR(flag_)    FLAG_CLEAR(ctx.flags, flag_)
#define OPT_ENABLED(flag_)  (ENABLE_OPTIMIZATIONS && ((FORCE_OPTIMIZATIONS) || (flag_))) // Optimization flag. Use: if (OPT_ENABLED(flag)) {fast path} else {slow path}
#define OPT_DISABLED(flag_) (!OPT_ENABLED(flag_))                                        // Optimization flag. Use: if (OPT_DISABLED(flag)) {slow path} else {fast path}

typedef struct {
    C3D_Mtx model_view, transposed_model_view, game_projection;
} GameMtxSet;

typedef struct
{
    bool consecutive_fog,
         consecutive_stereo_p_mtx,
         alpha_test,
         gpu_textures,
         viewport_and_scissor,
         texture_settings_1,
         texture_settings_2,
         change_shader_on_cc_change,
         consecutive_vertex_load_flags,
         consecutive_color_combiner,
         consecutive_shader,
         consecutive_cc_mappings;
} OptimizationFlags;

// Logs how many drawcalls are rejected to prevent buffer overruns.
static size_t num_rejected_draw_calls;

// If we run out, returns pool[0]
static VertexBuffer vertex_buffers[EMU64_NUM_VERTEX_FORMATS];
static uint8_t num_vertex_buffers;

// Position is assumed to always be present
static ShaderProgram shader_program_pool[EMU64_VBO_PERMUTATIONS >> 1];

// If we run out, wraps to 0.
static ColorCombiner color_combiner_pool[MAX_COLOR_COMBINERS];
static uint8_t num_color_combiners; // Assumed never 0 after init

// If we run out, wraps to 0.
static TexHandle texture_pool[MAX_TEXTURES];
static uint16_t api_texture_index;

// Miscellaneous stuff
static struct FogCache fog_cache;
static struct IodConfig iod_config;
static enum Stereoscopic3dMode stereo_3d_mode;
static float slider_level;

// Selectable groups of N64 matrix sets
static ALIGNED(32) GameMtxSet rsp_matrix_sets[NUM_MATRIX_SETS];
static bool recalculate_stereo_matrices;

// Used to update some things whenever the N3DS_DisplayMode changes.
// Not stored in the context because it doesn't really have anything to do with it.
static N3DS_DisplayMode old_display_mode;

// The current matrices.
// projection_2d is the 3DS-specific P-matrix used in 2D rendering.
// projection_left/right are the 3DS-specific P-matrices used in 3D rendering.
// model_view is the N64 MV-matrix.
// game_projection is the N64 P-matrix.
static C3D_Mtx  projection_2d    ALIGNED(32),
                projection_left  ALIGNED(32),
                projection_right ALIGNED(32);
static GameMtxSet* game_matrix_set;

static OptimizationFlags optimize;
static RenderContext ctx;

// --------------- Forward Declarations ---------------
static VertexBuffer* internal_citro3d_setup_vertex_buffer(const struct n3ds_shader_vbo_info* vbo_info, C3D_AttrInfo attr_info);
static VertexBuffer* internal_citro3d_lookup_or_create_vertex_buffer(const struct n3ds_shader_vbo_info* vbo_info, C3D_AttrInfo attr_info);
static ShaderProgram* internal_citro3d_create_new_shader(Emu64ShaderFeatures shader_features);
static ColorCombiner* internal_citro3d_create_color_combiner(ColorCombinerId cc_id);
static void internal_citro3d_select_shader();
static void internal_citro3d_select_color_combiner(ColorCombiner* cc);
static void internal_citro3d_recalculate_stereo_matrices();
static void internal_citro3d_update_3d_slider();
static void internal_citro3d_init_rendering_state();
static void internal_citro3d_load_default_texture();
static void internal_citro3d_init_texture_pools();
static void internal_citro3d_submit_texture_for_vram_upload(TexHandle* handle);
static void internal_citro3d_upload_textures_to_vram();

// --------------- Internal-use functions ---------------

// Recalculates which shader to use. This function uses CTX_SHADER
// as a bit of an optimization, rather than an external flag.
static void internal_citro3d_select_shader()
{
    if (ctx.flags & CTX_SHADER || OPT_DISABLED(optimize.consecutive_shader))
    {
        Emu64ShaderFeatures shader_features = ctx.color_combiner->shader_features;
        if (ctx.vertex_load_flags.enable_lighting) {
            shader_features &= ~EMU64_VBO_COLOR;
            shader_features |= EMU64_VBO_NORMALS;
        }
        
        ShaderProgram* prg = &shader_program_pool[shader_features >> 1];

        if (ctx.shader_program != prg || OPT_DISABLED(optimize.consecutive_shader))
            ctx.shader_program  = prg;
        else
            CTX_CLEAR(CTX_SHADER);
    }
}

// Forcefully selects a color combiner, ignoring optimization
static void internal_citro3d_select_color_combiner(ColorCombiner* cc)
{
    ColorCombiner* old = ctx.color_combiner;
    ctx.color_combiner = cc;

    CTX_NOTIFY(CTX_TEXENV | CTX_SHADER);

    bool cc_mappings_different = cc->cc_mapping_identifier != old->cc_mapping_identifier;
    if (cc_mappings_different || OPT_DISABLED(optimize.consecutive_cc_mappings))
        CTX_NOTIFY(CTX_SHADER_INPUT_MAPPING);

    if (ctx.fog_enabled != cc->cc_features.opt_fog || OPT_DISABLED(optimize.consecutive_fog)) {
        ctx.fog_enabled  = cc->cc_features.opt_fog;
        CTX_NOTIFY(CTX_FOG);
    }

    uint8_t alpha_test = cc->cc_features.opt_texture_edge & cc->cc_features.opt_alpha;
    if (ctx.alpha_test != alpha_test || OPT_DISABLED(optimize.alpha_test)) {
        ctx.alpha_test  = alpha_test;
        CTX_NOTIFY(CTX_ALPHA_TEST);
    }
}

// Recalculates the stereoscopic projection matrices.
static void internal_citro3d_recalculate_stereo_matrices()
{
    if (stereo_3d_mode == STEREO_MODE_2D) {
        memcpy(&projection_left, &projection_2d, sizeof(C3D_Mtx));
    } else {
        Mtx_Identity(&projection_right);
        citro3d_helpers_mtx_stereo_tilt(&projection_left,  &projection_right, stereo_3d_mode, -iod_config.z, -iod_config.w, slider_level);
        citro3d_helpers_mtx_stereo_tilt(&projection_right, &projection_right, stereo_3d_mode,  iod_config.z,  iod_config.w, slider_level);
        citro3d_helpers_apply_projection_mtx_preset(&projection_left);
        citro3d_helpers_apply_projection_mtx_preset(&projection_right);
    }
}

// --------------- API functions ---------------

static void draw_triangles_internal(size_t vb_num_verts, size_t num_verts)
{
    // Force a flush every drawcall to work around several GPU race conditions.
    // The extra 3D drawcall doesn't need a flush.
    GPUCMD_AddWrite(GPUREG_FRAMEBUFFER_FLUSH, 1); 
    gfx_citro3d_update_context(&ctx);

    // Draw
    if (g3dsGfxState.stereo_3d_active)
    {
        if (recalculate_stereo_matrices || OPT_DISABLED(optimize.consecutive_stereo_p_mtx)) {
            recalculate_stereo_matrices = false;
            internal_citro3d_recalculate_stereo_matrices();

            if (stereo_3d_mode == STEREO_MODE_2D)
                C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, EMU64_ULOC_projection_mtx, &projection_left);
        }

        // left screen
        if (stereo_3d_mode != STEREO_MODE_2D)
            C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, EMU64_ULOC_projection_mtx, &projection_left);

        // We use SetFrameBuf because it doesn't overwrite viewport or scissor settings.
        C3D_SetFrameBuf(&gTarget->frameBuf);
        C3D_DrawArrays(GPU_TRIANGLES, vb_num_verts, num_verts);

        // right screen
        if (stereo_3d_mode != STEREO_MODE_2D)
            C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, EMU64_ULOC_projection_mtx, &projection_right);

        C3D_SetFrameBuf(&gTargetRight->frameBuf);
        // Fall through
    }

    C3D_DrawArrays(GPU_TRIANGLES, vb_num_verts, num_verts);
}

static void copy_verts_from_ptrs(const Vtx** verts, size_t num_verts, float* base, size_t stride)
{
    // It's faster to unconditionally write the full vertex and then advance by vertex stride.
    // For smaller vertex formats, this will overwrite unused attributes of the prior vertex,
    // but this is good because cached writes are much cheaper than conditionals inside the loop body.
    // GCC unroll doesn't seem to know that we're copying a multiple of 3 verts so we just manually unroll.
    for (size_t vtx = 0; vtx < num_verts; vtx += 3) {
        memcpy(ASSUME_ALIGNED(base, ALIGNOF(float)), ASSUME_ALIGNED(verts[vtx], ALIGNOF(Vtx)), sizeof(Vtx));
        base += stride;
        memcpy(ASSUME_ALIGNED(base, ALIGNOF(float)), ASSUME_ALIGNED(verts[vtx + 1], ALIGNOF(Vtx)), sizeof(Vtx));
        base += stride;
        memcpy(ASSUME_ALIGNED(base, ALIGNOF(float)), ASSUME_ALIGNED(verts[vtx + 2], ALIGNOF(Vtx)), sizeof(Vtx));
        base += stride;
    }
}

void gfx_rapi_draw_triangles_indirect(const Vtx** verts, size_t num_tris)
{
    internal_citro3d_select_shader();

    VertexBuffer* vb = ctx.shader_program->vertex_buffer;
    size_t num_verts = num_tris * 3;
    size_t vb_num_verts = vb->num_verts;
    size_t vb_stride = vb->vbo_info->stride;

    // Avoid corrupting memory
    if (UNLIKELY(vb_num_verts + num_verts > vb->max_verts)) {
        num_rejected_draw_calls++;
        return;
    }

    vb->num_verts = vb_num_verts + num_verts;

    copy_verts_from_ptrs(verts, num_verts, vb->ptr + (vb_num_verts * vb_stride), vb->vbo_info->stride); // WYATT_TODO write ASM functions and handle alignment properly
    draw_triangles_internal(vb_num_verts, num_verts);
}

VertexBuffer_t gfx_rapi_acquire_vbo(void)
{
    internal_citro3d_select_shader();
    const VertexBuffer* vb = ctx.shader_program->vertex_buffer;

    return (VertexBuffer_t) {
        .head = &vb->ptr[vb->num_verts * vb->vbo_info->stride],
        .tail = vb->tail,
        .stride = vb->vbo_info->stride,
    };
}

void gfx_rapi_draw_triangles_direct(size_t num_tris)
{
    VertexBuffer* vb = ctx.shader_program->vertex_buffer;
    size_t num_verts = num_tris * 3;
    size_t vb_num_verts = vb->num_verts;
    vb->num_verts = vb_num_verts + num_verts;
    
    draw_triangles_internal(vb_num_verts, num_verts);
}


// Copies full 32-byte cachelines
// num_words must not be 0! Will also break if num_words + 7 overflows.
// If num_words & 3 is not 0, an extra line will be copied
NAKED void memcpy32(void *restrict dst, const void *restrict src, size_t num_words)
{
    (void) dst; (void) src; (void) num_words;
    asm volatile (
        "    add r2, r2, #7             \n\t"
        "    lsrs r2, r2, #3            \n\t"
     // "    beq memcpy32_ret           \n\t" // Correctly handle 0
        "memcpy32_loop:                 \n\t"
        "    vldmia r1!, { s0-s7 }      \n\t" // s0-s15 are available
        "    subs r2, r2, #1            \n\t"
        "    pld [r1, #32]              \n\t"
        "    vstmia r0!, { s0-s7 }      \n\t"
        "    bne memcpy32_loop          \n\t"
        "memcpy32_ret:                  \n\t"
        "    bx lr                      \n\t"
    );
}

COLD void gfx_rapi_draw_triangles(float buf_vbo[], size_t buf_vbo_num_words, size_t buf_vbo_num_tris)
{
    internal_citro3d_select_shader(); // Must be done here because it may need to allocate a shader.

    VertexBuffer* vb = ctx.shader_program->vertex_buffer;
    float* const vb_ptr = vb->ptr;
    size_t vb_num_verts = vb->num_verts;
    uint8_t vb_stride = vb->vbo_info->stride;
    size_t num_verts = buf_vbo_num_tris * 3;
    float* vb_head = &vb_ptr[vb_num_verts * vb_stride];

    // Prevent buffer overruns. Biased down to ensure we can fit 8-word batches.
    if (UNLIKELY(vb_num_verts + num_verts > vb->max_verts)) {
        num_rejected_draw_calls++;
        return;
    }
    
    vb->num_verts = vb_num_verts + num_verts;

    // Copy verts into the GPU buffer
    memcpy32(vb_head, buf_vbo, buf_vbo_num_words);
    draw_triangles_internal(vb_num_verts, num_verts);
}

void gfx_rapi_select_texture(int tex_slot, uint32_t texture_id)
{
    TexHandle* tex = &texture_pool[texture_id];
    ctx.current_texture = ctx.gpu_textures[tex_slot] = tex;
    CTX_NOTIFY(CTX_TEXTURE(tex_slot) | CTX_CURRENT_TEXTURE);
    
    internal_citro3d_submit_texture_for_vram_upload(tex);
}

void gfx_rapi_set_sampler_parameters(int tex_slot, bool linear_filter, uint32_t clamp_mode_s, uint32_t clamp_mode_t)
{
    C3D_Tex* tex = &ctx.gpu_textures[tex_slot]->c3d_tex;
    C3D_TexSetFilter(tex, linear_filter ? GPU_LINEAR : GPU_NEAREST, linear_filter ? GPU_LINEAR : GPU_NEAREST);
    C3D_TexSetWrap(tex, citro3d_helpers_convert_texture_clamp_mode(clamp_mode_s), citro3d_helpers_convert_texture_clamp_mode(clamp_mode_t));
    CTX_NOTIFY(CTX_TEXTURE(tex_slot));
}

void gfx_rapi_set_depth_test(bool depth_test)
{
    ctx.depth_test = depth_test;
    CTX_NOTIFY(CTX_DEPTH_TEST);
}

void gfx_rapi_set_depth_mask(bool depth_update)
{
    ctx.depth_update = depth_update;
    CTX_NOTIFY(CTX_DEPTH_UPDATE);
}

void gfx_rapi_set_zmode_decal(bool zmode_decal)
{
    ctx.zmode_decal = zmode_decal;
    CTX_NOTIFY(CTX_ZMODE_DECAL);
}

void gfx_rapi_set_viewport(int x, int y, int width, int height)
{
    citro3d_helpers_convert_viewport_settings(&ctx.viewport_config, g3dsGfxState.display_mode, x, y, width, height);
    CTX_NOTIFY(CTX_VIEWPORT);
}

void gfx_rapi_set_scissor(int x, int y, int width, int height)
{
    citro3d_helpers_convert_scissor_settings(&ctx.scissor_config, g3dsGfxState.display_mode, x, y, width, height);
    CTX_NOTIFY(CTX_SCISSOR);
}

void gfx_rapi_set_use_alpha(bool use_alpha)
{
    ctx.use_alpha = use_alpha;
    CTX_NOTIFY(CTX_USE_ALPHA);
}

void gfx_rapi_set_fog(uint16_t from, uint16_t to)
{
    // FIXME: The near/far factors are personal preference
    // BOB:  6400, 59392 => 0.16, 116
    // JRB:  1280, 64512 => 0.80, 126
    switch (fog_cache_load(&fog_cache, from, to)) {
        default:
            break;
        case FOGCACHE_MISS:
            FogLut_Exp(fog_cache_current(&fog_cache), 0.05f, 1.5f, 1024 / (float)from, ((float)to) / 512);
            // Fall-through
        case FOGCACHE_HIT:
            C3D_FogLutBind(fog_cache_current(&fog_cache));
            break;
    }
}

void gfx_rapi_set_2d_mode(int mode_2d)
{
    stereo_3d_mode = citro3d_helpers_convert_2d_mode(mode_2d);
    recalculate_stereo_matrices = true;
}

void gfx_rapi_set_iod(float z, float w)
{
    citro3d_helpers_convert_iod_settings(&iod_config, z, w);
    recalculate_stereo_matrices = true;
}

void gfx_rapi_set_backface_culling_mode(uint32_t culling_mode)
{
    ctx.culling_mode = citro3d_helpers_convert_cull_mode(culling_mode);
    CTX_NOTIFY(CTX_CULL_MODE);
}

void gfx_rapi_enable_lighting(bool enable)
{
    ctx.vertex_load_flags.enable_lighting = enable;
    CTX_NOTIFY(CTX_VERTEX_LOAD_ENABLE_LIGHTING);
}

void gfx_rapi_set_num_lights(int num_lights)
{
    ctx.vertex_load_flags.num_lights = num_lights;
    CTX_NOTIFY(CTX_VERTEX_LOAD_NUM_LIGHTS);
}

void gfx_rapi_configure_light(int light_id, Light_t* light)
{
    union RGBA32 color = {
        .u32 = *(uint32_t*) &light->col // Alpha is ignored, so we can put garbage there.
    };

    ASSUME(light_id < MAX_LIGHTS && light_id >= 0);

    C3DW_FVUnifSetRGB(GPU_VERTEX_SHADER, EMU64_ULOC_light_colors(light_id), color);

    // We don't need to scale the direction to [-1, 1] because it will be normalized in the shader
    if (light_id != 0)
        C3D_FVUnifSet(GPU_VERTEX_SHADER, EMU64_ULOC_light_directions(light_id - 1), light->dir[0], light->dir[1], light->dir[2], 0.f);
}

void gfx_rapi_enable_texgen(bool enable)
{
    ctx.vertex_load_flags.enable_texgen = enable;
    CTX_NOTIFY(CTX_VERTEX_LOAD_TEXGEN);
}

void gfx_rapi_set_texture_scaling_factor(uint32_t s, uint32_t t)
{
    ctx.vertex_load_flags.texture_scale_s = s;
    ctx.vertex_load_flags.texture_scale_t = t;
    CTX_NOTIFY(CTX_VERTEX_LOAD_TEXTURE_SCALE);
}

void gfx_rapi_set_uv_offset(float offset)
{
    ctx.uv_offset = offset;
    CTX_NOTIFY(CTX_UV_OFFSET);
}

void gfx_rapi_set_texture_settings(int16_t upper_left_s, int16_t upper_left_t, int16_t width, int16_t height)
{
    C3D_FVUnifSet(GPU_VERTEX_SHADER, EMU64_ULOC_tex_settings_2, upper_left_s, upper_left_t, width, height);
}

// Initializes a CC and places it in the next available slot. If there are no slots remaining, resets the CC pool.
static COLD NO_INLINE ColorCombiner* internal_citro3d_create_color_combiner(ColorCombinerId cc_id)
{
    if (UNLIKELY(num_color_combiners >= MAX_COLOR_COMBINERS))
        num_color_combiners = 0;

    ColorCombiner* cc = &color_combiner_pool[num_color_combiners++];
    
    citro3d_helpers_init_cc(cc, cc_id);
    return cc;
}

ColorCombiner* gfx_rapi_lookup_or_create_color_combiner(ColorCombinerId cc_id)
{
    // Find existing CC
    ASSUME(num_color_combiners > 0); // Always create one during init
    for (size_t i = 0; i < num_color_combiners; i++) {
        if (color_combiner_pool[i].cc_id == cc_id)
            return color_combiner_pool + i;
    }

    return internal_citro3d_create_color_combiner(cc_id);
}

void gfx_rapi_color_combiner_get_info(ColorCombiner* cc, uint8_t *num_inputs, bool used_textures[2])
{
    *num_inputs = cc->cc_features.num_inputs;
    used_textures[0] = cc->cc_features.used_textures_0;
    used_textures[1] = cc->cc_features.used_textures_1;
}

void gfx_rapi_select_color_combiner(ColorCombiner* new)
{
    ColorCombiner* old = ctx.color_combiner;

    // Different CC: load the mappings
    if (new != old || OPT_DISABLED(optimize.consecutive_color_combiner))
    { 
        internal_citro3d_select_color_combiner(new);
    }
}

void gfx_rapi_set_fog_color(uint32_t color)
{
    ctx.fog_color.u32 = color;
    CTX_NOTIFY(CTX_FOG_COLOR);
}

void gfx_rapi_set_cc_prim_color(uint32_t color)
{
    ctx.prim_color.u32 = color;
    CTX_NOTIFY(CTX_PRIM_COLOR);
}

void gfx_rapi_set_cc_env_color(uint32_t color)
{
    ctx.env_color.u32 = color; 
    CTX_NOTIFY(CTX_ENV_COLOR);
}

// --------------- Matrices ---------------

void gfx_rapi_select_matrix_set(uint32_t matrix_set_id)
{
    game_matrix_set = &rsp_matrix_sets[matrix_set_id];
}

void gfx_rapi_set_model_view_matrix(float mtx[4][4])
{
    citro3d_helpers_convert_and_transpose_mtx(&game_matrix_set->model_view, &game_matrix_set->transposed_model_view, mtx);
}

void gfx_rapi_set_projection_matrix(float mtx[4][4])
{
    citro3d_helpers_convert_mtx(&game_matrix_set->game_projection, mtx);
}

// The preprocessor check prevents corruption if uniforms are wrong
void gfx_rapi_apply_model_view_matrix(void)
{
#if (EMU64_ULOC_model_view_mtx + 4 == EMU64_ULOC_transposed_model_view_mtx)
    memcpy32(C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, EMU64_ULOC_model_view_mtx, 8), &game_matrix_set->model_view, 2 * sizeof(C3D_Mtx) / sizeof(float));
#else
    memcpy32(C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, EMU64_ULOC_model_view_mtx, 4), &game_matrix_set->model_view, sizeof(C3D_Mtx) / sizeof(float));
    memcpy32(C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, EMU64_ULOC_transposed_model_view_mtx, 4), &game_matrix_set->transposed_model_view, sizeof(C3D_Mtx) / sizeof(float));
    #warning EMU64 modelview and transposed modelview matrices are not contiguous! This will reduce performance.
#endif
}

void gfx_rapi_apply_projection_matrix(void)
{
    memcpy32(C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, EMU64_ULOC_game_projection_mtx, 4), &game_matrix_set->game_projection, sizeof(C3D_Mtx) / sizeof(float));
}

// --------------- Uncommonly-used Functions ---------------

// WYATT_TODO gfx_pc's hash function is imperfect and allocates duplicate
// textures over time. This will eventually cause this to fail.
COLD uint32_t gfx_rapi_new_texture(void)
{
    if (api_texture_index == MAX_TEXTURES)
    {
        printf("Out of textures!\n");
        return 0;
    }
    return api_texture_index++;
}

#include "inc/gfx_citro3d_texture_upload.inc.c"

COLD static void internal_citro3d_init_rendering_state()
{
    num_rejected_draw_calls = 0;
    num_vertex_buffers = 0;
    num_color_combiners = 0;
    api_texture_index = 0;

    iod_config     = (struct IodConfig) { .z = 8.0f, .w = 16.0f };
    stereo_3d_mode = STEREO_MODE_2D;
    slider_level   = n3ds_hid_3d_slider();
    recalculate_stereo_matrices = true;

    fog_cache_init(&fog_cache);

    // Default all matrix sets to identity
    for (size_t i = 0; i < NUM_MATRIX_SETS; i++) {
        Mtx_Identity(&rsp_matrix_sets[i].game_projection);
        Mtx_Identity(&rsp_matrix_sets[i].model_view);
    }

    Mtx_Identity(&projection_2d);
    citro3d_helpers_apply_projection_mtx_preset(&projection_2d);
    game_matrix_set = &rsp_matrix_sets[DEFAULT_MATRIX_SET];

    // Needs to be one with a 1:1 scale to match the initializers below.
    old_display_mode = N3DS_DISPLAY_2D_400_240;

    optimize = (OptimizationFlags) {
        .consecutive_fog               = true,
        .consecutive_stereo_p_mtx      = true,
        .alpha_test                    = true,
        .gpu_textures                  = true,
        .viewport_and_scissor          = true,
        .texture_settings_1            = true,
        .texture_settings_2            = true,
        .change_shader_on_cc_change    = true,
        .consecutive_vertex_load_flags = true,
        .consecutive_color_combiner    = true,
        .consecutive_shader            = true,
        .consecutive_cc_mappings       = true,
    };

    ctx = (RenderContext) {
        // These are used directly for GPU initialization, so we set them to real values.
        .flags             = CTX_ALL,
        .viewport_config   = (ScreenDimensions) {.x = 0, .y = 0, .width = 400, .height = 240},
        .scissor_config    = (ScreenDimensions) {.x1 = 0, .y1 = 0, .x2 = 400, .y2 = 240},
        .vertex_load_flags = (struct VertexLoadConfig) {.enable_lighting = false, .enable_texgen = false, .num_lights = 0, .texture_scale_s = 1, .texture_scale_t = 1},
        .fog_color         = (union RGBA32) {.u32 = 0xFFFFFFFF},
        .zmode_decal       = false,
        .use_alpha         = false,
        .alpha_test        = true,
        .depth_test        = false,
        .depth_update      = true,
        .fog_enabled       = false,
        .culling_mode      = GPU_CULL_NONE,
        .uv_offset         = 0.0f,
        .env_color         = (union RGBA32) { .u32 = 0 },
        .prim_color        = (union RGBA32) { .u32 = 0 },
        .two_color_texenv  = citro3d_helpers_configure_two_color_tex_env(),

        // These are not used directly for GPU initialization, so we set them to dummy values.
        .color_combiner    = NULL,
        .shader_program    = NULL,
        .uniforms          = {},
        .gpu_textures      = {NULL, NULL},
        .current_texture   = NULL,
    };
}

COLD static void internal_citro3d_load_default_texture()
{
    // Upload a default texture
    uint32_t tex_id = gfx_rapi_new_texture();
    uint8_t data[8 * 8] = {0};

    gfx_rapi_select_texture(0, tex_id);
    gfx_rapi_select_texture(1, tex_id);

    gfx_rapi_upload_texture_i8(data, 8, 8); // We use i8 because PICA200 seemingly hates L4 textures in VRAM
}

COLD void gfx_citro3d_emulator_init(void)
{
    internal_citro3d_init_rendering_state();
    internal_citro3d_init_texture_pools();

    for (size_t i = 0; i < ARRAY_COUNT(shader_program_pool); i++)
        internal_citro3d_create_new_shader((i << 1) | EMU64_VBO_POSITION);

    ctx.color_combiner = &(ColorCombiner) {.cc_features.num_inputs = ~0};
    internal_citro3d_select_color_combiner(internal_citro3d_create_color_combiner(DEFAULT_CC_ID));
    num_color_combiners = MAX_COLOR_COMBINERS; // Setting to max will deallocate the default CC once we start
    internal_citro3d_select_shader(); // Must be done here because it may need to allocate a shader.
    internal_citro3d_load_default_texture();

    // Initialize constant uniforms
    C3DW_FVUnifSetArray(GPU_VERTEX_SHADER, EMU64_CONST_ULOC_texture_const_1, (float*) &emu64_const_uniform_defaults.texture_const_1);
    C3DW_FVUnifSetArray(GPU_VERTEX_SHADER, EMU64_CONST_ULOC_texture_const_2, (float*) &emu64_const_uniform_defaults.texture_const_2);
    C3DW_FVUnifSetArray(GPU_VERTEX_SHADER, EMU64_CONST_ULOC_cc_constants,    (float*) &emu64_const_uniform_defaults.cc_constants);
    C3DW_FVUnifSetArray(GPU_VERTEX_SHADER, EMU64_CONST_ULOC_emu64_const_1,   (float*) &emu64_const_uniform_defaults.emu64_const_1);
    C3DW_FVUnifSetArray(GPU_VERTEX_SHADER, EMU64_CONST_ULOC_emu64_const_2,   (float*) &emu64_const_uniform_defaults.emu64_const_2);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, EMU64_ULOC_rsp_colors(EMU64_CC_0), 0, 0, 0, 0);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, EMU64_ULOC_rsp_colors(EMU64_CC_1), 1, 1, 1, 1);

    gfx_citro3d_force_update_context(&ctx);
    gfx_citro3d_save_context_uniforms(&ctx, GPU_VERTEX_SHADER);
}

COLD void gfx_citro3d_emulator_exit(void)
{
    for (size_t i = 0; i < ARRAY_COUNT(shader_program_pool); i++)
        citro3d_helpers_free_shader(&shader_program_pool[i]);
}

COLD void gfx_citro3d_emulator_start_frame(void)
{
    num_rejected_draw_calls = 0;

    for (size_t i = 0; i < num_vertex_buffers; i++) {
        VertexBuffer* vb = &vertex_buffers[i];
        vb->num_verts = 0;

        float* tmp = vb->ptr;
        vb->ptr = vb->ptr2;
        vb->ptr2 = tmp;
        vb->tail = &vb->ptr[vb->max_verts * vb->vbo_info->stride];

        __3ds_u32 tmp2 = vb->buf_info.buffers[0].offset;
        vb->buf_info.buffers[0].offset = vb->buf_info_offset2;
        vb->buf_info_offset2 = tmp2;
    }

    internal_citro3d_update_3d_slider();

    citro3d_helpers_rescale_screen_dimensions(&ctx.viewport_config, old_display_mode, g3dsGfxState.display_mode);
    citro3d_helpers_rescale_screen_dimensions(&ctx.scissor_config, old_display_mode, g3dsGfxState.display_mode);
    old_display_mode = g3dsGfxState.display_mode;
    
    // Restore context
    gfx_citro3d_upload_context_uniforms(&ctx, GPU_VERTEX_SHADER);
    gfx_citro3d_force_update_context(&ctx);

    // This is required to set the render targets' "used" flags.
    if (!g3dsGfxState.stereo_3d_active)
    {
        C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, EMU64_ULOC_projection_mtx, &projection_2d);
        C3D_FrameDrawOn(gTarget);
    }
    else
    {
        C3D_FrameDrawOn(gTargetRight);
        C3D_FrameDrawOn(gTarget);
    }
}

COLD void gfx_citro3d_emulator_end_frame(void)
{
    if (num_rejected_draw_calls)
        printf("Drawcalls rejected from full VBO: %u\n", num_rejected_draw_calls);

    if (g3dsConfig.vram_textures)
        internal_citro3d_upload_textures_to_vram();

    gfx_citro3d_save_context_uniforms(&ctx, GPU_VERTEX_SHADER);
    gfx_citro3d_alt_reset_api_state();
}

// Reads the 3D slider and sets a flag if it has changed.
COLD static void internal_citro3d_update_3d_slider()
{
    float new_slider_level = n3ds_hid_3d_slider();

    if (slider_level != new_slider_level) {
        slider_level  = new_slider_level;
        recalculate_stereo_matrices = true;
    }
}

// Allocates and configures a new vertex buffer
COLD static VertexBuffer* internal_citro3d_setup_vertex_buffer(const struct n3ds_shader_vbo_info* vbo_info, C3D_AttrInfo attr_info)
{
    if (num_vertex_buffers == EMU64_NUM_VERTEX_FORMATS) {
        printf("Error: too many vertex buffers! (%d)\n", num_vertex_buffers + 1);
        return NULL;
    }

    float* p1 = linearAlloc(VERTEX_BUFFER_NUM_BYTES);
    float* p2 = linearAlloc(VERTEX_BUFFER_NUM_BYTES);

    if (p1 == NULL || p2 == NULL) {
        printf("Error: failed to allocate vertex buffer\n");
        linearFree(p1);
        linearFree(p2);
        return NULL;
    }

    VertexBuffer* vb = &vertex_buffers[num_vertex_buffers++];
    vb->ptr = p1;
    vb->ptr2 = p2;
    vb->vbo_info = vbo_info;
    vb->attr_info = attr_info; // Struct copy
    vb->num_verts = 0;
    vb->max_verts = (VERTEX_BUFFER_NUM_VERTS / vb->vbo_info->stride) / 3 * 3;
    vb->tail = &vb->ptr[vb->max_verts * vb->vbo_info->stride];
    
    BufInfo_Init(&vb->buf_info);
    BufInfo_Add(&vb->buf_info, vb->ptr2, vbo_info->stride * EMU64_STRIDE_UNIT_SIZE, attr_info.attrCount, attr_info.permutation);
    vb->buf_info_offset2 = vb->buf_info.buffers[0].offset;

    BufInfo_Init(&vb->buf_info);
    BufInfo_Add(&vb->buf_info, vb->ptr, vbo_info->stride * EMU64_STRIDE_UNIT_SIZE, attr_info.attrCount, attr_info.permutation);

    return vb;
}

// Searches for a vertex buffer, or allocates a new one if one was not found.
COLD static VertexBuffer* internal_citro3d_lookup_or_create_vertex_buffer(const struct n3ds_shader_vbo_info* vbo_info, C3D_AttrInfo attr_info)
{
    // Avoid duplicates
    for (size_t i = 0; i < num_vertex_buffers; i++)
    {
        VertexBuffer* vb = &vertex_buffers[i];
        if (memcmp(&attr_info, &vb->attr_info, sizeof(attr_info)) == 0)
            return vb;
    }

    // not found, create new
    return internal_citro3d_setup_vertex_buffer(vbo_info, attr_info);
}

// Allocates and configures a new shader program
COLD static ShaderProgram* internal_citro3d_create_new_shader(Emu64ShaderFeatures shader_features)
{
    ShaderProgram* prg = &shader_program_pool[shader_features >> 1]; // Position is assumed to be present

    const struct n3ds_shader_info* shader_info = emu64_get_shader_info(shader_features);

    C3D_AttrInfo attr_info = citro3d_helpers_init_attr_info(&shader_info->vbo_info.attributes);
    prg->vertex_buffer = internal_citro3d_lookup_or_create_vertex_buffer(&shader_info->vbo_info, attr_info);
    
    shaderProgramInit(&prg->pica_shader_program);
    shaderProgramSetVsh(&prg->pica_shader_program, &shader_info->binary->dvlb->DVLE[shader_info->dvle_index]);
    shaderProgramSetGsh(&prg->pica_shader_program, NULL, 0);

    return prg;
}

#endif
