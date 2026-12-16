/*
 * Game Vault (Xbox): AMD FSR 1 on xemu's OpenGL display - edge-adaptive spatial upsampling (EASU), then robust
 * contrast-adaptive sharpening (RCAS), FP32. Included by gl-helpers.cc; used by RenderFramebuffer when the
 * "Sharper picture (FSR)" setting is on and the picture is shown larger than the game draws it.
 *
 * The shaders are AMD FidelityFX FSR 1, ported to GLSL:
 * Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

static const char *gv_fsr_vs =
    "#version 400 core\n"
    "void main() {\n"
    "    vec2 pos[3] = vec2[3](vec2(-1.0, -1.0), vec2(-1.0, 3.0), vec2(3.0, -1.0));\n"
    "    gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);\n"
    "}\n";

static const char *gv_fsr_common =
    "#version 400 core\n"
    "uniform sampler2D fsr_input;\n"
    "uniform vec4 con0, con1, con2, con3, rcas_con;\n"
    "out vec4 out_color;\n"
    "float rcp_lo(float a) { return uintBitsToFloat(0x7ef07ebbu - floatBitsToUint(a)); }\n"
    "float rsq_lo(float a) { return uintBitsToFloat(0x5f347d74u - (floatBitsToUint(a) >> 1u)); }\n";

static const char *gv_fsr_easu_fs =
    /* gradient direction and edge length around one bilinear corner: a above, b left, c centre, d right, e below */
    "void easu_set(inout vec2 dir, inout float len, float w, float la, float lb, float lc, float ld, float le) {\n"
    "    float lx = clamp(abs(ld - lb) * rcp_lo(max(abs(ld - lc), abs(lc - lb))), 0.0, 1.0);\n"
    "    float ly = clamp(abs(le - la) * rcp_lo(max(abs(le - lc), abs(lc - la))), 0.0, 1.0);\n"
    "    dir += vec2(ld - lb, le - la) * w;\n"
    "    len += (lx * lx + ly * ly) * w;\n"
    "}\n"
    /* windowed approximation of Lanczos-2, stretched along the edge */
    "void easu_tap(inout vec3 acc, inout float acc_w, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {\n"
    "    vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.y * dir.x - off.x * dir.y) * len;\n"
    "    float d2 = min(dot(v, v), clp);\n"
    "    float wb = 0.4 * d2 - 1.0;\n"
    "    float wa = lob * d2 - 1.0;\n"
    "    wb *= wb;\n"
    "    wa *= wa;\n"
    "    float w = (1.5625 * wb - 0.5625) * wa;\n"
    "    acc += c * w;\n"
    "    acc_w += w;\n"
    "}\n"
    "void main() {\n"
    "    vec2 pp = floor(gl_FragCoord.xy) * con0.xy + con0.zw;\n"
    "    vec2 fp = floor(pp);\n"
    "    pp -= fp;\n"
    "    vec2 p0 = fp * con1.xy + con1.zw;\n"
    "    vec2 p1 = p0 + con2.xy;\n"
    "    vec2 p2 = p0 + con2.zw;\n"
    "    vec2 p3 = p0 + con3.xy;\n"
    "    vec4 bczz_r = textureGather(fsr_input, p0, 0);\n"
    "    vec4 bczz_g = textureGather(fsr_input, p0, 1);\n"
    "    vec4 bczz_b = textureGather(fsr_input, p0, 2);\n"
    "    vec4 ijfe_r = textureGather(fsr_input, p1, 0);\n"
    "    vec4 ijfe_g = textureGather(fsr_input, p1, 1);\n"
    "    vec4 ijfe_b = textureGather(fsr_input, p1, 2);\n"
    "    vec4 klhg_r = textureGather(fsr_input, p2, 0);\n"
    "    vec4 klhg_g = textureGather(fsr_input, p2, 1);\n"
    "    vec4 klhg_b = textureGather(fsr_input, p2, 2);\n"
    "    vec4 zzon_r = textureGather(fsr_input, p3, 0);\n"
    "    vec4 zzon_g = textureGather(fsr_input, p3, 1);\n"
    "    vec4 zzon_b = textureGather(fsr_input, p3, 2);\n"
    "    vec4 bczz_l = bczz_b * 0.5 + (bczz_r * 0.5 + bczz_g);\n"
    "    vec4 ijfe_l = ijfe_b * 0.5 + (ijfe_r * 0.5 + ijfe_g);\n"
    "    vec4 klhg_l = klhg_b * 0.5 + (klhg_r * 0.5 + klhg_g);\n"
    "    vec4 zzon_l = zzon_b * 0.5 + (zzon_r * 0.5 + zzon_g);\n"
    "    vec2 dir = vec2(0.0);\n"
    "    float len = 0.0;\n"
    "    easu_set(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bczz_l.x, ijfe_l.w, ijfe_l.z, klhg_l.w, ijfe_l.y);\n"
    "    easu_set(dir, len, pp.x * (1.0 - pp.y), bczz_l.y, ijfe_l.z, klhg_l.w, klhg_l.z, klhg_l.x);\n"
    "    easu_set(dir, len, (1.0 - pp.x) * pp.y, ijfe_l.z, ijfe_l.x, ijfe_l.y, klhg_l.x, zzon_l.w);\n"
    "    easu_set(dir, len, pp.x * pp.y, klhg_l.w, ijfe_l.y, klhg_l.x, klhg_l.y, zzon_l.z);\n"
    "    float dir_r = dot(dir, dir);\n"
    "    bool no_dir = dir_r < 1.0 / 32768.0;\n"
    "    dir_r = no_dir ? 1.0 : rsq_lo(dir_r);\n"
    "    dir.x = no_dir ? 1.0 : dir.x;\n"
    "    dir *= dir_r;\n"
    "    len = len * 0.5;\n"
    "    len *= len;\n"
    "    float stretch = dot(dir, dir) * rcp_lo(max(abs(dir.x), abs(dir.y)));\n"
    "    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
    "    float lob = 0.5 - 0.29 * len;\n"
    "    float clp = rcp_lo(lob);\n"
    "    vec3 f = vec3(ijfe_r.z, ijfe_g.z, ijfe_b.z);\n"
    "    vec3 g = vec3(klhg_r.w, klhg_g.w, klhg_b.w);\n"
    "    vec3 j = vec3(ijfe_r.y, ijfe_g.y, ijfe_b.y);\n"
    "    vec3 k = vec3(klhg_r.x, klhg_g.x, klhg_b.x);\n"
    "    vec3 acc = vec3(0.0);\n"
    "    float acc_w = 0.0;\n"
    "    easu_tap(acc, acc_w, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczz_r.x, bczz_g.x, bczz_b.x));\n"
    "    easu_tap(acc, acc_w, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczz_r.y, bczz_g.y, bczz_b.y));\n"
    "    easu_tap(acc, acc_w, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, vec3(ijfe_r.x, ijfe_g.x, ijfe_b.x));\n"
    "    easu_tap(acc, acc_w, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);\n"
    "    easu_tap(acc, acc_w, -pp, dir, len2, lob, clp, f);\n"
    "    easu_tap(acc, acc_w, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, vec3(ijfe_r.w, ijfe_g.w, ijfe_b.w));\n"
    "    easu_tap(acc, acc_w, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);\n"
    "    easu_tap(acc, acc_w, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, vec3(klhg_r.y, klhg_g.y, klhg_b.y));\n"
    "    easu_tap(acc, acc_w, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, vec3(klhg_r.z, klhg_g.z, klhg_b.z));\n"
    "    easu_tap(acc, acc_w, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);\n"
    "    easu_tap(acc, acc_w, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzon_r.z, zzon_g.z, zzon_b.z));\n"
    "    easu_tap(acc, acc_w, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzon_r.w, zzon_g.w, zzon_b.w));\n"
    /* deringing: clamp to the four nearest texels */
    "    vec3 lo = min(min(f, g), min(j, k));\n"
    "    vec3 hi = max(max(f, g), max(j, k));\n"
    "    out_color = vec4(min(hi, max(lo, acc / acc_w)), 1.0);\n"
    "}\n";

static const char *gv_fsr_rcas_fs =
    /* sharpening limited by the 3x3 cross so it cannot clip: b above, d e f, h below */
    "void main() {\n"
    "    ivec2 sp = ivec2(gl_FragCoord.xy - rcas_con.yz);\n"
    "    ivec2 lim = textureSize(fsr_input, 0) - 1;\n"
    "    vec3 b = texelFetch(fsr_input, clamp(sp + ivec2(0, -1), ivec2(0), lim), 0).rgb;\n"
    "    vec3 d = texelFetch(fsr_input, clamp(sp + ivec2(-1, 0), ivec2(0), lim), 0).rgb;\n"
    "    vec3 e = texelFetch(fsr_input, clamp(sp, ivec2(0), lim), 0).rgb;\n"
    "    vec3 f = texelFetch(fsr_input, clamp(sp + ivec2(1, 0), ivec2(0), lim), 0).rgb;\n"
    "    vec3 h = texelFetch(fsr_input, clamp(sp + ivec2(0, 1), ivec2(0), lim), 0).rgb;\n"
    "    vec3 mn4 = min(min(b, d), min(f, h));\n"
    "    vec3 mx4 = max(max(b, d), max(f, h));\n"
    "    vec3 hit_min = min(mn4, e) / (4.0 * mx4);\n"
    "    vec3 hit_max = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0);\n"
    "    vec3 lobe3 = max(-hit_min, hit_max);\n"
    "    float lobe = max(-0.1875, min(max(lobe3.r, max(lobe3.g, lobe3.b)), 0.0)) * rcas_con.x;\n"
    /* exact divide: zero strength passes the upscale through unchanged */
    "    out_color = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);\n"
    "}\n";

static struct {
    bool tried, ok, busy;
    GLuint easu, rcas, vao;
    GLuint fbo[2], tex[2];
    int w[2], h[2];
} g_gv_fsr;

/* a shader program, or 0 (logged) - never stops the app: FSR is only a nicer picture */
static GLuint GvFsrProgram(const char *fs_body)
{
    const char *fs_src[2] = { gv_fsr_common, fs_body };
    GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &gv_fsr_vs, NULL);
    glCompileShader(vs);
    glShaderSource(fs, 2, fs_src, NULL);
    glCompileShader(fs);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindFragDataLocation(prog, 0, "out_color");
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[1024] = {};
        glGetProgramInfoLog(prog, sizeof(log), NULL, log);
        fprintf(stderr, "FSR 1 (OpenGL): shader failed: %s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

/* texture + framebuffer i at w x h (made again when the size changes) */
static bool GvFsrTarget(int i, int w, int h)
{
    if (g_gv_fsr.tex[i] && g_gv_fsr.w[i] == w && g_gv_fsr.h[i] == h) {
        return true;
    }
    if (!g_gv_fsr.tex[i]) {
        glGenTextures(1, &g_gv_fsr.tex[i]);
        glGenFramebuffers(1, &g_gv_fsr.fbo[i]);
    }
    glBindTexture(GL_TEXTURE_2D, g_gv_fsr.tex[i]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, g_gv_fsr.fbo[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_gv_fsr.tex[i], 0);
    g_gv_fsr.w[i] = w;
    g_gv_fsr.h[i] = h;
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

void RenderFramebuffer(GLint tex, int width, int height, bool flip, float scale[2]);

#ifdef XEMU_UWP
bool xemu_stream_wants_frame(void);                                                       /* ui/xemu-remote.cc */
#include "ui/gvrp_host.h"

/* Game Vault remote play on the OpenGL display: the picture as shown on the TV (the display rectangle), at most
 * 1280x720, read back only while a linked phone wants a frame */
static void GvStreamFrame(int width, int height, const float scale[2])
{
    static GLuint fbo, tex;
    static int fw, fh;
    static std::vector<uint8_t> pixels;
    if (!xemu_stream_wants_frame()) {
        return;
    }
    const int ow = (int)lroundf(scale[0] * (float)width), oh = (int)lroundf(scale[1] * (float)height);
    const int ox = (width - ow) / 2, oy = (height - oh) / 2;
    if (ow <= 0 || oh <= 0) {
        return;
    }
    const float fit = fminf(1.0f, fminf(1280.0f / (float)ow, 720.0f / (float)oh));
    const int sw = ((int)((float)ow * fit)) & ~1, sh = ((int)((float)oh * fit)) & ~1;
    GLint shown = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &shown);
    if (!fbo || fw != sw || fh != sh) {
        if (!fbo) {
            glGenFramebuffers(1, &fbo);
            glGenTextures(1, &tex);
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, sw, sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        fw = sw;
        fh = sh;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, shown);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    glBlitFramebuffer(ox, oy, ox + ow, oy + oh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    pixels.resize((size_t)sw * sh * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glBindFramebuffer(GL_FRAMEBUFFER, shown);
    gvrp_frame_rgba(pixels.data(), sw, sh, sw * 4, 1);
}
#endif

/* The picture through FSR 1 into the display rectangle; false = not used (off, not larger, or unavailable): the
 * plain draw goes on as before */
static bool GvFsrRender(GLint tex, int width, int height, bool flip, float scale[2])
{
    if (!g_config.display.fsr || g_gv_fsr.busy || nv2a_get_screen_off()) {
        return false;
    }
    int tw = 0, th = 0;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
    const int ow = (int)lroundf(scale[0] * (float)width), oh = (int)lroundf(scale[1] * (float)height);
    if (tw <= 0 || th <= 0 || ow < tw || oh < th || (ow == tw && oh == th)) {
        return false;
    }
    if (!g_gv_fsr.tried) {
        g_gv_fsr.tried = true;
        g_gv_fsr.easu = GvFsrProgram(gv_fsr_easu_fs);
        g_gv_fsr.rcas = GvFsrProgram(gv_fsr_rcas_fs);
        glGenVertexArrays(1, &g_gv_fsr.vao);
        g_gv_fsr.ok = g_gv_fsr.easu && g_gv_fsr.rcas;
        fprintf(stderr, "FSR 1 (OpenGL): %s\n", g_gv_fsr.ok ? "ready" : "unavailable");
    }
    if (!g_gv_fsr.ok) {
        return false;
    }
    GLint target = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &target);
    if (!GvFsrTarget(0, tw, th) || !GvFsrTarget(1, ow, oh)) {
        glBindFramebuffer(GL_FRAMEBUFFER, target);
        return false;
    }
    /* 1. the picture as the plain draw makes it (palette, gamma, flip), at the game's own size */
    glBindFramebuffer(GL_FRAMEBUFFER, g_gv_fsr.fbo[0]);
    float whole[2] = { 1.0f, 1.0f };
    g_gv_fsr.busy = true;
    RenderFramebuffer(tex, tw, th, flip, whole);
    g_gv_fsr.busy = false;

    /* 2. EASU to the display size: output pixel to source position, then the gather origins */
    const float iw = (float)tw, ih = (float)th, fw = (float)ow, fh = (float)oh;
    glBindFramebuffer(GL_FRAMEBUFFER, g_gv_fsr.fbo[1]);
    glViewport(0, 0, ow, oh);
    glUseProgram(g_gv_fsr.easu);
    glBindVertexArray(g_gv_fsr.vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_gv_fsr.tex[0]);
    glUniform1i(glGetUniformLocation(g_gv_fsr.easu, "fsr_input"), 0);
    glUniform4f(glGetUniformLocation(g_gv_fsr.easu, "con0"), iw / fw, ih / fh, 0.5f * iw / fw - 0.5f,
                0.5f * ih / fh - 0.5f);
    glUniform4f(glGetUniformLocation(g_gv_fsr.easu, "con1"), 1.0f / iw, 1.0f / ih, 1.0f / iw, -1.0f / ih);
    glUniform4f(glGetUniformLocation(g_gv_fsr.easu, "con2"), -1.0f / iw, 2.0f / ih, 1.0f / iw, 2.0f / ih);
    glUniform4f(glGetUniformLocation(g_gv_fsr.easu, "con3"), 0.0f, 4.0f / ih, 0.0f, 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    /* 3. RCAS into the display rectangle */
    const int ox = (width - ow) / 2, oy = (height - oh) / 2;
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glViewport(0, 0, width, height);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport(ox, oy, ow, oh);
    glUseProgram(g_gv_fsr.rcas);
    glBindTexture(GL_TEXTURE_2D, g_gv_fsr.tex[1]);
    glUniform1i(glGetUniformLocation(g_gv_fsr.rcas, "fsr_input"), 0);
    glUniform4f(glGetUniformLocation(g_gv_fsr.rcas, "rcas_con"),
                fminf(fmaxf(g_config.display.fsr_sharpness, 0.0f), 1.0f), (float)ox, (float)oy, 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glViewport(0, 0, width, height);
    return true;
}
