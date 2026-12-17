/* SASR GPU renderer, GLES2 feature level (see gl_renderer.h).
 *
 * 3D: the SasrGxFrame polygon list is drawn into an offscreen target of 256*scale x 192*scale.
 *   Vertices arrive already clipped in clip space; the DS viewport is folded into the clip-space
 *   position so one GL viewport covers the whole target. Draw order follows the hardware: opaque
 *   polygons in submission order, then translucent ones (y-sorted unless the game asked for manual
 *   order). Consecutive polygons with equal state are merged into one draw call.
 * Textures: decoded once per change into a cache keyed by TEXIMAGE_PARAM/PLTT_BASE and validated
 *   with VRAM page write generations (no per-frame hashing).
 * 2D: the scanline engines produce RGBA8 frames; engine A with 3D on BG0 comes "split" into front
 *   and back layers that are composited around the hi-res 3D here.
 * Not yet: fog, edge marking, shadow polygons, wireframe, polygon-ID translucency rules, w-buffer
 *   depth precision (ordering is the same as z/w for the game's projections). */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "sasr/gx.h"
#include "sasr/video.h"
#include "sasr_gl.h"
#include "gl_renderer.h"

#define SASR_GL_DEF(ret, name, args) PFN_##name p_##name;
SASR_GL_FUNCS(SASR_GL_DEF)
#undef SASR_GL_DEF

int sasr_gl_load(SasrGlGetProc getproc, const char **missing)
{
#define SASR_GL_LOAD(ret, name, args) \
    p_##name = (PFN_##name)getproc(#name); \
    if (!p_##name) { if (missing) *missing = #name; return 0; }
    SASR_GL_FUNCS(SASR_GL_LOAD)
#undef SASR_GL_LOAD
    return 1;
}

/* ------------------------------------------------------------------ shaders */
static const char *k_pre_desktop = "#version 120\n#define lowp\n#define mediump\n#define highp\n#define HP\n";
static const char *k_pre_es_vs = "#version 100\n#define HP highp\n";
static const char *k_pre_es_fs =
    "#version 100\nprecision mediump float;\n"
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n#define HP highp\n#else\n#define HP mediump\n#endif\n";

static const char *k_vs_3d =
    "attribute vec4 a_pos; attribute vec4 a_col; attribute vec2 a_uv;\n"
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "void main() { gl_Position = a_pos; v_col = a_col; v_uv = a_uv; }\n";
/* u_cfg: x textured, y mode (0 modulate, 1 decal, 2 toon, 3 highlight), z alpha-test threshold. */
static const char *k_fs_3d =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform sampler2D u_toon; uniform vec4 u_cfg;\n"
    "void main() {\n"
    "  vec4 v = v_col; vec3 hi = vec3(0.0);\n"
    "  if (u_cfg.y > 1.5) {\n"
    "    vec3 tc = texture2D(u_toon, vec2(v.r * 0.96875 + 0.015625, 0.5)).rgb;\n"
    "    if (u_cfg.y < 2.5) v.rgb = tc; else hi = tc;\n"
    "  }\n"
    "  vec4 c = v;\n"
    "  if (u_cfg.x > 0.5) {\n"
    "    vec4 t = texture2D(u_tex, v_uv);\n"
    "    if (u_cfg.y > 0.5 && u_cfg.y < 1.5) c = vec4(mix(v.rgb, t.rgb, t.a), v.a); else c = t * v;\n"
    "  }\n"
    "  c.rgb = min(c.rgb + hi, vec3(1.0));\n"
    "  if (c.a < u_cfg.z) discard;\n"
    "  gl_FragColor = c;\n"
    "}\n";

static const char *k_vs_2d =
    "attribute vec2 a_pos; attribute vec2 a_uv; varying HP vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
/* u_cfg: x split (front/back/3D) vs plain frame, y master brightness mode (1 up, 2 down), z factor,
 * w: 1 = sample u_front with GL bottom-up rows (present texture). */
static const char *k_fs_2d =
    "varying HP vec2 v_uv;\n"
    "uniform sampler2D u_front; uniform sampler2D u_back; uniform sampler2D u_3d; uniform vec4 u_cfg;\n"
    "void main() {\n"
    "  vec4 f = texture2D(u_front, v_uv);\n"
    "  vec3 c = f.rgb;\n"
    "  if (u_cfg.x > 0.5) {\n"
    "    vec3 b = texture2D(u_back, v_uv).rgb;\n"
    "    vec4 t = texture2D(u_3d, vec2(v_uv.x, 1.0 - v_uv.y));\n"
    "    c = mix(mix(b, t.rgb, t.a), f.rgb, f.a);\n"
    "  }\n"
    "  if (u_cfg.y > 0.5 && u_cfg.y < 1.5) c = mix(c, vec3(1.0), u_cfg.z);\n"
    "  else if (u_cfg.y > 1.5) c = mix(c, vec3(0.0), u_cfg.z);\n"
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";

static SasrGlConfig s_cfg;

static GLuint compile(GLenum type, const char *src)
{
    const char *pre = s_cfg.gles ? (type == GL_VERTEX_SHADER ? k_pre_es_vs : k_pre_es_fs) : k_pre_desktop;
    const char *parts[2] = { pre, src };
    GLuint sh = p_glCreateShader(type);
    p_glShaderSource(sh, 2, parts, NULL);
    p_glCompileShader(sh);
    GLint ok = 0;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetShaderInfoLog(sh, sizeof log, NULL, log);
        SLOG_E("GL shader compile failed: %s", log);
    }
    return sh;
}

static GLuint link(const char *vs, const char *fs, const char *const *attribs, int nattr)
{
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
    p_glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    for (int i = 0; i < nattr; i++) p_glBindAttribLocation(p, (GLuint)i, attribs[i]);
    p_glLinkProgram(p);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetProgramInfoLog(p, sizeof log, NULL, log);
        SLOG_E("GL program link failed: %s", log);
    }
    return p;
}

/* ------------------------------------------------------------------ state */
static GLuint s_prog3d, s_prog2d;
static GLint u3_tex, u3_toon, u3_cfg, u2_front, u2_back, u2_3d, u2_cfg;
static GLuint s_vbo, s_quad_vbo;
static GLuint s_fbo3d, s_tex3d, s_depth3d;
static GLuint s_tex_toon, s_tex_frame[2], s_tex_front, s_tex_back;
static GLuint s_fbo_present, s_tex_present;
static int s_present_w, s_present_h;
static int s_w3d, s_h3d;
static u32 s_frame_counter, s_last_frame_no = ~0u;
static const SasrGxFrame *s_last_frame;
static int s_rect[2][4];

static GLuint new_texture(int w, int h, GLint filter, const void *data)
{
    GLuint t;
    p_glGenTextures(1, &t);
    p_glBindTexture(GL_TEXTURE_2D, t);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    return t;
}

/* ------------------------------------------------------------------ texture cache */
#define TEXCACHE_SIZE 4096
typedef struct {
    u32 k1, k2, gen, checked, wrap;
    GLuint id;
    u16 w, h;
    u8 used;
} TexEnt;
static TexEnt s_tc[TEXCACHE_SIZE];
static int s_tc_count;
static u32 s_decode[1024 * 1024];

static void tc_flush(void)
{
    for (int i = 0; i < TEXCACHE_SIZE; i++)
        if (s_tc[i].used) p_glDeleteTextures(1, &s_tc[i].id);
    memset(s_tc, 0, sizeof s_tc);
    s_tc_count = 0;
}

static u32 tex_gen(u32 tex, u32 pltt)
{
    u32 to, tl, po, pl;
    sasr_tex_ranges(tex, pltt, &to, &tl, &po, &pl);
    u32 g = sasr_vram_tex_gen(to, tl);
    if (((tex >> 26) & 7u) == 5u) {     /* 4x4: index data in slot 1 */
        u32 s1 = 0x20000u + ((to & 0x1FFFFu) >> 1) + (to >= 0x40000u ? 0x10000u : 0u);
        g = g * 31u + sasr_vram_tex_gen(s1, tl / 2u);
    }
    return g * 131u + (pl ? sasr_vram_texpal_gen(po, pl) : 0u) + 1u;
}

static TexEnt *tc_get(u32 tex, u32 pltt)
{
    u32 fmt = (tex >> 26) & 7u;
    u32 k1 = tex & 0x3FF0FFFFu, k2 = fmt == 7 ? 0u : pltt;
    u32 h = (k1 * 2654435761u) ^ (k2 * 40503u);
    TexEnt *e = NULL;
    for (u32 i = 0; i < TEXCACHE_SIZE; i++) {
        TexEnt *c = &s_tc[(h + i) & (TEXCACHE_SIZE - 1)];
        if (!c->used) { e = c; break; }
        if (c->k1 == k1 && c->k2 == k2) { e = c; break; }
    }
    if (!e || (!e->used && s_tc_count >= TEXCACHE_SIZE * 3 / 4)) { tc_flush(); return tc_get(tex, pltt); }
    int fresh = !e->used;
    if (fresh) {
        e->used = 1; e->k1 = k1; e->k2 = k2;
        e->w = (u16)(8u << ((tex >> 20) & 7u)); e->h = (u16)(8u << ((tex >> 23) & 7u));
        e->id = new_texture(e->w, e->h, GL_NEAREST, NULL);
        e->wrap = 0;
        s_tc_count++;
    }
    if (fresh || e->checked != s_frame_counter) {
        e->checked = s_frame_counter;
        u32 g = tex_gen(tex, pltt);
        if (fresh || g != e->gen) {
            e->gen = g;
            sasr_tex_decode_rgba(k1, pltt, s_decode);
            p_glBindTexture(GL_TEXTURE_2D, e->id);
            p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, e->w, e->h, GL_RGBA, GL_UNSIGNED_BYTE, s_decode);
        }
    }
    return e;
}

/* ------------------------------------------------------------------ 3D */
typedef struct { float x, y, z, w; u8 r, g, b, a; float s, t; } GlVtx;
typedef struct { u32 first, count; TexEnt *tex; u32 wrap, mode, trans, zwrite, zequal; } Batch;

#define MAX_GL_VTX (SASR_GX_MAX_POLYS * (SASR_GX_MAX_CLIPPED_VERTS - 2) * 3)
static GlVtx s_vtx[MAX_GL_VTX];
static Batch s_batch[SASR_GX_MAX_POLYS];
static u16 s_order[SASR_GX_MAX_POLYS];
static const SasrGxFrame *s_sort_frame;

static int cmp_translucent(const void *a, const void *b)
{
    const SasrGxPoly *pa = &s_sort_frame->poly[*(const u16 *)a], *pb = &s_sort_frame->poly[*(const u16 *)b];
    if (pa->ybot != pb->ybot) return pa->ybot < pb->ybot ? -1 : 1;
    if (pa->ytop != pb->ytop) return pa->ytop < pb->ytop ? -1 : 1;
    return *(const u16 *)a < *(const u16 *)b ? -1 : 1;
}

static void upload_toon(void)
{
    u32 px[32];
    for (int i = 0; i < 32; i++) {
        u32 c = IO16(0x380 + i * 2), r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
        px[i] = ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | 0xFF000000u;
    }
    p_glBindTexture(GL_TEXTURE_2D, s_tex_toon);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

static void render_3d(const SasrGxFrame *F)
{
    u32 disp3d = IO16(0x060);
    int textures_on = disp3d & 1u;
    /* Draw order. */
    int nord = 0, nt = 0;
    for (u32 i = 0; i < F->npoly; i++) if (!(F->poly[i].flags & GXP_TRANSLUCENT)) s_order[nord++] = (u16)i;
    int tstart = nord;
    for (u32 i = 0; i < F->npoly; i++) if (F->poly[i].flags & GXP_TRANSLUCENT) { s_order[nord++] = (u16)i; nt++; }
    if (!(F->swap_param & 1u) && nt > 1) { s_sort_frame = F; qsort(s_order + tstart, (size_t)nt, sizeof s_order[0], cmp_translucent); }

    /* Vertices and batches. */
    u32 nv = 0;
    int nb = 0;
    for (int k = 0; k < nord; k++) {
        const SasrGxPoly *P = &F->poly[s_order[k]];
        u32 attr = P->attr, mode = (attr >> 4) & 3u, alpha = (attr >> 16) & 31u;
        if (mode == 3 || alpha == 0) continue;            /* shadow volumes, wireframe: not yet */
        u32 fmt = (P->tex >> 26) & 7u;
        TexEnt *te = (textures_on && fmt) ? tc_get(P->tex, P->pltt) : NULL;
        u32 trans = (P->flags & GXP_TRANSLUCENT) ? 1u : 0u;
        Batch cur = { nv, 0, te, (P->tex >> 16) & 15u, mode, trans, trans ? (attr >> 11) & 1u : 1u, (attr >> 14) & 1u };
        float vw = (float)(P->vp[2] - P->vp[0] + 1), vh = (float)(P->vp[3] - P->vp[1] + 1);
        float sx = vw / 256.0f, ox = (2.0f * P->vp[0] + vw) / 256.0f - 1.0f;
        float sy = vh / 192.0f, oy = (2.0f * P->vp[1] + vh) / 192.0f - 1.0f;
        float su = te ? 1.0f / (16.0f * te->w) : 0.0f, tv = te ? 1.0f / (16.0f * te->h) : 0.0f;
        GlVtx pv[SASR_GX_MAX_CLIPPED_VERTS];
        for (int i = 0; i < P->count; i++) {
            const SasrGxVertex *g = &F->vtx[P->first + (u32)i];
            float x = (float)g->x / 4096.0f, y = (float)g->y / 4096.0f, z = (float)g->z / 4096.0f, w = (float)g->w / 4096.0f;
            GlVtx *o = &pv[i];
            o->x = x * sx + w * ox; o->y = y * sy + w * oy; o->z = z; o->w = w;
            o->r = (u8)(g->r * 255u / 31u); o->g = (u8)(g->g * 255u / 31u); o->b = (u8)(g->b * 255u / 31u);
            o->a = (u8)(alpha * 255u / 31u);
            o->s = (float)g->s * su; o->t = (float)g->t * tv;
        }
        if (nv + (u32)(P->count - 2) * 3u > MAX_GL_VTX) break;
        for (int i = 1; i + 1 < P->count; i++) { s_vtx[nv++] = pv[0]; s_vtx[nv++] = pv[i]; s_vtx[nv++] = pv[i + 1]; }
        cur.count = nv - cur.first;
        Batch *last = nb ? &s_batch[nb - 1] : NULL;
        if (last && last->tex == cur.tex && last->wrap == cur.wrap && last->mode == cur.mode && last->trans == cur.trans &&
            last->zwrite == cur.zwrite && last->zequal == cur.zequal && last->first + last->count == cur.first)
            last->count += cur.count;
        else
            s_batch[nb++] = cur;
    }

    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo3d);
    p_glViewport(0, 0, s_w3d, s_h3d);
    u32 cc = IO32(0x350);
    p_glClearColor((float)(cc & 31u) / 31.0f, (float)((cc >> 5) & 31u) / 31.0f, (float)((cc >> 10) & 31u) / 31.0f,
                   (float)((cc >> 16) & 31u) / 31.0f);
    p_glDepthMask(GL_TRUE);
    p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (!nb) return;

    upload_toon();
    p_glUseProgram(s_prog3d);
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * sizeof(GlVtx)), s_vtx, GL_STREAM_DRAW);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, x));
    p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GlVtx), (const void *)offsetof(GlVtx, r));
    p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlVtx), (const void *)offsetof(GlVtx, s));
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, s_tex_toon);
    p_glActiveTexture(GL_TEXTURE0);
    p_glUniform1i(u3_tex, 0);
    p_glUniform1i(u3_toon, 1);
    p_glEnable(GL_DEPTH_TEST);
    float aref = (disp3d & 4u) ? ((float)(IO16(0x340) & 31u) + 0.5f) / 31.0f : 0.5f / 31.0f;
    int blending = (disp3d & 8u) != 0;
    for (int b = 0; b < nb; b++) {
        const Batch *B = &s_batch[b];
        if (B->tex) {
            p_glBindTexture(GL_TEXTURE_2D, B->tex->id);
            if (B->tex->wrap != (B->wrap | 0x100u)) {
                B->tex->wrap = B->wrap | 0x100u;
                p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (B->wrap & 1u) ? ((B->wrap & 4u) ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
                p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (B->wrap & 2u) ? ((B->wrap & 8u) ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
            }
        }
        u32 mode = B->mode == 2 ? ((disp3d & 2u) ? 3u : 2u) : B->mode;
        p_glUniform4f(u3_cfg, B->tex ? 1.0f : 0.0f, (float)mode, aref, 0.0f);
        if (B->trans && blending) p_glEnable(GL_BLEND); else p_glDisable(GL_BLEND);
        p_glDepthMask(B->zwrite ? GL_TRUE : GL_FALSE);
        p_glDepthFunc(B->zequal ? GL_LEQUAL : GL_LESS);
        p_glDrawArrays(GL_TRIANGLES, (GLint)B->first, (GLsizei)B->count);
    }
    p_glDisable(GL_BLEND);
    p_glDisable(GL_DEPTH_TEST);
    p_glDepthMask(GL_TRUE);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1); p_glDisableVertexAttribArray(2);
}

/* ------------------------------------------------------------------ 2D + present */
static void draw_quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
    /* NDC rectangle with texture coordinates; triangle strip order TL, BL, TR, BR. */
    float q[16] = { x0, y1, u0, v0, x0, y0, u0, v1, x1, y1, u1, v0, x1, y0, u1, v1 };
    p_glBindBuffer(GL_ARRAY_BUFFER, s_quad_vbo);
    p_glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (const void *)8);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1);
}

static void upload_2d(GLuint tex, const u32 *px)
{
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SASR_SCREEN_W, SASR_SCREEN_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

/* Window-pixel rectangle (top-left origin) -> NDC of the w x h target. */
static void rect_ndc(const int r[4], int w, int h, float *x0, float *y0, float *x1, float *y1)
{
    *x0 = (float)r[0] / (float)w * 2.0f - 1.0f;
    *x1 = (float)(r[0] + r[2]) / (float)w * 2.0f - 1.0f;
    *y1 = 1.0f - (float)r[1] / (float)h * 2.0f;
    *y0 = 1.0f - (float)(r[1] + r[3]) / (float)h * 2.0f;
}

static void layout(int W, int H)
{
    /* Preview layout: the top screen as large as fits on the left, the bottom screen in a column
     * of a quarter of the width on the right. (The 16:9 single-screen layout comes later.) */
    int bw = W / 4, avail = W - bw;
    int tw = avail, th = tw * 3 / 4;
    if (th > H) { th = H; tw = th * 4 / 3; }
    s_rect[0][0] = (avail - tw) / 2; s_rect[0][1] = (H - th) / 2; s_rect[0][2] = tw; s_rect[0][3] = th;
    s_rect[1][0] = avail; s_rect[1][1] = s_rect[0][1]; s_rect[1][2] = bw; s_rect[1][3] = bw * 3 / 4;
}

static void compose(int W, int H)
{
    if (W != s_present_w || H != s_present_h) {
        if (s_tex_present) p_glDeleteTextures(1, &s_tex_present);
        s_tex_present = new_texture(W, H, GL_NEAREST, NULL);
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_tex_present, 0);
        s_present_w = W; s_present_h = H;
    }
    layout(W, H);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
    p_glViewport(0, 0, W, H);
    p_glClearColor(0.08f, 0.08f, 0.1f, 1.0f);
    p_glClear(GL_COLOR_BUFFER_BIT);
    p_glUseProgram(s_prog2d);
    p_glUniform1i(u2_front, 0); p_glUniform1i(u2_back, 1); p_glUniform1i(u2_3d, 2);

    SasrSplitFrame sp;
    int split = sasr_video_split(&sp);
    upload_2d(s_tex_frame[0], sasr_video_frame(0));
    upload_2d(s_tex_frame[1], sasr_video_frame(1));
    if (split) { upload_2d(s_tex_front, sp.front); upload_2d(s_tex_back, sp.back); }
    int top = sasr_video_top_engine();
    for (int scr = 0; scr < 2; scr++) {
        int e = scr == 0 ? top : !top;
        float x0, y0, x1, y1;
        rect_ndc(s_rect[scr], W, H, &x0, &y0, &x1, &y1);
        if (e == 0 && split) {
            u32 bm = sp.bright >> 14, f = sp.bright & 31u;
            p_glActiveTexture(GL_TEXTURE2); p_glBindTexture(GL_TEXTURE_2D, s_tex3d);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, s_tex_back);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, s_tex_front);
            p_glUniform4f(u2_cfg, 1.0f, (float)(bm == 1 || bm == 2 ? bm : 0), (float)(f > 16 ? 16 : f) / 16.0f, 0.0f);
        } else {
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, s_tex_frame[e]);
            p_glUniform4f(u2_cfg, 0.0f, 0.0f, 0.0f, 0.0f);
        }
        draw_quad(x0, y0, x1, y1, 0.0f, 0.0f, 1.0f, 1.0f);
    }
}

void sasr_glr_frame(int out_w, int out_h)
{
    s_frame_counter++;
    compose(out_w, out_h);
    /* Show the present target on the window. */
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glViewport(0, 0, out_w, out_h);
    p_glUseProgram(s_prog2d);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, s_tex_present);
    p_glUniform4f(u2_cfg, 0.0f, 0.0f, 0.0f, 1.0f);
    draw_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f);
    /* Then the 3D for the next frame, from the list swapped in at this VBlank. */
    const SasrGxFrame *F = sasr_gx_render_frame();
    if (F != s_last_frame || F->frame_no != s_last_frame_no) {
        s_last_frame = F;
        s_last_frame_no = F->frame_no;
        render_3d(F);
    }
}

void sasr_glr_read(u32 *rgba, int w, int h)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo_present);
    p_glPixelStorei(GL_PACK_ALIGNMENT, 4);
    p_glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    for (int y = 0; y < h / 2; y++)
        for (int x = 0; x < w; x++) {
            u32 t = rgba[y * w + x];
            rgba[y * w + x] = rgba[(h - 1 - y) * w + x];
            rgba[(h - 1 - y) * w + x] = t;
        }
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void sasr_glr_screen_rect(int which, int *x, int *y, int *w, int *h)
{
    *x = s_rect[which & 1][0]; *y = s_rect[which & 1][1]; *w = s_rect[which & 1][2]; *h = s_rect[which & 1][3];
}

int sasr_glr_init(const SasrGlConfig *cfg)
{
    s_cfg = *cfg;
    if (s_cfg.scale < 1) s_cfg.scale = 1;
    SLOG_I("GL: %s / %s, 3D at %dx%d", (const char *)p_glGetString(GL_VERSION), (const char *)p_glGetString(GL_RENDERER),
           256 * s_cfg.scale, 192 * s_cfg.scale);
    static const char *const a3[] = { "a_pos", "a_col", "a_uv" };
    static const char *const a2[] = { "a_pos", "a_uv" };
    s_prog3d = link(k_vs_3d, k_fs_3d, a3, 3);
    s_prog2d = link(k_vs_2d, k_fs_2d, a2, 2);
    u3_tex = p_glGetUniformLocation(s_prog3d, "u_tex");
    u3_toon = p_glGetUniformLocation(s_prog3d, "u_toon");
    u3_cfg = p_glGetUniformLocation(s_prog3d, "u_cfg");
    u2_front = p_glGetUniformLocation(s_prog2d, "u_front");
    u2_back = p_glGetUniformLocation(s_prog2d, "u_back");
    u2_3d = p_glGetUniformLocation(s_prog2d, "u_3d");
    u2_cfg = p_glGetUniformLocation(s_prog2d, "u_cfg");
    p_glGenBuffers(1, &s_vbo);
    p_glGenBuffers(1, &s_quad_vbo);

    s_w3d = 256 * s_cfg.scale; s_h3d = 192 * s_cfg.scale;
    s_tex3d = new_texture(s_w3d, s_h3d, GL_LINEAR, NULL);
    p_glGenRenderbuffers(1, &s_depth3d);
    p_glBindRenderbuffer(GL_RENDERBUFFER, s_depth3d);
    p_glRenderbufferStorage(GL_RENDERBUFFER, s_cfg.depth24 ? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT16, s_w3d, s_h3d);
    p_glGenFramebuffers(1, &s_fbo3d);
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo3d);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_tex3d, 0);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_depth3d);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_E("GL: 3D framebuffer incomplete"); return 0; }
    p_glGenFramebuffers(1, &s_fbo_present);

    s_tex_toon = new_texture(32, 1, GL_NEAREST, NULL);
    for (int i = 0; i < 2; i++) s_tex_frame[i] = new_texture(SASR_SCREEN_W, SASR_SCREEN_H, GL_NEAREST, NULL);
    s_tex_front = new_texture(SASR_SCREEN_W, SASR_SCREEN_H, GL_NEAREST, NULL);
    s_tex_back = new_texture(SASR_SCREEN_W, SASR_SCREEN_H, GL_NEAREST, NULL);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}
