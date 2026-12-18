// glprobe (#950): which OpenGL renderer CGL hands an app, and whether it draws.
//
//   glprobe [--frames N]
//
// Prints key=value lines:
//   renderer.<i>.*        every renderer CGLQueryRendererInfo lists for all displays (id, accelerated, online,
//                         display mask, video memory)
//   legacy.* / core.*     a context from the pixel format an NSOpenGLView-style app gets (legacy profile, no
//                         attributes), from an accelerated GL 4.1 core request, and (offline.*) from an
//                         accelerated request that allows offline renderers: CGL renderer id, accelerated,
//                         GL_RENDERER, GL_VENDOR, GL_VERSION
//   draw.*                in the legacy context: a 256x256 FBO cleared to blue with one red glBegin triangle,
//                         read back (centre red, corner blue), then N frames of the same draw with glFinish
//                         timing (draw.ms_per_frame)
//   flat.*                (#971) in the legacy context, glShadeModel(GL_FLAT): every primitive must show the colour
//                         of its provoking vertex. flat.<case>.<last|first>=pass|fail (right/all) for an indexed
//                         triangle strip (glDrawElements through shuffled vertices), an indexed triangle list,
//                         glBegin quads, a quad strip and a fan, indexed quads, and quads from a display list,
//                         under GL_LAST_VERTEX_CONVENTION (GL's default) and GL_FIRST_VERTEX_CONVENTION;
//                         flat.quads_follow is GL_QUADS_FOLLOW_PROVOKING_VERTEX_CONVENTION; flat.readback sums up
// Exit status: 0 when the legacy context runs on an accelerated renderer and the draws read back right,
// 1 when it lands on a software renderer, 2 when a context or a draw fails.
#define GL_SILENCE_DEPRECATION 1
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *str(GLenum name)
{
    const GLubyte *s = glGetString(name);
    return s ? (const char *)s : "(null)";
}

static void list_renderers(void)
{
    CGLRendererInfoObj info = NULL;
    GLint count = 0;
    CGLError e = CGLQueryRendererInfo(0xFFFFFFFF, &info, &count);
    printf("renderers.count=%d\nrenderers.error=%d\n", e ? 0 : count, e);
    for (GLint i = 0; !e && i < count; i++) {
        GLint id = 0, accel = 0, online = 0, mask = 0, vram = 0;
        CGLDescribeRenderer(info, i, kCGLRPRendererID, &id);
        CGLDescribeRenderer(info, i, kCGLRPAccelerated, &accel);
        CGLDescribeRenderer(info, i, kCGLRPOnline, &online);
        CGLDescribeRenderer(info, i, kCGLRPDisplayMask, &mask);
        CGLDescribeRenderer(info, i, kCGLRPVideoMemoryMegabytes, &vram);
        printf("renderer.%d.id=0x%08x\nrenderer.%d.accelerated=%d\nrenderer.%d.online=%d\n"
               "renderer.%d.display_mask=0x%08x\nrenderer.%d.vram_mb=%d\n",
               i, id, i, accel, i, online, i, mask, i, vram);
    }
    if (info) CGLDestroyRendererInfo(info);
}

// Makes a context current from attrs and prints its renderer under prefix. Returns the context or NULL.
static CGLContextObj open_context(const char *prefix, const CGLPixelFormatAttribute *attrs, GLint *accelerated)
{
    CGLPixelFormatObj pf = NULL;
    GLint n = 0;
    CGLError e = CGLChoosePixelFormat(attrs, &pf, &n);
    if (e || !pf) { printf("%s.error=choose %d (%s)\n", prefix, e, CGLErrorString(e)); return NULL; }
    CGLContextObj ctx = NULL;
    e = CGLCreateContext(pf, NULL, &ctx);
    CGLReleasePixelFormat(pf);
    if (e || !ctx) { printf("%s.error=create %d (%s)\n", prefix, e, CGLErrorString(e)); return NULL; }
    CGLSetCurrentContext(ctx);
    GLint id = 0, accel = 0;
    CGLGetParameter(ctx, kCGLCPCurrentRendererID, &id);
    CGLRendererInfoObj info = NULL;
    GLint count = 0;
    if (!CGLQueryRendererInfo(0xFFFFFFFF, &info, &count)) {
        for (GLint i = 0; i < count; i++) {
            GLint rid = 0;
            CGLDescribeRenderer(info, i, kCGLRPRendererID, &rid);
            if ((rid & kCGLRendererIDMatchingMask) == (id & kCGLRendererIDMatchingMask))
                CGLDescribeRenderer(info, i, kCGLRPAccelerated, &accel);
        }
        CGLDestroyRendererInfo(info);
    }
    printf("%s.renderer_id=0x%08x\n%s.accelerated=%d\n%s.GL_RENDERER=%s\n%s.GL_VENDOR=%s\n%s.GL_VERSION=%s\n",
           prefix, id, prefix, accel, prefix, str(GL_RENDERER), prefix, str(GL_VENDOR), prefix, str(GL_VERSION));
    if (accelerated) *accelerated = accel;
    return ctx;
}

static void draw_scene(void)
{
    glViewport(0, 0, 256, 256);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glColor3f(1, 0, 0);
    glBegin(GL_TRIANGLES);
    glVertex2f(-0.5f, -0.5f); glVertex2f(0.5f, -0.5f); glVertex2f(0.0f, 0.6f);
    glEnd();
}

// Returns 0 when the read-back is right.
static int draw_check(int frames)
{
    GLuint fbo = 0, rb = 0;
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glGenRenderbuffersEXT(1, &rb);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, rb);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, 256, 256);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, rb);
    GLenum status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
    if (status != GL_FRAMEBUFFER_COMPLETE_EXT) { printf("draw.error=fbo status 0x%x\n", status); return 2; }
    draw_scene();
    unsigned char centre[4] = {0}, corner[4] = {0};
    glReadPixels(128, 110, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, centre);
    glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
    GLenum err = glGetError();
    int ok = !err && centre[0] > 250 && centre[2] < 5 && corner[0] < 5 && corner[2] > 250;
    printf("draw.centre=%u,%u,%u,%u\ndraw.corner=%u,%u,%u,%u\ndraw.gl_error=0x%x\ndraw.readback=%s\n",
           centre[0], centre[1], centre[2], centre[3], corner[0], corner[1], corner[2], corner[3], err,
           ok ? "pass" : "fail");
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t t0 = mach_absolute_time();
    for (int i = 0; i < frames; i++) { draw_scene(); glFinish(); }
    double ms = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
    printf("draw.frames=%d\ndraw.ms_per_frame=%.3f\n", frames, frames ? ms / frames : 0.0);
    glDeleteRenderbuffersEXT(1, &rb);
    glDeleteFramebuffersEXT(1, &fbo);
    return ok ? 0 : 2;
}

// ---- #971: flat shading and the provoking vertex ----
// Seven bands of a 256x256 target, one primitive kind each. Every vertex has its own colour, so the colour read at a
// primitive's centre names the vertex the implementation took as provoking.
enum { FLAT_CASES = 7, FLAT_BAND = 32, FLAT_VERTS = 10 };
static const char *const flat_name[FLAT_CASES] = { "strip_indexed", "triangles_indexed", "quads", "quad_strip", "fan", "quads_indexed", "quads_list" };
static const GLubyte flat_colour[FLAT_VERTS][3] = { { 255, 0, 0 }, { 0, 255, 0 }, { 255, 255, 0 }, { 255, 0, 255 }, { 0, 255, 255 },
    { 255, 255, 255 }, { 128, 0, 0 }, { 0, 128, 0 }, { 128, 128, 0 }, { 128, 0, 128 } };
typedef struct { float x, y; int vertex; } flat_sample;   // window coordinates of a primitive's centre, and its provoking vertex

static void flat_vertex(const float (*v)[2], int i) { glColor3ubv(flat_colour[i]); glVertex2f(v[i][0], v[i][1]); }
// Draws case c into its band and lists where to read and which vertex each primitive must show.
static int flat_draw(int c, int first, int quads_follow, GLuint list, flat_sample *out)
{
    const float y0 = (float)(c * FLAT_BAND + 4), y1 = (float)(c * FLAT_BAND + FLAT_BAND - 4);
    float v[FLAT_VERTS][2]; int n = 0;
#define CENTRE3(a, b, cc, pv) (out[n++] = (flat_sample){ (v[a][0] + v[b][0] + v[cc][0]) / 3, (v[a][1] + v[b][1] + v[cc][1]) / 3, pv })
#define CENTRE4(a, b, cc, d, pv) (out[n++] = (flat_sample){ (v[a][0] + v[b][0] + v[cc][0] + v[d][0]) / 4, (v[a][1] + v[b][1] + v[cc][1] + v[d][1]) / 4, pv })
    if (c == 0 || c == 3) {            // a strip: bottom, top, bottom, top ... (5 columns)
        for (int j = 0; j < 5; j++) { v[2 * j][0] = v[2 * j + 1][0] = 8.0f + 60.0f * j; v[2 * j][1] = y0; v[2 * j + 1][1] = y1; }
    } else if (c == 4) {               // a fan: hub at the bottom left, the rim along the top
        v[0][0] = 8; v[0][1] = y0;
        for (int j = 1; j < FLAT_VERTS; j++) { v[j][0] = 8.0f + 30.0f * (j - 1); v[j][1] = y1; }
    } else if (c == 1) {               // three separate triangles (9 vertices)
        for (int t = 0; t < 3; t++) { const float x = 8.0f + 80.0f * t;
            v[3 * t][0] = x; v[3 * t][1] = y0; v[3 * t + 1][0] = x + 60; v[3 * t + 1][1] = y0; v[3 * t + 2][0] = x + 30; v[3 * t + 2][1] = y1; }
    } else {                           // two separate quads (8 vertices), counter-clockwise
        for (int q = 0; q < 2; q++) { const float x = 8.0f + 120.0f * q;
            v[4 * q][0] = x; v[4 * q][1] = y0; v[4 * q + 1][0] = x + 100; v[4 * q + 1][1] = y0;
            v[4 * q + 2][0] = x + 100; v[4 * q + 2][1] = y1; v[4 * q + 3][0] = x; v[4 * q + 3][1] = y1; }
    }
    const int qfirst = first && quads_follow;   // quads take the first vertex only when they follow the convention
    switch (c) {
    case 0: case 1: case 5: {          // glDrawElements: the vertices are stored shuffled and the indices undo it
        const int count = c == 0 ? 10 : c == 1 ? 9 : 8;
        float sv[FLAT_VERTS][2]; GLubyte sc[FLAT_VERTS][3]; GLushort idx[FLAT_VERTS];
        for (int i = 0; i < count; i++) { const int at = (i * 3 + 1) % count;   // 3 is coprime with 10, 8 and... 9 uses 2 below
            const int slot = count == 9 ? (i * 2 + 1) % 9 : at;
            sv[slot][0] = v[i][0]; sv[slot][1] = v[i][1]; memcpy(sc[slot], flat_colour[i], 3); idx[i] = (GLushort)slot; }
        glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, sv); glColorPointer(3, GL_UNSIGNED_BYTE, 0, sc);
        glDrawElements(c == 0 ? GL_TRIANGLE_STRIP : c == 1 ? GL_TRIANGLES : GL_QUADS, count, GL_UNSIGNED_SHORT, idx);
        glDisableClientState(GL_VERTEX_ARRAY); glDisableClientState(GL_COLOR_ARRAY);
        if (c == 0) for (int k = 0; k < 8; k++) CENTRE3(k, k + 1, k + 2, first ? k : k + 2);
        else if (c == 1) for (int t = 0; t < 3; t++) CENTRE3(3 * t, 3 * t + 1, 3 * t + 2, first ? 3 * t : 3 * t + 2);
        else for (int q = 0; q < 2; q++) CENTRE4(4 * q, 4 * q + 1, 4 * q + 2, 4 * q + 3, qfirst ? 4 * q : 4 * q + 3);
        break; }
    case 2: case 6:                    // glBegin(GL_QUADS), immediate and from a display list (Chess's pieces)
        if (c == 6) glNewList(list, GL_COMPILE);
        glBegin(GL_QUADS); for (int i = 0; i < 8; i++) flat_vertex(v, i); glEnd();
        if (c == 6) { glEndList(); glCallList(list); }
        for (int q = 0; q < 2; q++) CENTRE4(4 * q, 4 * q + 1, 4 * q + 2, 4 * q + 3, qfirst ? 4 * q : 4 * q + 3);
        break;
    case 3:
        glBegin(GL_QUAD_STRIP); for (int i = 0; i < 10; i++) flat_vertex(v, i); glEnd();
        for (int q = 0; q < 4; q++) CENTRE4(2 * q, 2 * q + 1, 2 * q + 2, 2 * q + 3, qfirst ? 2 * q : 2 * q + 3);
        break;
    case 4:
        glBegin(GL_TRIANGLE_FAN); for (int i = 0; i < FLAT_VERTS; i++) flat_vertex(v, i); glEnd();
        for (int k = 0; k < FLAT_VERTS - 2; k++) CENTRE3(0, k + 1, k + 2, first ? k + 1 : k + 2);
        break;
    }
#undef CENTRE3
#undef CENTRE4
    return n;
}
// Returns 0 when every primitive of every case shows its provoking vertex under both conventions.
static int flat_check(void)
{
    GLuint fbo = 0, rb = 0;
    glGenFramebuffersEXT(1, &fbo); glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glGenRenderbuffersEXT(1, &rb); glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, rb);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, 256, 256);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, rb);
    if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) { printf("flat.error=fbo\n"); return 2; }
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    const int have_pv = ext && strstr(ext, "GL_EXT_provoking_vertex") != NULL;
    GLboolean follow = GL_FALSE;
    if (have_pv) glGetBooleanv(GL_QUADS_FOLLOW_PROVOKING_VERTEX_CONVENTION_EXT, &follow);
    printf("flat.provoking_vertex_ext=%d\nflat.quads_follow=%d\n", have_pv, follow ? 1 : 0);
    static unsigned char px[256 * 256 * 4];
    GLuint list = glGenLists(1);
    int bad = 0;
    for (int first = 0; first <= have_pv; first++) {
        glViewport(0, 0, 256, 256);
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, 256, 0, 256, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
        glShadeModel(GL_FLAT);
        if (have_pv) glProvokingVertexEXT(first ? GL_FIRST_VERTEX_CONVENTION_EXT : GL_LAST_VERTEX_CONVENTION_EXT);
        flat_sample sm[FLAT_CASES][16]; int n[FLAT_CASES];
        for (int c = 0; c < FLAT_CASES; c++) n[c] = flat_draw(c, first, follow ? 1 : 0, list, sm[c]);
        glFinish();
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, px);
        const GLenum err = glGetError();
        for (int c = 0; c < FLAT_CASES; c++) {
            int right = 0;
            for (int k = 0; k < n[c]; k++) {
                const unsigned char *p = &px[((int)sm[c][k].y * 256 + (int)sm[c][k].x) * 4];
                const GLubyte *w = flat_colour[sm[c][k].vertex];
                const int ok = abs(p[0] - w[0]) <= 2 && abs(p[1] - w[1]) <= 2 && abs(p[2] - w[2]) <= 2;
                if (!ok) printf("flat.%s.%s.wrong.%d=%u,%u,%u want %u,%u,%u at %d,%d\n", flat_name[c], first ? "first" : "last", k,
                                p[0], p[1], p[2], w[0], w[1], w[2], (int)sm[c][k].x, (int)sm[c][k].y);
                right += ok;
            }
            printf("flat.%s.%s=%s (%d/%d)\n", flat_name[c], first ? "first" : "last", right == n[c] && !err ? "pass" : "fail", right, n[c]);
            bad += right != n[c];
        }
        if (err) { printf("flat.gl_error=0x%x\n", err); bad++; }
    }
    if (have_pv) glProvokingVertexEXT(GL_LAST_VERTEX_CONVENTION_EXT);
    glShadeModel(GL_SMOOTH);
    glDeleteLists(list, 1);
    glDeleteRenderbuffersEXT(1, &rb); glDeleteFramebuffersEXT(1, &fbo);
    printf("flat.readback=%s\n", bad ? "fail" : "pass");
    return bad ? 2 : 0;
}

int main(int argc, char **argv)
{
    int frames = 200;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else { fprintf(stderr, "usage: glprobe [--frames N]\n"); return 2; }
    }
    list_renderers();
    GLint accel = 0;
    const CGLPixelFormatAttribute core_attrs[] = {
        kCGLPFAAccelerated, kCGLPFANoRecovery,
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, 0};
    CGLContextObj core = open_context("core", core_attrs, NULL);
    if (core) { CGLSetCurrentContext(NULL); CGLDestroyContext(core); }
    // An accelerated renderer that no display names (display mask not matched) shows up only here.
    const CGLPixelFormatAttribute offline_attrs[] = {kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, 0};
    CGLContextObj offline = open_context("offline", offline_attrs, NULL);
    if (offline) { CGLSetCurrentContext(NULL); CGLDestroyContext(offline); }
    const CGLPixelFormatAttribute legacy_attrs[] = {0};
    CGLContextObj legacy = open_context("legacy", legacy_attrs, &accel);
    if (!legacy) return 2;
    int rc = draw_check(frames);
    const int flat = flat_check();
    if (!rc) rc = flat;
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(legacy);
    if (rc) return rc;
    return accel ? 0 : 1;
}
