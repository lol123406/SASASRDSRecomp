/* HQ track drawing (hq_draw.h).
 *
 * Vertices are world positions (SasrFoVtx, 24 bytes) in one static buffer, indices in another;
 * each primitive is one glDrawElements with its attribute pointers at its first vertex (GLES2 has
 * no base vertex). clip = world * world_to_view * proj (row vectors, the matrices of the native
 * draw), then the DS viewport mapping the 3D batches use. Depth therefore matches the DS polygons
 * drawn with the same projection.
 *
 * Material state follows SuRenderMaterial::Set (docs/APK_FOREST_FORMAT.md): opaque, alpha test
 * >= 0.5, blend, multiply, additive; blended modes do not write depth; two-sided = no culling.
 * Animated branches (SasrFoPrim.node): the static buffer keeps the default pose; their primitives
 * get u_mvp = delta(node) x the scene matrix, delta posed once per animation tick
 * (sasr_forest_pose), and are culled/sorted at their moved centre.
 * Texture transforms (SasrFoPrim.uvx: UV scrolling, atlas flipbooks, fixed offsets) are the GL
 * texture matrix of SuRenderMaterial::Set: u_uvs/u_uvt (two rows of the 2x3 UV matrix,
 * sasr_forest_uv, evaluated once per animation tick), identity for the other primitives.
 * Lighting is not applied yet (colour = vertex colour x material colour x texture). Opaque pixels
 * write alpha 1 (the 3D target's alpha is the layer's coverage for the 2D compositing); blended
 * ones leave the target's alpha alone. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sasr/runtime.h"
#include "hq_draw.h"
#include "gl_renderer.h"

static const char *k_vs =
    "attribute vec3 a_pos; attribute vec4 a_col; attribute vec2 a_uv;\n"
    "uniform HP mat4 u_mvp; uniform HP vec4 u_vp; uniform HP vec4 u_wb; uniform lowp vec4 u_mat;\n"
    "uniform HP vec3 u_uvs; uniform HP vec3 u_uvt;\n"
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "void main() {\n"
    "  HP vec4 c = u_mvp * vec4(a_pos, 1.0);\n"
    "  HP float z = u_wb.x > 0.0 ? c.w - 2.0 * u_wb.x : c.z;\n"
    "  gl_Position = vec4(c.x * u_vp.x + c.w * u_vp.y, c.y * u_vp.z + c.w * u_vp.w, z, c.w);\n"
    "  HP vec3 t = vec3(a_uv, 1.0);\n"
    "  v_col = a_col * u_mat; v_uv = vec2(dot(u_uvs, t), dot(u_uvt, t));\n"
    "}\n";
/* u_cfg: x alpha-test threshold, y 1 = write alpha 1 (opaque modes). */
static const char *k_fs =
    "varying lowp vec4 v_col; varying HP vec2 v_uv;\n"
    "uniform sampler2D u_tex; uniform vec4 u_cfg;\n"
    "void main() {\n"
    "  vec4 c = texture2D(u_tex, v_uv) * v_col;\n"
    "  if (c.a < u_cfg.x) discard;\n"
    "  if (u_cfg.y > 0.5) c.a = 1.0;\n"
    "  gl_FragColor = c;\n"
    "}\n";

static GLuint s_prog, s_white;
static GLint u_mvp, u_vp, u_wb, u_mat, u_cfg, u_tex, u_uvs, u_uvt;
static SasrForestModel *s_model;
static GLuint s_vbo, s_ibo, *s_tex;
static u8 *s_tex_wrap;       /* per texture: the SasrFoPrim.wrap set in GL + 0x10, 0 = unset, 0xFF = fixed (NPOT) */
static int s_ntex;
static int s_abs;            /* indices rebased to the whole buffer (model < 65536 vertices) */
static u16 *s_order;         /* primitive draw list */
static float *s_key;
static float *s_delta;       /* 12 per node: pose of s_pose_ticks */
static float *s_node_mvp;    /* 16 per node, valid where s_node_stamp == s_stamp */
static u32 *s_node_stamp, s_stamp, s_pose_ticks;
static int s_posed;
static float *s_uv;          /* 6 per texture transform: at s_uv_ticks */
static u32 s_uv_ticks;
static int s_uv_set;

int hqd_init(HqdLinkFn link)
{
    static const char *const attribs[3] = { "a_pos", "a_col", "a_uv" };
    /* (Re)init, also after a context loss: earlier GL names are gone with the old context. */
    s_vbo = s_ibo = 0; s_ntex = 0;
    hqd_reset();
    s_prog = link(k_vs, k_fs, attribs, 3);
    u_mvp = p_glGetUniformLocation(s_prog, "u_mvp");
    u_vp = p_glGetUniformLocation(s_prog, "u_vp");
    u_wb = p_glGetUniformLocation(s_prog, "u_wb");
    u_mat = p_glGetUniformLocation(s_prog, "u_mat");
    u_cfg = p_glGetUniformLocation(s_prog, "u_cfg");
    u_tex = p_glGetUniformLocation(s_prog, "u_tex");
    u_uvs = p_glGetUniformLocation(s_prog, "u_uvs");
    u_uvt = p_glGetUniformLocation(s_prog, "u_uvt");
    p_glUseProgram(s_prog);
    p_glUniform1i(u_tex, 0);
    p_glUseProgram(0);
    static const u32 white = 0xFFFFFFFFu;
    p_glGenTextures(1, &s_white);
    p_glBindTexture(GL_TEXTURE_2D, s_white);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return s_prog != 0;
}

static void drop_gl(void)
{
    if (s_vbo) p_glDeleteBuffers(1, &s_vbo);
    if (s_ibo) p_glDeleteBuffers(1, &s_ibo);
    if (s_ntex) p_glDeleteTextures(s_ntex, s_tex);
    s_vbo = s_ibo = 0;
    free(s_tex); free(s_tex_wrap); free(s_order); free(s_key);
    free(s_delta); free(s_node_mvp); free(s_node_stamp); free(s_uv);
    s_uv = NULL; s_uv_set = 0;
    s_tex = NULL; s_tex_wrap = NULL; s_order = NULL; s_key = NULL;
    s_delta = NULL; s_node_mvp = NULL; s_node_stamp = NULL; s_posed = 0;
    s_ntex = 0;
}

void hqd_reset(void)
{
    drop_gl();
    sasr_forest_release(s_model);
    s_model = NULL;
}

static int is_pow2(int v) { return v > 0 && !(v & (v - 1)); }

static void upload(SasrForestModel *m)
{
    p_glGenBuffers(1, &s_vbo);
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(m->nvtx * sizeof(SasrFoVtx)), m->vtx, GL_STATIC_DRAW);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    /* Indices rebased to the whole vertex buffer when it fits u16 (every APK track does, <= 38715
     * vertices): the attribute pointers are then set once per pass, not per primitive (Tegra 4
     * revalidates on every pointer change; that was most of the HQ track's cost). */
    s_abs = m->nvtx <= 65536u;
    u16 *ix = s_abs ? malloc(m->nidx * 2u) : NULL;
    if (!ix) s_abs = 0;
    else for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        for (u32 k = 0; k < P->nidx; k++) ix[P->ifirst + k] = (u16)(m->idx[P->ifirst + k] + P->vfirst);
    }
    p_glGenBuffers(1, &s_ibo);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
    p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(m->nidx * 2u), ix ? ix : m->idx, GL_STATIC_DRAW);
    free(ix);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    s_ntex = m->ntex;
    s_tex = calloc((size_t)(s_ntex ? s_ntex : 1), sizeof(GLuint));
    s_tex_wrap = calloc((size_t)(s_ntex ? s_ntex : 1), 1);
    s_order = malloc(sizeof(u16) * (size_t)m->nprim);
    s_key = malloc(sizeof(float) * (size_t)m->nprim);
    if (m->nnode) {
        s_delta = calloc((size_t)m->nnode * 12u, sizeof(float));
        s_node_mvp = malloc(sizeof(float) * 16u * (size_t)m->nnode);
        s_node_stamp = calloc((size_t)m->nnode, sizeof(u32));
        if (!s_delta || !s_node_mvp || !s_node_stamp) {
            free(s_delta); free(s_node_mvp); free(s_node_stamp);
            s_delta = NULL; s_node_mvp = NULL; s_node_stamp = NULL;
        }
    }
    s_uv = m->nuvx ? malloc(sizeof(float) * 6u * (size_t)m->nuvx) : NULL;
    if (s_ntex) p_glGenTextures(s_ntex, s_tex);
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    u32 texels = 0;
    for (int i = 0; i < s_ntex; i++) {
        const SasrFoTex *T = &m->tex[i];
        GLenum fmt = T->bpp == 32 ? GL_RGBA : GL_RGB;
        int bpp = T->bpp / 8, w = T->w, h = T->h;
        /* GLES2: mipmaps and repeat need power-of-two sizes; a chain must go down to 1x1. */
        int pot = is_pow2(w) && is_pow2(h);
        int full = pot && ((w > h ? w : h) >> T->nmip) == 1;
        p_glBindTexture(GL_TEXTURE_2D, s_tex[i]);
        const u8 *d = T->data;
        for (int l = 0; l <= (full ? T->nmip : 0); l++) {
            p_glTexImage2D(GL_TEXTURE_2D, l, (GLint)fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, d);
            texels += (u32)(w * h);
            d += (size_t)w * h * bpp;
            w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
        }
        if (pot && !full) p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, pot ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (!pot) {
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            s_tex_wrap[i] = 0xFF;       /* fixed */
        }
    }
    p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    SLOG_I("hq draw: uploaded %s: %u vertices, %u triangles, %d textures (%u texels)", m->name, m->nvtx, m->nidx / 3, s_ntex, texels);
}

void hqd_use(SasrForestModel *m)
{
    if (!m || m == s_model) return;
    hqd_reset();
    sasr_forest_ref(m);
    s_model = m;
    upload(m);
}

/* ------------------------------------------------------------------ per frame */
static void mat_mul(const float *a, const float *b, float *o)     /* row-major o = a * b */
{
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            o[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
}

/* Scene matrix of a moved node: rows of delta^T (row vectors) times mvp. */
static const float *node_mvp(int node, const float *mvp)
{
    float *o = s_node_mvp + 16 * node;
    if (s_node_stamp[node] == s_stamp) return o;
    const float *d = s_delta + 12 * node;
    float dt[16] = { d[0], d[4], d[8], 0.0f, d[1], d[5], d[9], 0.0f, d[2], d[6], d[10], 0.0f, d[3], d[7], d[11], 1.0f };
    mat_mul(dt, mvp, o);
    s_node_stamp[node] = s_stamp;
    return o;
}

/* Camera position in world: view = p * W (rows 0-2 = linear part, row 3 = translation). */
static void camera_pos(const float *W, float out[3])
{
    double a = W[0], b = W[1], c = W[2], d = W[4], e = W[5], f = W[6], g = W[8], h = W[9], k = W[10];
    double det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
    if (fabs(det) < 1e-12) { out[0] = out[1] = out[2] = 0; return; }
    /* p = -t * L^-1 */
    double inv[9] = { (e * k - f * h) / det, (c * h - b * k) / det, (b * f - c * e) / det,
                      (f * g - d * k) / det, (a * k - c * g) / det, (c * d - a * f) / det,
                      (d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det };
    double t[3] = { -W[12], -W[13], -W[14] };
    for (int j = 0; j < 3; j++) out[j] = (float)(t[0] * inv[j] + t[1] * inv[3 + j] + t[2] * inv[6 + j]);
}

static int cmp_far_first(const void *x, const void *y)
{
    float a = s_key[*(const u16 *)x], b = s_key[*(const u16 *)y];
    return a > b ? -1 : a < b ? 1 : 0;
}
static int cmp_near_first(const void *x, const void *y) { return cmp_far_first(y, x); }

int hqd_draw(const SasrGxNative *n, int translucent, float wmin)
{
    SasrForestModel *m = s_model;
    if (!m || !s_prog || n->arg != m->gen) return 0;
    float mvp[16];
    mat_mul(n->world_to_view, n->proj, mvp);
    /* Frustum planes (clip = p * M): columns of M. */
    float pl[6][4];
    for (int k = 0; k < 6; k++) {
        int axis = k >> 1;
        float s = (k & 1) ? -1.0f : 1.0f;
        for (int r = 0; r < 4; r++) pl[k][r] = mvp[r * 4 + 3] + s * mvp[r * 4 + axis];
        float l = sqrtf(pl[k][0] * pl[k][0] + pl[k][1] * pl[k][1] + pl[k][2] * pl[k][2]);
        if (l > 0) for (int r = 0; r < 4; r++) pl[k][r] /= l;
    }
    float cam[3];
    camera_pos(n->world_to_view, cam);
    int anim = m->nnode && s_delta;
    if (anim && (!s_posed || n->anim_ticks != s_pose_ticks)) {
        sasr_forest_pose(m, n->anim_ticks, 0.0f, s_delta);
        s_pose_ticks = n->anim_ticks; s_posed = 1;
    }
    if (s_uv && (!s_uv_set || (m->uvx_anim && n->anim_ticks != s_uv_ticks))) {
        sasr_forest_uv(m, n->anim_ticks, 0.0f, s_uv);
        s_uv_ticks = n->anim_ticks; s_uv_set = 1;
    }
    if (anim && !++s_stamp) { memset(s_node_stamp, 0, sizeof(u32) * (size_t)m->nnode); s_stamp = 1; }
    /* LOD picks: entry i while the camera is closer than dist[i]. */
    u8 pick[256];
    for (int l = 0; l < m->nlod && l < 256; l++) {
        const SasrFoLod *L = &m->lod[l];
        float dx = L->centre[0] - cam[0], dy = L->centre[1] - cam[1], dz = L->centre[2] - cam[2];
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        u8 e = 0;
        while (e + 1 < L->n && d >= L->dist[e]) e++;
        pick[l] = e;
    }
    int cnt = 0;
    for (int i = 0; i < m->nprim; i++) {
        const SasrFoPrim *P = &m->prim[i];
        int blended = P->mode >= SASR_FO_BLEND;
        if (blended != translucent) continue;
        if ((g_sasr_glr_exp & 0x100000) && blended) continue;           /* debug: no blended parts */
        if ((g_sasr_glr_exp & 0x200000) && P->radius > 8000.0f) continue; /* debug: no sky / sea */
        if (P->lod >= 0 && (P->lod >= 256 || pick[P->lod] != P->lod_entry)) continue;
        float c[3] = { P->centre[0], P->centre[1], P->centre[2] }, rad = P->radius;
        if (P->node >= 0 && anim) {             /* moved: centre through delta, radius by its largest scale */
            const float *d = s_delta + 12 * P->node;
            float sc = 0.0f;
            for (int r = 0; r < 3; r++) {
                c[r] = d[4 * r] * P->centre[0] + d[4 * r + 1] * P->centre[1] + d[4 * r + 2] * P->centre[2] + d[4 * r + 3];
                float l = d[r] * d[r] + d[4 + r] * d[4 + r] + d[8 + r] * d[8 + r];
                if (l > sc) sc = l;
            }
            rad *= sqrtf(sc);
        }
        int out = 0;
        for (int k = 0; k < 6 && !out; k++)
            out = pl[k][0] * c[0] + pl[k][1] * c[1] + pl[k][2] * c[2] + pl[k][3] < -rad;
        if (out) continue;
        {
            /* Blended: back to front by centre. Opaque: front to back by the far side of the
             * bounding sphere, so early depth rejects hidden pixels and the sky dome comes last. */
            float dx = c[0] - cam[0], dy = c[1] - cam[1], dz = c[2] - cam[2];
            float d2 = dx * dx + dy * dy + dz * dz;
            s_key[i] = translucent ? d2 : sqrtf(d2) + rad;
        }
        s_order[cnt++] = (u16)i;
    }
    if (!cnt) return 0;
    if (!(g_sasr_glr_exp & 0x400000))   /* debug: file order */
        qsort(s_order, (size_t)cnt, sizeof s_order[0], translucent ? cmp_far_first : cmp_near_first);

    float vw = (float)(n->vp[2] - n->vp[0] + 1), vh = (float)(n->vp[3] - n->vp[1] + 1);
    p_glUseProgram(s_prog);
    p_glUniformMatrix4fv(u_mvp, 1, GL_FALSE, mvp);   /* row-major M uploaded as is = M^T: u_mvp * p */
    p_glUniform4f(u_wb, wmin, 0.0f, 0.0f, 0.0f);
    p_glUniform4f(u_vp, vw / 256.0f, (2.0f * n->vp[0] + vw) / 256.0f - 1.0f, vh / 192.0f, (2.0f * n->vp[1] + vh) / 192.0f - 1.0f);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1); p_glEnableVertexAttribArray(2);
    p_glFrontFace(GL_CCW);
    p_glCullFace(GL_BACK);
    p_glDepthFunc(GL_LESS);
    int cull = -1, mode = -1, cur_node = -1, cur_uvx = -1;
    p_glUniform3f(u_uvs, 1.0f, 0.0f, 0.0f);
    p_glUniform3f(u_uvt, 0.0f, 1.0f, 0.0f);
    float cfg_x = -2.0f, cfg_y = -2.0f;
    u32 rgba = 0;
    int have_rgba = 0;
    GLuint bound = 0;
    if (s_abs) {
        p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), (const void *)0);
        p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SasrFoVtx), (const void *)12);
        p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), (const void *)16);
    }
    if (translucent) p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    for (int k = 0; k < cnt; k++) {
        const SasrFoPrim *P = &m->prim[s_order[k]];
        int c = !P->two_sided && !(g_sasr_glr_exp & 0x20000);
        if (c != cull) { if (c) p_glEnable(GL_CULL_FACE); else p_glDisable(GL_CULL_FACE); cull = c; }
        if (P->mode != mode) {
            mode = P->mode;
            switch (mode) {
            case SASR_FO_BLEND: p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); break;
            case SASR_FO_MULTIPLY: p_glEnable(GL_BLEND); p_glBlendFunc(GL_DST_COLOR, GL_ZERO); break;
            case SASR_FO_ADDITIVE: p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE); break;
            default: p_glDisable(GL_BLEND); break;
            }
            p_glDepthMask(mode >= SASR_FO_BLEND ? GL_FALSE : GL_TRUE);
        }
        float cx = P->mode == SASR_FO_ALPHATEST ? 0.5f : P->mode >= SASR_FO_BLEND ? P->aref : -1.0f;
        float cy = P->mode < SASR_FO_BLEND ? 1.0f : 0.0f;
        if (cx != cfg_x || cy != cfg_y) { p_glUniform4f(u_cfg, cx, cy, 0.0f, 0.0f); cfg_x = cx; cfg_y = cy; }
        u32 col = (u32)P->rgba[0] | (u32)P->rgba[1] << 8 | (u32)P->rgba[2] << 16 | (u32)P->rgba[3] << 24;
        if (!have_rgba || col != rgba) {
            p_glUniform4f(u_mat, P->rgba[0] / 255.0f, P->rgba[1] / 255.0f, P->rgba[2] / 255.0f, P->rgba[3] / 255.0f);
            rgba = col; have_rgba = 1;
        }
        GLuint tex = s_white;
        if (P->tex >= 0 && P->tex < s_ntex && !(g_sasr_glr_exp & 0x80000)) {
            tex = s_tex[P->tex];
            if (tex != bound) { p_glBindTexture(GL_TEXTURE_2D, tex); bound = tex; }
            u8 want = (u8)(0x10u | P->wrap);
            if (s_tex_wrap[P->tex] != 0xFF && s_tex_wrap[P->tex] != want) {
                static const GLint mode[4] = { GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT };
                p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, mode[P->wrap & 3u]);
                p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, mode[(P->wrap >> 2) & 3u]);
                s_tex_wrap[P->tex] = want;
            }
        }
        if (tex != bound) { p_glBindTexture(GL_TEXTURE_2D, tex); bound = tex; }
        if (!s_abs) {
            const char *base = (const char *)(size_t)(P->vfirst * sizeof(SasrFoVtx));
            p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), base);
            p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SasrFoVtx), base + 12);
            p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(SasrFoVtx), base + 16);
        }
        int want_node = anim ? P->node : -1;
        if (want_node != cur_node) {
            p_glUniformMatrix4fv(u_mvp, 1, GL_FALSE, want_node >= 0 ? node_mvp(want_node, mvp) : mvp);
            cur_node = want_node;
        }
        int want_uvx = s_uv && !(g_sasr_glr_exp & 0x2000000) ? P->uvx : -1;   /* debug: no texture transforms */
        if (want_uvx != cur_uvx) {
            static const float ident[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
            const float *u = want_uvx >= 0 ? s_uv + 6 * want_uvx : ident;
            p_glUniform3f(u_uvs, u[0], u[1], u[2]);
            p_glUniform3f(u_uvt, u[3], u[4], u[5]);
            cur_uvx = want_uvx;
        }
        p_glDrawElements(GL_TRIANGLES, (GLsizei)P->nidx, GL_UNSIGNED_SHORT, (const void *)(size_t)(P->ifirst * 2u));
    }
    p_glDisable(GL_CULL_FACE);
    p_glDisable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glUseProgram(0);
    return cnt;
}

float hqd_near_w(const float P[16])
{
    /* Along the view axis (view z = t): clip z = t P10 + P14, clip w = t P11 + P15; near: z = -w. */
    float den = P[10] + P[11];
    if (den == 0.0f) return 0.0f;
    float t = -(P[14] + P[15]) / den, w = t * P[11] + P[15];
    return w > 0.0f ? w : 0.0f;
}
