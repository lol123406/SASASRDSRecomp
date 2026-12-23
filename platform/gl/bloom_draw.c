/* Bloom (bloom_draw.h): the bright parts in a small picture about 180 pixels high (so the glow is as wide
 * at every resolution), blurred, and once more at a quarter of that for the wide glow; both are screened
 * over the picture in one pass with one read (the two are put together in the small picture).
 *
 * Steady pictures (user report: glow around thin upright lamps shimmered): every pixel of a picture must
 * end up in the smaller one with the same weight wherever it is. So a small pixel is the average of whole
 * blocks (N x N, then 4 x 4), aligned to the texels, the odd rest at the right and top edge included. */
#include <stddef.h>
#include <stdio.h>
#include "bloom_draw.h"
#include "sasr/runtime.h"

int g_sasr_bloom;

static const char *k_vs =
    "attribute vec2 a_pos; attribute vec2 a_uv; varying HP vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
/* The threshold is taken per texel, before averaging (a lamp two pixels wide counts the same in one block
 * or across two). The brightest channel decides, so a pure red or cyan lamp glows like a white one.
 * bright() = c * smoothstep(0.45, 0.95, brightest) / 2, in steps that fit lowp's range (Tegra 4: -2..2).
 * u_d: one texel; the last texel centre in use. */
#define FS_BRIGHT \
    "uniform sampler2D u_t;\n" \
    "lowp vec3 bright(lowp vec3 c) {\n" \
    "  lowp float t = clamp((max(c.r, max(c.g, c.b)) - 0.45) * 2.0, 0.0, 1.0);\n" \
    "  return c * (t * t * (1.5 - t));\n" \
    "}\n"
static const char *k_fs_bright =
    FS_BRIGHT "varying HP vec2 v_uv; uniform HP vec4 u_d;\n"
    "void main() {\n"
    "  mediump vec3 s = vec3(0.0);\n"
    "  for (int j = 0; j < N; j++) for (int i = 0; i < N; i++)\n"
    "    s += bright(texture2D(u_t, min(v_uv + (vec2(float(i), float(j)) - 0.5 * float(N - 1)) * u_d.xy, u_d.zw)).rgb);\n"
    "  gl_FragColor = vec4(s * (2.0 / float(N * N)), 1.0);\n"
    "}\n";
/* The same for N = 4 (720 lines) with the 16 places worked out per vertex: Tegra 4 reads those four times
 * as fast as places computed per pixel (1.0 ms instead of 3.9). 8 varyings = what every ES 2 GPU has. */
static const char *k_vs_bright4 =
    "attribute vec2 a_pos; attribute vec2 a_uv; uniform HP vec4 u_d; varying HP vec4 p0, p1, p2, p3, p4, p5, p6, p7;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "  vec4 o = vec4(-1.5, -0.5, 0.5, 1.5), x = a_uv.x + u_d.x * o, y = a_uv.y + u_d.y * o;\n"
    "  p0 = vec4(x.x, y.x, x.y, y.x); p1 = vec4(x.z, y.x, x.w, y.x); p2 = vec4(x.x, y.y, x.y, y.y); p3 = vec4(x.z, y.y, x.w, y.y);\n"
    "  p4 = vec4(x.x, y.z, x.y, y.z); p5 = vec4(x.z, y.z, x.w, y.z); p6 = vec4(x.x, y.w, x.y, y.w); p7 = vec4(x.z, y.w, x.w, y.w);\n"
    "}\n";
static const char *k_fs_bright4 =
    FS_BRIGHT "varying HP vec4 p0, p1, p2, p3, p4, p5, p6, p7;\n"
    "#define T(p) bright(texture2D(u_t, p.xy).rgb) + bright(texture2D(u_t, p.zw).rgb)\n"
    "void main() {\n"
    "  mediump vec3 s = T(p0); s += T(p1); s += T(p2); s += T(p3); s += T(p4); s += T(p5); s += T(p6); s += T(p7);\n"
    "  gl_FragColor = vec4(s * 0.125, 1.0);\n"
    "}\n";
/* 4x4 texels in 4 linear reads. */
static const char *k_fs_down =
    "varying HP vec2 v_uv; uniform sampler2D u_t; uniform HP vec4 u_d;\n"
    "void main() {\n"
    "  HP vec2 a = u_d.xy; HP vec2 b = vec2(u_d.x, -u_d.y);\n"
    "  gl_FragColor = 0.25 * (texture2D(u_t, v_uv + a) + texture2D(u_t, v_uv - a) + texture2D(u_t, v_uv + b) + texture2D(u_t, v_uv - b));\n"
    "}\n";
/* 9-texel Gaussian in 5 linear reads. */
static const char *k_fs_blur =
    "varying HP vec2 v_uv; uniform sampler2D u_t; uniform HP vec4 u_d;\n"
    "void main() {\n"
    "  HP vec2 a = u_d.xy * 1.3846; HP vec2 b = u_d.xy * 3.2308;\n"
    "  gl_FragColor = texture2D(u_t, v_uv) * 0.2270 + (texture2D(u_t, v_uv + a) + texture2D(u_t, v_uv - a)) * 0.3162\n"
    "    + (texture2D(u_t, v_uv + b) + texture2D(u_t, v_uv - b)) * 0.0703;\n"
    "}\n";
/* The small picture's last blur, with the wide glow over it: what goes on the screen. u_d: blur step; strengths. */
static const char *k_fs_mix =
    "varying HP vec2 v_uv; uniform sampler2D u_t; uniform sampler2D u_w; uniform HP vec4 u_d; uniform HP vec4 u_s;\n"
    "void main() {\n"
    "  HP vec2 a = u_d.xy * 1.3846; HP vec2 b = u_d.xy * 3.2308;\n"
    "  mediump vec3 g = texture2D(u_t, v_uv).rgb * 0.2270 + (texture2D(u_t, v_uv + a).rgb + texture2D(u_t, v_uv - a).rgb) * 0.3162\n"
    "    + (texture2D(u_t, v_uv + b).rgb + texture2D(u_t, v_uv - b).rgb) * 0.0703;\n"
    "  mediump vec3 s = min(g * u_d.z, 1.0), w = min(texture2D(u_w, v_uv * u_s.xy).rgb * u_d.w, 1.0);\n"
    "  gl_FragColor = vec4(s + w - s * w, 0.0);\n"
    "}\n";
/* Onto the screen; pixels without glow are left alone (blending is most of this pass's time). */
static const char *k_fs_add =
    "varying HP vec2 v_uv; uniform sampler2D u_t;\n"
    "void main() {\n"
    "  lowp vec4 g = texture2D(u_t, v_uv);\n"
    "  if (max(g.r, max(g.g, g.b)) < 0.002) discard;\n"
    "  gl_FragColor = g;\n"
    "}\n";

enum { P_BRIGHT, P_DOWN, P_BLUR, P_MIX, P_ADD, NPROG };
static ShinyLink s_link;
static int s_built, s_n, s_w, s_h;      /* built: 0 not yet, 1 ready, -1 failed; n: picture pixels per small one */
static int s_fixed;                     /* the bright pass in use is k_fs_bright4 */
static int s_tw[2], s_th[2];            /* sizes of the small and the wide picture */
static GLuint s_prog[NPROG], s_tex[4], s_fbo[4];
static GLint s_ud[NPROG], s_us;

void bloom_init(ShinyLink link) { s_link = link; s_built = 0; s_n = s_w = s_h = 0; for (int i = 0; i < NPROG; i++) s_prog[i] = 0; s_tex[0] = 0; }

static int program(int i, const char *vs, const char *fs)
{
    static const char *const at[] = { "a_pos", "a_uv" };
    GLint ok = 0;
    s_prog[i] = s_link(vs, fs, at, 2);
    if (s_prog[i]) p_glGetProgramiv(s_prog[i], GL_LINK_STATUS, &ok);
    if (!ok) { SLOG_W("GL: bloom program %d failed: no bloom", i); return 0; }
    s_ud[i] = p_glGetUniformLocation(s_prog[i], "u_d");
    p_glUseProgram(s_prog[i]);
    p_glUniform1i(p_glGetUniformLocation(s_prog[i], "u_t"), 0);
    if (i == P_MIX) { p_glUniform1i(p_glGetUniformLocation(s_prog[i], "u_w"), 1); s_us = p_glGetUniformLocation(s_prog[i], "u_s"); }
    return 1;
}

/* Programs and targets for a picture of w x h in a texture tex_w wide. */
static int prepare(int w, int h, int tex_w)
{
    if (!s_built) {
        if (!program(P_DOWN, k_vs, k_fs_down) || !program(P_BLUR, k_vs, k_fs_blur) || !program(P_MIX, k_vs, k_fs_mix) || !program(P_ADD, k_vs, k_fs_add)) return 0;
        p_glGenTextures(4, s_tex);
        p_glGenFramebuffers(4, s_fbo);
        s_built = 1;
    }
    if (w == s_w && h == s_h) return 1;
    int n = (h + 90) / 180;
    n = n < 2 ? 2 : n > 8 ? 8 : n;
    /* The 16 fixed places need no limit at the right edge if the picture ends on a block or with its texture. */
    int fixed = n == 4 && (w % 4 == 0 || w == tex_w);
    if (n != s_n || fixed != s_fixed) {
        char fs[1024];
        snprintf(fs, sizeof fs, "#define N %d\n%s", n, k_fs_bright);
        if (s_prog[P_BRIGHT]) p_glDeleteProgram(s_prog[P_BRIGHT]);
        if (!(fixed ? program(P_BRIGHT, k_vs_bright4, k_fs_bright4) : program(P_BRIGHT, k_vs, fs))) return 0;
        s_n = n; s_fixed = fixed;
    }
    s_w = w; s_h = h;
    s_tw[0] = (w + n - 1) / n; s_th[0] = (h + n - 1) / n;
    s_tw[1] = (s_tw[0] + 3) / 4; s_th[1] = (s_th[0] + 3) / 4;
    for (int i = 0; i < 4; i++) {
        p_glBindTexture(GL_TEXTURE_2D, s_tex[i]);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s_tw[i / 2], s_th[i / 2], 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo[i]);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_tex[i], 0);
        if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { SLOG_W("GL: bloom target incomplete: no bloom"); return 0; }
    }
    return 1;
}

/* Fills the bound target from tex, coordinates 0..u, 0..v. */
static void pass(int prog, GLuint tex, float u, float v, float d0, float d1, float d2, float d3)
{
    const float q[16] = { -1, -1, 0, 0, 1, -1, u, 0, -1, 1, 0, v, 1, 1, u, v };
    p_glUseProgram(s_prog[prog]);
    p_glUniform4f(s_ud[prog], d0, d1, d2, d3);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void to(int i)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, s_fbo[i]);
    p_glViewport(0, 0, s_tw[i / 2], s_th[i / 2]);
}

void bloom_draw(GLuint fbo, GLuint tex, int used_w, int w, int h, float strength)
{
    if (s_built < 0) return;
    p_glActiveTexture(GL_TEXTURE0);
    if (!prepare(used_w, h, w)) { s_built = -1; p_glBindFramebuffer(GL_FRAMEBUFFER, fbo); p_glViewport(0, 0, used_w, h); return; }
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_BLEND);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0);
    p_glEnableVertexAttribArray(0); p_glEnableVertexAttribArray(1);
    float n = (float)s_n, fw = (float)w, fh = (float)h, w0 = (float)s_tw[0], h0 = (float)s_th[0], w1 = (float)s_tw[1], h1 = (float)s_th[1];
    to(0); pass(P_BRIGHT, tex, w0 * n / fw, h0 * n / fh, 1.0f / fw, 1.0f / fh, ((float)used_w - 0.5f) / fw, (fh - 0.5f) / fh);
    to(2); pass(P_DOWN, s_tex[0], w1 * 4.0f / w0, h1 * 4.0f / h0, 1.0f / w0, 1.0f / h0, 0.0f, 0.0f);
    float dx = 1.0f / w1, dy = 1.0f / h1, s = strength * (float)g_sasr_bloom / 100.0f;
    for (int r = 0; r < 2; r++) {               /* the wide one twice as wide: two rounds */
        to(3); pass(P_BLUR, s_tex[2], 1.0f, 1.0f, dx, 0.0f, 0.0f, 0.0f);
        to(2); pass(P_BLUR, s_tex[3], 1.0f, 1.0f, 0.0f, dy, 0.0f, 0.0f);
    }
    to(1); pass(P_BLUR, s_tex[0], 1.0f, 1.0f, 1.0f / w0, 0.0f, 0.0f, 0.0f);
    p_glActiveTexture(GL_TEXTURE1);
    p_glBindTexture(GL_TEXTURE_2D, s_tex[2]);
    p_glActiveTexture(GL_TEXTURE0);
    p_glUseProgram(s_prog[P_MIX]);
    p_glUniform4f(s_us, w0 / (w1 * 4.0f), h0 / (h1 * 4.0f), 0.0f, 0.0f);
    to(0); pass(P_MIX, s_tex[1], 1.0f, 1.0f, 0.0f, 1.0f / h0, 0.5f * s, 1.5f * s);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glViewport(0, 0, used_w, h);
    p_glEnable(GL_BLEND);
    p_glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ONE, GL_ZERO, GL_ONE);      /* screen: what is bright keeps its detail */
    pass(P_ADD, s_tex[0], (float)used_w / (w0 * n), fh / (h0 * n), 0.0f, 0.0f, 0.0f, 0.0f);
    p_glDisable(GL_BLEND);
    p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    p_glDisableVertexAttribArray(0); p_glDisableVertexAttribArray(1);
}
