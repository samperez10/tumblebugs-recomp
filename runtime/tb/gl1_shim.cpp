#include "gl1_shim.h"
#include "../common/guest_arena.h"
#include "../common/win32_common.h"

#ifdef TB_ANDROID_APP
#include <GLES2/gl2.h>
#include <android/log.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace tb {

namespace {

// OpenGL 1.1 & ARB_multitexture constants
constexpr uint32_t kGL_POINTS          = 0x0000;
constexpr uint32_t kGL_LINES           = 0x0001;
constexpr uint32_t kGL_LINE_LOOP       = 0x0002;
constexpr uint32_t kGL_LINE_STRIP      = 0x0003;
constexpr uint32_t kGL_TRIANGLES       = 0x0004;
constexpr uint32_t kGL_TRIANGLE_STRIP  = 0x0005;
constexpr uint32_t kGL_TRIANGLE_FAN    = 0x0006;
constexpr uint32_t kGL_QUADS           = 0x0007;
constexpr uint32_t kGL_QUAD_STRIP      = 0x0008;
constexpr uint32_t kGL_POLYGON         = 0x0009;

constexpr uint32_t kGL_NEVER           = 0x0200;
constexpr uint32_t kGL_LESS            = 0x0201;
constexpr uint32_t kGL_EQUAL           = 0x0202;
constexpr uint32_t kGL_LEQUAL          = 0x0203;
constexpr uint32_t kGL_GREATER         = 0x0204;
constexpr uint32_t kGL_NOTEQUAL        = 0x0205;
constexpr uint32_t kGL_GEQUAL          = 0x0206;
constexpr uint32_t kGL_ALWAYS          = 0x0207;

constexpr uint32_t kGL_ZERO            = 0;
constexpr uint32_t kGL_ONE             = 1;
constexpr uint32_t kGL_SRC_COLOR       = 0x0300;
constexpr uint32_t kGL_ONE_MINUS_SRC_COLOR = 0x0301;
constexpr uint32_t kGL_SRC_ALPHA       = 0x0302;
constexpr uint32_t kGL_ONE_MINUS_SRC_ALPHA = 0x0303;
constexpr uint32_t kGL_DST_ALPHA       = 0x0304;
constexpr uint32_t kGL_ONE_MINUS_DST_ALPHA = 0x0305;
constexpr uint32_t kGL_DST_COLOR       = 0x0306;
constexpr uint32_t kGL_ONE_MINUS_DST_COLOR = 0x0307;

constexpr uint32_t kGL_CULL_FACE       = 0x0B44;
constexpr uint32_t kGL_LIGHTING        = 0x0B50;
constexpr uint32_t kGL_COLOR_MATERIAL  = 0x0B57;
constexpr uint32_t kGL_DEPTH_TEST      = 0x0B71;
constexpr uint32_t kGL_ALPHA_TEST      = 0x0BC0;
constexpr uint32_t kGL_BLEND           = 0x0BE2;
constexpr uint32_t kGL_SCISSOR_TEST    = 0x0C11;
constexpr uint32_t kGL_TEXTURE_2D      = 0x0DE1;
constexpr uint32_t kGL_NORMALIZE       = 0x0BA1;

constexpr uint32_t kGL_LIGHT0          = 0x4000;
constexpr uint32_t kGL_AMBIENT         = 0x1200;
constexpr uint32_t kGL_DIFFUSE         = 0x1201;
constexpr uint32_t kGL_SPECULAR        = 0x1202;
constexpr uint32_t kGL_POSITION        = 0x1203;
constexpr uint32_t kGL_CONSTANT_ATTEN  = 0x1207;
constexpr uint32_t kGL_LINEAR_ATTEN    = 0x1208;
constexpr uint32_t kGL_QUAD_ATTEN      = 0x1209;
constexpr uint32_t kGL_EMISSION        = 0x1600;
constexpr uint32_t kGL_SHININESS       = 0x1601;
constexpr uint32_t kGL_AMBIENT_AND_DIFFUSE = 0x1602;
constexpr uint32_t kGL_LIGHT_MODEL_AMBIENT = 0x0B53;

constexpr uint32_t kGL_MODELVIEW       = 0x1700;
constexpr uint32_t kGL_PROJECTION      = 0x1701;
constexpr uint32_t kGL_TEXTURE         = 0x1702;

constexpr uint32_t kGL_UNSIGNED_BYTE   = 0x1401;
constexpr uint32_t kGL_SHORT           = 0x1402;
constexpr uint32_t kGL_UNSIGNED_SHORT  = 0x1403;
constexpr uint32_t kGL_INT             = 0x1404;
constexpr uint32_t kGL_UNSIGNED_INT    = 0x1405;
constexpr uint32_t kGL_FLOAT           = 0x1406;

constexpr uint32_t kGL_VERTEX_ARRAY        = 0x8074;
constexpr uint32_t kGL_NORMAL_ARRAY        = 0x8075;
constexpr uint32_t kGL_COLOR_ARRAY         = 0x8076;
constexpr uint32_t kGL_TEXTURE_COORD_ARRAY = 0x8078;

constexpr uint32_t kGL_TEXTURE0_ARB    = 0x84C0;
constexpr uint32_t kGL_TEXTURE_ENV     = 0x2300;
constexpr uint32_t kGL_TEXTURE_ENV_MODE = 0x2200;
constexpr uint32_t kGL_MODULATE        = 0x2100;
constexpr uint32_t kGL_DECAL           = 0x2101;
constexpr uint32_t kGL_ADD             = 0x0104;
constexpr uint32_t kGL_REPLACE         = 0x1E01;
constexpr uint32_t kGL_COMBINE_ARB     = 0x8570;

constexpr uint32_t kGL_COLOR_BUFFER_BIT = 0x00004000;
constexpr uint32_t kGL_DEPTH_BUFFER_BIT = 0x00000100;

constexpr uint32_t kGL_ALPHA           = 0x1906;
constexpr uint32_t kGL_RGB             = 0x1907;
constexpr uint32_t kGL_RGBA            = 0x1908;
constexpr uint32_t kGL_LUMINANCE       = 0x1909;
constexpr uint32_t kGL_LUMINANCE_ALPHA = 0x190A;
constexpr uint32_t kGL_BGR_EXT         = 0x80E0;
constexpr uint32_t kGL_BGRA_EXT        = 0x80E1;

constexpr uint32_t kGL_TEXTURE_MAG_FILTER = 0x2800;
constexpr uint32_t kGL_TEXTURE_MIN_FILTER = 0x2801;
constexpr uint32_t kGL_TEXTURE_WRAP_S     = 0x2802;
constexpr uint32_t kGL_TEXTURE_WRAP_T     = 0x2803;
constexpr uint32_t kGL_CLAMP              = 0x2900;
constexpr uint32_t kGL_REPEAT             = 0x2901;
constexpr uint32_t kGL_CLAMP_TO_EDGE      = 0x812F;
constexpr uint32_t kGL_NEAREST            = 0x2600;
constexpr uint32_t kGL_LINEAR             = 0x2601;

inline float argF32(const CpuContext* ctx, uint32_t idx) {
    uint32_t u = w32_arg(ctx, idx);
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

struct Mat4 {
    float m[16];  // Column-major
    static Mat4 identity() {
        Mat4 r{};
        r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
        return r;
    }
};

Mat4 matMul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            r.m[col * 4 + row] =
                a.m[0 * 4 + row] * b.m[col * 4 + 0] +
                a.m[1 * 4 + row] * b.m[col * 4 + 1] +
                a.m[2 * 4 + row] * b.m[col * 4 + 2] +
                a.m[3 * 4 + row] * b.m[col * 4 + 3];
        }
    }
    return r;
}

void matTransformPoint(const Mat4& m, float x, float y, float z, float w,
                       float& ox, float& oy, float& oz, float& ow) {
    ox = m.m[0] * x + m.m[4] * y + m.m[8]  * z + m.m[12] * w;
    oy = m.m[1] * x + m.m[5] * y + m.m[9]  * z + m.m[13] * w;
    oz = m.m[2] * x + m.m[6] * y + m.m[10] * z + m.m[14] * w;
    ow = m.m[3] * x + m.m[7] * y + m.m[11] * z + m.m[15] * w;
}

void matTransformNormal(const Mat4& m, float nx, float ny, float nz,
                        float& ox, float& oy, float& oz) {
    ox = m.m[0] * nx + m.m[4] * ny + m.m[8]  * nz;
    oy = m.m[1] * nx + m.m[5] * ny + m.m[9]  * nz;
    oz = m.m[2] * nx + m.m[6] * ny + m.m[10] * nz;
    float len = std::sqrt(ox * ox + oy * oy + oz * oz);
    if (len > 1e-6f) { ox /= len; oy /= len; oz /= len; }
}

struct GlVertex {
    float x, y, z;
    float u0, v0;
    float u1, v1;
    float r, g, b, a;
};

struct Texture2D {
    int width = 0;
    int height = 0;
    uint32_t internalFormat = kGL_RGBA;
    std::vector<uint8_t> rgba;
    uint32_t minFilter = kGL_LINEAR;
    uint32_t magFilter = kGL_LINEAR;
    uint32_t wrapS = kGL_REPEAT;
    uint32_t wrapT = kGL_REPEAT;
#ifdef TB_ANDROID_APP
    GLuint glesId = 0;
    bool dirty = true;
#endif
};

struct ArrayPointer {
    bool enabled = false;
    int size = 0;
    uint32_t type = kGL_FLOAT;
    int stride = 0;
    uint32_t ptrVa = 0;
};

struct GlLight {
    bool enabled = false;
    float ambient[4]  = {0, 0, 0, 1};
    float diffuse[4]  = {0, 0, 0, 1};
    float specular[4] = {0, 0, 0, 1};
    float position[4] = {0, 0, 1, 0};  // Eye-space!
    float constAtten = 1.0f;
    float linAtten   = 0.0f;
    float quadAtten  = 0.0f;
};

struct TexUnit {
    bool enabled = false;
    uint32_t boundTex = 0;
    uint32_t envMode = kGL_MODULATE;
    std::vector<Mat4> texStack{Mat4::identity()};
    float curU = 0.0f, curV = 0.0f;
    ArrayPointer texCoordArr;
};

struct Gl1State {
    std::recursive_mutex mu;
    int logicalW = 1024;
    int logicalH = 768;
    int surfW = 0;
    int surfH = 0;
    bool aspectFill = false;
    int vpX = 0, vpY = 0, vpW = 1024, vpH = 768;

    uint32_t matrixMode = kGL_MODELVIEW;
    std::vector<Mat4> mvStack{Mat4::identity()};
    std::vector<Mat4> projStack{Mat4::identity()};

    int activeTexUnit = 0;
    int clientActiveTexUnit = 0;
    TexUnit units[2];

    bool blend = false;
    bool depthTest = false;
    bool alphaTest = false;
    bool cullFace = false;
    bool lighting = false;
    bool colorMaterial = false;
    bool depthMask = true;
    uint32_t colorMaterialMode = kGL_AMBIENT_AND_DIFFUSE;

    uint32_t blendSrc = kGL_ONE;
    uint32_t blendDst = kGL_ZERO;
    uint32_t depthFunc = kGL_LESS;
    uint32_t alphaFunc = kGL_ALWAYS;
    float alphaRef = 0.0f;
    uint32_t cullMode = 0x0405;  // GL_BACK

    float clearR = 0, clearG = 0, clearB = 0, clearA = 1;
    float curR = 1, curG = 1, curB = 1, curA = 1;
    float curNx = 0, curNy = 0, curNz = 1;

    // Fixed-function lighting & material state
    float lightModelAmbient[4] = {0.2f, 0.2f, 0.2f, 1.0f};
    float matAmbient[4]  = {0.2f, 0.2f, 0.2f, 1.0f};
    float matDiffuse[4]  = {0.8f, 0.8f, 0.8f, 1.0f};
    float matSpecular[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float matEmission[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float matShininess   = 0.0f;
    GlLight lights[8];

    // Vertex arrays
    ArrayPointer vertArr;
    ArrayPointer normArr;
    ArrayPointer colArr;

    // Textures
    uint32_t nextTexId = 1;
    std::unordered_map<uint32_t, Texture2D> textures;

    // Guest string cache for glGetString
    uint32_t strVendor = 0;
    uint32_t strRenderer = 0;
    uint32_t strVersion = 0;
    uint32_t strExtensions = 0;
    uint32_t strWglExt = 0;

    std::atomic<bool> hideCursor{false};

    // Host software framebuffer
    std::vector<uint8_t> colorBuf;
    std::vector<float> depthBuf;
    uint64_t drawCalls = 0;

#ifdef TB_ANDROID_APP
    bool glesReady = false;
    GLuint prog = 0;
    GLint aPos = 0, aUv0 = 1, aUv1 = 2, aCol = 3;
    GLint uMvp = -1, uUseTex0 = -1, uUseTex1 = -1, uTex0 = -1, uTex1 = -1;
    GLint uEnvMode0 = -1, uEnvMode1 = -1;
    GLint uAlphaTest = -1, uAlphaFunc = -1, uAlphaRef = -1;
    GLuint whiteTex = 0;
    std::vector<GLuint> pendingDeleteGlesIds;
    void (*swapCallback)() = nullptr;
#endif
};

Gl1State& gls() {
    static Gl1State g;
    return g;
}

std::vector<Mat4>& curStack() {
    auto& g = gls();
    if (g.matrixMode == kGL_PROJECTION) return g.projStack;
    if (g.matrixMode == kGL_TEXTURE) return g.units[g.activeTexUnit].texStack;
    return g.mvStack;
}

void computeLighting(const Gl1State& g, const Mat4& mv,
                     float px, float py, float pz,
                     float nx, float ny, float nz,
                     float cr, float cg, float cb, float ca,
                     float& outR, float& outG, float& outB, float& outA) {
    if (!g.lighting) {
        outR = cr; outG = cg; outB = cb; outA = ca;
        return;
    }

    float ambM[4] = {g.matAmbient[0], g.matAmbient[1], g.matAmbient[2], g.matAmbient[3]};
    float difM[4] = {g.matDiffuse[0], g.matDiffuse[1], g.matDiffuse[2], g.matDiffuse[3]};
    float emiM[4] = {g.matEmission[0], g.matEmission[1], g.matEmission[2], g.matEmission[3]};
    if (g.colorMaterial) {
        if (g.colorMaterialMode == kGL_AMBIENT || g.colorMaterialMode == kGL_AMBIENT_AND_DIFFUSE) {
            ambM[0] = cr; ambM[1] = cg; ambM[2] = cb; ambM[3] = ca;
        }
        if (g.colorMaterialMode == kGL_DIFFUSE || g.colorMaterialMode == kGL_AMBIENT_AND_DIFFUSE) {
            difM[0] = cr; difM[1] = cg; difM[2] = cb; difM[3] = ca;
        }
        if (g.colorMaterialMode == kGL_EMISSION) {
            emiM[0] = cr; emiM[1] = cg; emiM[2] = cb; emiM[3] = ca;
        }
    }

    float ex, ey, ez, ew;
    matTransformPoint(mv, px, py, pz, 1.0f, ex, ey, ez, ew);
    float enx, eny, enz;
    matTransformNormal(mv, nx, ny, nz, enx, eny, enz);

    float r = emiM[0] + g.lightModelAmbient[0] * ambM[0];
    float gr = emiM[1] + g.lightModelAmbient[1] * ambM[1];
    float b = emiM[2] + g.lightModelAmbient[2] * ambM[2];

    for (int i = 0; i < 8; ++i) {
        const auto& L = g.lights[i];
        if (!L.enabled) continue;
        float lx, ly, lz;
        float atten = 1.0f;
        if (L.position[3] == 0.0f) {
            lx = L.position[0]; ly = L.position[1]; lz = L.position[2];
            float len = std::sqrt(lx * lx + ly * ly + lz * lz);
            if (len > 1e-6f) { lx /= len; ly /= len; lz /= len; }
        } else {
            lx = L.position[0] - ex; ly = L.position[1] - ey; lz = L.position[2] - ez;
            float dist = std::sqrt(lx * lx + ly * ly + lz * lz);
            if (dist > 1e-6f) { lx /= dist; ly /= dist; lz /= dist; }
            float denom = L.constAtten + L.linAtten * dist + L.quadAtten * dist * dist;
            if (denom > 1e-6f) atten = 1.0f / denom;
        }
        float ndotl = std::max(0.0f, enx * lx + eny * ly + enz * lz);
        r  += atten * (L.ambient[0] * ambM[0] + ndotl * L.diffuse[0] * difM[0]);
        gr += atten * (L.ambient[1] * ambM[1] + ndotl * L.diffuse[1] * difM[1]);
        b  += atten * (L.ambient[2] * ambM[2] + ndotl * L.diffuse[2] * difM[2]);
    }

    outR = std::clamp(r, 0.0f, 1.0f);
    outG = std::clamp(gr, 0.0f, 1.0f);
    outB = std::clamp(b, 0.0f, 1.0f);
    outA = std::clamp(difM[3], 0.0f, 1.0f);
}

void convertToTriangles(uint32_t mode, const std::vector<GlVertex>& in, std::vector<GlVertex>& out) {
    out.clear();
    size_t n = in.size();
    if (mode == kGL_TRIANGLES) {
        size_t m = (n / 3) * 3;
        out.assign(in.begin(), in.begin() + m);
    } else if (mode == kGL_QUADS) {
        for (size_t i = 0; i + 3 < n; i += 4) {
            out.push_back(in[i + 0]); out.push_back(in[i + 1]); out.push_back(in[i + 2]);
            out.push_back(in[i + 0]); out.push_back(in[i + 2]); out.push_back(in[i + 3]);
        }
    } else if (mode == kGL_TRIANGLE_STRIP || mode == kGL_QUAD_STRIP) {
        if (mode == kGL_QUAD_STRIP) {
            for (size_t i = 0; i + 3 < n; i += 2) {
                out.push_back(in[i + 0]); out.push_back(in[i + 1]); out.push_back(in[i + 3]);
                out.push_back(in[i + 0]); out.push_back(in[i + 3]); out.push_back(in[i + 2]);
            }
        } else {
            for (size_t i = 0; i + 2 < n; ++i) {
                if (i & 1) {
                    out.push_back(in[i + 1]); out.push_back(in[i + 0]); out.push_back(in[i + 2]);
                } else {
                    out.push_back(in[i + 0]); out.push_back(in[i + 1]); out.push_back(in[i + 2]);
                }
            }
        }
    } else if (mode == kGL_TRIANGLE_FAN || mode == kGL_POLYGON) {
        for (size_t i = 1; i + 1 < n; ++i) {
            out.push_back(in[0]); out.push_back(in[i]); out.push_back(in[i + 1]);
        }
    }
}

void fetchVertex(const Gl1State& g, const uint8_t* mem, uint32_t idx, GlVertex& v) {
    float px = 0, py = 0, pz = 0;
    if (g.vertArr.enabled && g.vertArr.ptrVa) {
        int stride = g.vertArr.stride ? g.vertArr.stride : (g.vertArr.size * 4);
        uint32_t va = g.vertArr.ptrVa + idx * static_cast<uint32_t>(stride);
        if (g.vertArr.type == kGL_FLOAT) {
            px = mem_rd_f32(mem, va + 0);
            if (g.vertArr.size >= 2) py = mem_rd_f32(mem, va + 4);
            if (g.vertArr.size >= 3) pz = mem_rd_f32(mem, va + 8);
        }
    }

    float nx = g.curNx, ny = g.curNy, nz = g.curNz;
    if (g.normArr.enabled && g.normArr.ptrVa && g.normArr.type == kGL_FLOAT) {
        int stride = g.normArr.stride ? g.normArr.stride : 12;
        uint32_t va = g.normArr.ptrVa + idx * static_cast<uint32_t>(stride);
        nx = mem_rd_f32(mem, va + 0);
        ny = mem_rd_f32(mem, va + 4);
        nz = mem_rd_f32(mem, va + 8);
    }

    float cr = g.curR, cg = g.curG, cb = g.curB, ca = g.curA;
    if (g.colArr.enabled && g.colArr.ptrVa) {
        int elemSz = (g.colArr.type == kGL_UNSIGNED_BYTE) ? 1 : 4;
        int stride = g.colArr.stride ? g.colArr.stride : (g.colArr.size * elemSz);
        uint32_t va = g.colArr.ptrVa + idx * static_cast<uint32_t>(stride);
        if (g.colArr.type == kGL_UNSIGNED_BYTE) {
            cr = mem[va + 0] / 255.0f;
            cg = mem[va + 1] / 255.0f;
            cb = mem[va + 2] / 255.0f;
            ca = (g.colArr.size >= 4) ? (mem[va + 3] / 255.0f) : 1.0f;
        } else if (g.colArr.type == kGL_FLOAT) {
            cr = mem_rd_f32(mem, va + 0);
            cg = mem_rd_f32(mem, va + 4);
            cb = mem_rd_f32(mem, va + 8);
            ca = (g.colArr.size >= 4) ? mem_rd_f32(mem, va + 12) : 1.0f;
        }
    }

    float u0 = g.units[0].curU, v0 = g.units[0].curV;
    if (g.units[0].texCoordArr.enabled && g.units[0].texCoordArr.ptrVa) {
        const auto& ta = g.units[0].texCoordArr;
        int stride = ta.stride ? ta.stride : (ta.size * 4);
        uint32_t va = ta.ptrVa + idx * static_cast<uint32_t>(stride);
        u0 = mem_rd_f32(mem, va + 0);
        if (ta.size >= 2) v0 = mem_rd_f32(mem, va + 4);
    }
    float u1 = g.units[1].curU, v1 = g.units[1].curV;
    if (g.units[1].texCoordArr.enabled && g.units[1].texCoordArr.ptrVa) {
        const auto& ta = g.units[1].texCoordArr;
        int stride = ta.stride ? ta.stride : (ta.size * 4);
        uint32_t va = ta.ptrVa + idx * static_cast<uint32_t>(stride);
        u1 = mem_rd_f32(mem, va + 0);
        if (ta.size >= 2) v1 = mem_rd_f32(mem, va + 4);
    }

    // Apply texture matrices if non-identity
    float tu0, tv0, tz0, tw0;
    matTransformPoint(g.units[0].texStack.back(), u0, v0, 0.0f, 1.0f, tu0, tv0, tz0, tw0);
    float tu1, tv1, tz1, tw1;
    matTransformPoint(g.units[1].texStack.back(), u1, v1, 0.0f, 1.0f, tu1, tv1, tz1, tw1);

    v.x = px; v.y = py; v.z = pz;
    v.u0 = tu0; v.v0 = tv0;
    v.u1 = tu1; v.v1 = tv1;
    computeLighting(g, g.mvStack.back(), px, py, pz, nx, ny, nz, cr, cg, cb, ca, v.r, v.g, v.b, v.a);
}

#ifdef TB_ANDROID_APP

GLenum mapBlendFactor(uint32_t f) {
    switch (f) {
        case kGL_ZERO: return GL_ZERO;
        case kGL_ONE: return GL_ONE;
        case kGL_SRC_COLOR: return GL_SRC_COLOR;
        case kGL_ONE_MINUS_SRC_COLOR: return GL_ONE_MINUS_SRC_COLOR;
        case kGL_SRC_ALPHA: return GL_SRC_ALPHA;
        case kGL_ONE_MINUS_SRC_ALPHA: return GL_ONE_MINUS_SRC_ALPHA;
        case kGL_DST_ALPHA: return GL_DST_ALPHA;
        case kGL_ONE_MINUS_DST_ALPHA: return GL_ONE_MINUS_DST_ALPHA;
        case kGL_DST_COLOR: return GL_DST_COLOR;
        case kGL_ONE_MINUS_DST_COLOR: return GL_ONE_MINUS_DST_COLOR;
        default: return GL_ONE;
    }
}

GLenum mapDepthFunc(uint32_t f) {
    switch (f) {
        case kGL_NEVER: return GL_NEVER;
        case kGL_LESS: return GL_LESS;
        case kGL_EQUAL: return GL_EQUAL;
        case kGL_LEQUAL: return GL_LEQUAL;
        case kGL_GREATER: return GL_GREATER;
        case kGL_NOTEQUAL: return GL_NOTEQUAL;
        case kGL_GEQUAL: return GL_GEQUAL;
        default: return GL_ALWAYS;
    }
}

int mapEnvMode(uint32_t m) {
    if (m == kGL_REPLACE) return 1;
    if (m == kGL_ADD) return 2;
    return 0;  // GL_MODULATE / GL_COMBINE default
}

void syncGlesTexture(Texture2D& t) {
    if (t.width <= 0 || t.height <= 0 || t.rgba.empty()) return;
    if (t.glesId == 0) glGenTextures(1, &t.glesId);
    glBindTexture(GL_TEXTURE_2D, t.glesId);
    if (t.dirty) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t.width, t.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, t.rgba.data());
        t.dirty = false;
    }
    bool npot = ((t.width & (t.width - 1)) != 0) || ((t.height & (t.height - 1)) != 0);
    GLint wrapS = (npot || t.wrapS == kGL_CLAMP || t.wrapS == kGL_CLAMP_TO_EDGE) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    GLint wrapT = (npot || t.wrapT == kGL_CLAMP || t.wrapT == kGL_CLAMP_TO_EDGE) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    GLint minF = (t.minFilter == kGL_NEAREST) ? GL_NEAREST : GL_LINEAR;
    GLint magF = (t.magFilter == kGL_NEAREST) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapS);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minF);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, magF);
}

void drawTrianglesGles2(Gl1State& g, const std::vector<GlVertex>& tris) {
    if (!g.glesReady || tris.empty()) return;
    if (!g.pendingDeleteGlesIds.empty()) {
        glDeleteTextures(static_cast<GLsizei>(g.pendingDeleteGlesIds.size()), g.pendingDeleteGlesIds.data());
        g.pendingDeleteGlesIds.clear();
    }
    glUseProgram(g.prog);

    Mat4 mvp = matMul(g.projStack.back(), g.mvStack.back());
    glUniformMatrix4fv(g.uMvp, 1, GL_FALSE, mvp.m);

    // Viewport mapped onto Android surface (4:3 centered or edge-to-edge fill)
    float sx = static_cast<float>(g.surfW) / std::max(1, g.logicalW);
    float sy = static_cast<float>(g.surfH) / std::max(1, g.logicalH);
    glViewport(static_cast<GLint>(std::round(g.vpX * sx)),
               static_cast<GLint>(std::round(g.vpY * sy)),
               static_cast<GLsizei>(std::max(1.0f, std::round(g.vpW * sx))),
               static_cast<GLsizei>(std::max(1.0f, std::round(g.vpH * sy))));

    if (g.blend) {
        glEnable(GL_BLEND);
        glBlendFunc(mapBlendFactor(g.blendSrc), mapBlendFactor(g.blendDst));
    } else {
        glDisable(GL_BLEND);
    }
    if (g.depthTest) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(mapDepthFunc(g.depthFunc));
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(g.depthMask ? GL_TRUE : GL_FALSE);
    if (g.cullFace) {
        glEnable(GL_CULL_FACE);
        glCullFace(g.cullMode == 0x0404 ? GL_FRONT : GL_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }

    auto bindUnit = [&](int uIdx, GLint uUse, GLint uSamp, GLint uEnv) {
        glActiveTexture(uIdx == 0 ? GL_TEXTURE0 : GL_TEXTURE1);
        bool use = g.units[uIdx].enabled && g.units[uIdx].boundTex != 0;
        if (use) {
            auto it = g.textures.find(g.units[uIdx].boundTex);
            if (it != g.textures.end() && !it->second.rgba.empty()) {
                syncGlesTexture(it->second);
            } else {
                use = false;
            }
        }
        if (!use) glBindTexture(GL_TEXTURE_2D, g.whiteTex);
        glUniform1i(uUse, use ? 1 : 0);
        glUniform1i(uSamp, uIdx);
        glUniform1i(uEnv, mapEnvMode(g.units[uIdx].envMode));
    };
    bindUnit(0, g.uUseTex0, g.uTex0, g.uEnvMode0);
    bindUnit(1, g.uUseTex1, g.uTex1, g.uEnvMode1);

    glUniform1i(g.uAlphaTest, g.alphaTest ? 1 : 0);
    glUniform1i(g.uAlphaFunc, static_cast<int>(g.alphaFunc));
    glUniform1f(g.uAlphaRef, g.alphaRef);

    const GLsizei stride = sizeof(GlVertex);
    const auto* base = reinterpret_cast<const uint8_t*>(tris.data());
    if (g.aPos >= 0) {
        glEnableVertexAttribArray(static_cast<GLuint>(g.aPos));
        glVertexAttribPointer(static_cast<GLuint>(g.aPos), 3, GL_FLOAT, GL_FALSE, stride, base + offsetof(GlVertex, x));
    }
    if (g.aUv0 >= 0) {
        glEnableVertexAttribArray(static_cast<GLuint>(g.aUv0));
        glVertexAttribPointer(static_cast<GLuint>(g.aUv0), 2, GL_FLOAT, GL_FALSE, stride, base + offsetof(GlVertex, u0));
    }
    if (g.aUv1 >= 0) {
        glEnableVertexAttribArray(static_cast<GLuint>(g.aUv1));
        glVertexAttribPointer(static_cast<GLuint>(g.aUv1), 2, GL_FLOAT, GL_FALSE, stride, base + offsetof(GlVertex, u1));
    }
    if (g.aCol >= 0) {
        glEnableVertexAttribArray(static_cast<GLuint>(g.aCol));
        glVertexAttribPointer(static_cast<GLuint>(g.aCol), 4, GL_FLOAT, GL_FALSE, stride, base + offsetof(GlVertex, r));
    }

    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(tris.size()));
}

#else

void sampleTex(const Texture2D& t, float u, float v, float& r, float& g, float& b, float& a) {
    if (t.width <= 0 || t.height <= 0 || t.rgba.empty()) { r = g = b = a = 1.0f; return; }
    if (t.wrapS == kGL_REPEAT) u = u - std::floor(u); else u = std::clamp(u, 0.0f, 1.0f);
    if (t.wrapT == kGL_REPEAT) v = v - std::floor(v); else v = std::clamp(v, 0.0f, 1.0f);
    int tx = std::clamp(static_cast<int>(u * t.width), 0, t.width - 1);
    int ty = std::clamp(static_cast<int>(v * t.height), 0, t.height - 1);
    size_t idx = static_cast<size_t>(ty * t.width + tx) * 4u;
    r = t.rgba[idx + 0] / 255.0f;
    g = t.rgba[idx + 1] / 255.0f;
    b = t.rgba[idx + 2] / 255.0f;
    a = t.rgba[idx + 3] / 255.0f;
}

bool passAlphaTest(uint32_t fn, float a, float ref) {
    switch (fn) {
        case kGL_NEVER: return false;
        case kGL_LESS: return a < ref;
        case kGL_EQUAL: return std::fabs(a - ref) < 1e-4f;
        case kGL_LEQUAL: return a <= ref;
        case kGL_GREATER: return a > ref;
        case kGL_NOTEQUAL: return std::fabs(a - ref) >= 1e-4f;
        case kGL_GEQUAL: return a >= ref;
        default: return true;
    }
}

bool passDepthTest(uint32_t fn, float z, float cur) {
    switch (fn) {
        case kGL_NEVER: return false;
        case kGL_LESS: return z < cur;
        case kGL_EQUAL: return std::fabs(z - cur) < 1e-5f;
        case kGL_LEQUAL: return z <= cur;
        case kGL_GREATER: return z > cur;
        case kGL_NOTEQUAL: return std::fabs(z - cur) >= 1e-5f;
        case kGL_GEQUAL: return z >= cur;
        default: return true;
    }
}

void drawTrianglesSoftware(Gl1State& g, const std::vector<GlVertex>& tris) {
    if (tris.empty() || g.colorBuf.empty()) return;
    Mat4 mvp = matMul(g.projStack.back(), g.mvStack.back());
    const Texture2D* tex0 = nullptr;
    if (g.units[0].enabled && g.units[0].boundTex) {
        auto it = g.textures.find(g.units[0].boundTex);
        if (it != g.textures.end()) tex0 = &it->second;
    }
    const Texture2D* tex1 = nullptr;
    if (g.units[1].enabled && g.units[1].boundTex) {
        auto it = g.textures.find(g.units[1].boundTex);
        if (it != g.textures.end()) tex1 = &it->second;
    }

    const int fbW = g.logicalW, fbH = g.logicalH;
    for (size_t i = 0; i + 2 < tris.size(); i += 3) {
        float sx[3], sy[3], sz[3], invW[3];
        bool clipped = false;
        for (int k = 0; k < 3; ++k) {
            float cx, cy, cz, cw;
            matTransformPoint(mvp, tris[i + k].x, tris[i + k].y, tris[i + k].z, 1.0f, cx, cy, cz, cw);
            if (cw <= 1e-5f) { clipped = true; break; }
            invW[k] = 1.0f / cw;
            float nx = cx * invW[k];
            float ny = cy * invW[k];
            float nz = cz * invW[k];
            sx[k] = g.vpX + (nx * 0.5f + 0.5f) * g.vpW;
            sy[k] = static_cast<float>(fbH) - (g.vpY + (ny * 0.5f + 0.5f) * g.vpH);
            sz[k] = nz * 0.5f + 0.5f;
        }
        if (clipped) continue;

        float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (std::fabs(area) < 1e-4f) continue;

        int minX = std::max(0, static_cast<int>(std::floor(std::min({sx[0], sx[1], sx[2]}))));
        int maxX = std::min(fbW - 1, static_cast<int>(std::ceil(std::max({sx[0], sx[1], sx[2]}))));
        int minY = std::max(0, static_cast<int>(std::floor(std::min({sy[0], sy[1], sy[2]}))));
        int maxY = std::min(fbH - 1, static_cast<int>(std::ceil(std::max({sy[0], sy[1], sy[2]}))));
        float invArea = 1.0f / area;

        for (int y = minY; y <= maxY; ++y) {
            float py = y + 0.5f;
            for (int x = minX; x <= maxX; ++x) {
                float px = x + 0.5f;
                float w0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) * invArea;
                float w1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) * invArea;
                float w2 = 1.0f - w0 - w1;
                if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;

                float z = w0 * sz[0] + w1 * sz[1] + w2 * sz[2];
                size_t pIdx = static_cast<size_t>(y * fbW + x);
                if (g.depthTest && !passDepthTest(g.depthFunc, z, g.depthBuf[pIdx])) continue;

                float r = w0 * tris[i].r + w1 * tris[i + 1].r + w2 * tris[i + 2].r;
                float gr = w0 * tris[i].g + w1 * tris[i + 1].g + w2 * tris[i + 2].g;
                float b = w0 * tris[i].b + w1 * tris[i + 1].b + w2 * tris[i + 2].b;
                float a = w0 * tris[i].a + w1 * tris[i + 1].a + w2 * tris[i + 2].a;

                if (tex0) {
                    float u0 = w0 * tris[i].u0 + w1 * tris[i + 1].u0 + w2 * tris[i + 2].u0;
                    float v0 = w0 * tris[i].v0 + w1 * tris[i + 1].v0 + w2 * tris[i + 2].v0;
                    float tr, tg, tb, ta;
                    sampleTex(*tex0, u0, v0, tr, tg, tb, ta);
                    if (g.units[0].envMode == kGL_REPLACE) { r = tr; gr = tg; b = tb; a = ta; }
                    else if (g.units[0].envMode == kGL_ADD) { r += tr; gr += tg; b += tb; a *= ta; }
                    else { r *= tr; gr *= tg; b *= tb; a *= ta; }
                }
                if (tex1) {
                    float u1 = w0 * tris[i].u1 + w1 * tris[i + 1].u1 + w2 * tris[i + 2].u1;
                    float v1 = w0 * tris[i].v1 + w1 * tris[i + 1].v1 + w2 * tris[i + 2].v1;
                    float tr, tg, tb, ta;
                    sampleTex(*tex1, u1, v1, tr, tg, tb, ta);
                    if (g.units[1].envMode == kGL_REPLACE) { r = tr; gr = tg; b = tb; a = ta; }
                    else if (g.units[1].envMode == kGL_ADD) { r += tr; gr += tg; b += tb; a *= ta; }
                    else { r *= tr; gr *= tg; b *= tb; a *= ta; }
                }

                if (g.alphaTest && !passAlphaTest(g.alphaFunc, a, g.alphaRef)) continue;
                if (g.depthTest && g.depthMask) g.depthBuf[pIdx] = z;

                size_t cIdx = pIdx * 4u;
                if (g.blend) {
                    float dr = g.colorBuf[cIdx + 0] / 255.0f;
                    float dg = g.colorBuf[cIdx + 1] / 255.0f;
                    float db = g.colorBuf[cIdx + 2] / 255.0f;
                    auto evalFactor = [&](uint32_t f, float& fr, float& fg, float& fb) {
                        switch (f) {
                            case kGL_ZERO: fr = fg = fb = 0.0f; break;
                            case kGL_ONE: fr = fg = fb = 1.0f; break;
                            case kGL_SRC_COLOR: fr = r; fg = gr; fb = b; break;
                            case kGL_ONE_MINUS_SRC_COLOR: fr = 1.0f - r; fg = 1.0f - gr; fb = 1.0f - b; break;
                            case kGL_SRC_ALPHA: fr = fg = fb = a; break;
                            case kGL_ONE_MINUS_SRC_ALPHA: fr = fg = fb = 1.0f - a; break;
                            case kGL_DST_COLOR: fr = dr; fg = dg; fb = db; break;
                            case kGL_ONE_MINUS_DST_COLOR: fr = 1.0f - dr; fg = 1.0f - dg; fb = 1.0f - db; break;
                            case kGL_DST_ALPHA: fr = fg = fb = 1.0f; break;
                            case kGL_ONE_MINUS_DST_ALPHA: fr = fg = fb = 0.0f; break;
                            default: fr = fg = fb = 1.0f; break;
                        }
                    };
                    float sr, sg, sb, br, bg, bb;
                    evalFactor(g.blendSrc, sr, sg, sb);
                    evalFactor(g.blendDst, br, bg, bb);
                    r = r * sr + dr * br;
                    gr = gr * sg + dg * bg;
                    b = b * sb + db * bb;
                }
                g.colorBuf[cIdx + 0] = static_cast<uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f);
                g.colorBuf[cIdx + 1] = static_cast<uint8_t>(std::clamp(gr, 0.0f, 1.0f) * 255.0f);
                g.colorBuf[cIdx + 2] = static_cast<uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f);
                g.colorBuf[cIdx + 3] = 255u;
            }
        }
    }
}
#endif

void submitTriangles(Gl1State& g, const std::vector<GlVertex>& tris) {
    if (tris.empty()) return;
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    ++g.drawCalls;
#ifdef TB_ANDROID_APP
    drawTrianglesGles2(g, tris);
#else
    drawTrianglesSoftware(g, tris);
#endif
}

// ==================== OpenGL 1.1 & WGL Thunks (stdcall) ====================

void gl_wglCreateContext(CpuContext* ctx)     { w32_ret(ctx, 1, 0x77000001u); }
void gl_wglDeleteContext(CpuContext* ctx)     { w32_ret(ctx, 1, 1u); }
void gl_wglMakeCurrent(CpuContext* ctx)       { w32_ret(ctx, 2, 1u); }
void gl_wglSwapIntervalEXT(CpuContext* ctx)   { w32_ret(ctx, 1, 1u); }
void gl_wglGetSwapIntervalEXT(CpuContext* ctx){ w32_ret(ctx, 0, 1u); }
void gl_wglGetExtensionsStringARB(CpuContext* ctx) {
    auto& g = gls();
    if (!g.strWglExt) g.strWglExt = guestArena().allocStaticStringA("WGL_EXT_swap_control");
    w32_ret(ctx, 1, g.strWglExt);
}
void gl_wglGetProcAddress(CpuContext* ctx) {
    std::string sym = w32_read_cstr(ctx->mem, w32_arg(ctx, 0));
    w32_ret(ctx, 1, gl1ResolveProc(sym.c_str()));
}

void gl_glGetError(CpuContext* ctx) { w32_ret(ctx, 0, 0u); }
void gl_glGetString(CpuContext* ctx) {
    auto& g = gls();
    if (!g.strVendor) {
        g.strVendor = guestArena().allocStaticStringA("Wildfire/Tumblebugs ARM64");
        g.strRenderer = guestArena().allocStaticStringA("Tumblebugs GLES2 Hardware Renderer");
        g.strVersion = guestArena().allocStaticStringA("1.4 Tumblebugs");
        g.strExtensions = guestArena().allocStaticStringA(
            "GL_ARB_multitexture GL_ARB_texture_env_add GL_ARB_texture_env_combine GL_EXT_vertex_array");
    }
    uint32_t name = w32_arg(ctx, 0);
    uint32_t res = g.strVersion;
    if (name == 0x1F00) res = g.strVendor;
    else if (name == 0x1F01) res = g.strRenderer;
    else if (name == 0x1F02) res = g.strVersion;
    else if (name == 0x1F03) res = g.strExtensions;
    w32_ret(ctx, 1, res);
}

void gl_glGetIntegerv(CpuContext* ctx) {
    uint32_t pname = w32_arg(ctx, 0), dst = w32_arg(ctx, 1);
    if (dst) {
        int32_t val = 0;
        if (pname == 0x0D33) val = 2048;       // GL_MAX_TEXTURE_SIZE
        else if (pname == 0x84E2) val = 2;     // GL_MAX_TEXTURE_UNITS_ARB
        else if (pname == 0x0D31) val = 8;     // GL_MAX_LIGHTS
        else if (pname == 0x0BA2) {            // GL_VIEWPORT
            auto& g = gls();
            mem_wr32(ctx->mem, dst + 0, static_cast<uint32_t>(g.vpX));
            mem_wr32(ctx->mem, dst + 4, static_cast<uint32_t>(g.vpY));
            mem_wr32(ctx->mem, dst + 8, static_cast<uint32_t>(g.vpW));
            mem_wr32(ctx->mem, dst + 12, static_cast<uint32_t>(g.vpH));
            w32_ret(ctx, 2, 0u);
            return;
        }
        mem_wr32(ctx->mem, dst, static_cast<uint32_t>(val));
    }
    w32_ret(ctx, 2, 0u);
}

void gl_glGetFloatv(CpuContext* ctx) {
    uint32_t pname = w32_arg(ctx, 0), dst = w32_arg(ctx, 1);
    if (dst) {
        auto& g = gls();
        if (pname == 0x0BA6) {
            std::memcpy(ctx->mem + dst, g.mvStack.back().m, 64);
        } else if (pname == 0x0BA7) {
            std::memcpy(ctx->mem + dst, g.projStack.back().m, 64);
        } else {
            mem_wr_f32(ctx->mem, dst, 0.0f);
        }
    }
    w32_ret(ctx, 2, 0u);
}

void gl_glViewport(CpuContext* ctx) {
    auto& g = gls();
    g.vpX = static_cast<int>(w32_arg(ctx, 0));
    g.vpY = static_cast<int>(w32_arg(ctx, 1));
    g.vpW = static_cast<int>(w32_arg(ctx, 2));
    g.vpH = static_cast<int>(w32_arg(ctx, 3));
    w32_ret(ctx, 4, 0u);
}

void gl_glClearColor(CpuContext* ctx) {
    auto& g = gls();
    g.clearR = argF32(ctx, 0);
    g.clearG = argF32(ctx, 1);
    g.clearB = argF32(ctx, 2);
    g.clearA = argF32(ctx, 3);
    w32_ret(ctx, 4, 0u);
}

void gl_glClear(CpuContext* ctx) {
    auto& g = gls();
    uint32_t mask = w32_arg(ctx, 0);
#ifdef TB_ANDROID_APP
    if (g.glesReady) {
        glClearColor(g.clearR, g.clearG, g.clearB, g.clearA);
        glDepthMask(GL_TRUE);
        GLbitfield bits = 0;
        if (mask & kGL_COLOR_BUFFER_BIT) bits |= GL_COLOR_BUFFER_BIT;
        if (mask & kGL_DEPTH_BUFFER_BIT) bits |= GL_DEPTH_BUFFER_BIT;
        if (bits) glClear(bits);
        glDepthMask(g.depthMask ? GL_TRUE : GL_FALSE);
    }
#else
    if ((mask & kGL_COLOR_BUFFER_BIT) && !g.colorBuf.empty()) {
        uint8_t r = static_cast<uint8_t>(std::clamp(g.clearR, 0.0f, 1.0f) * 255.0f);
        uint8_t gr = static_cast<uint8_t>(std::clamp(g.clearG, 0.0f, 1.0f) * 255.0f);
        uint8_t b = static_cast<uint8_t>(std::clamp(g.clearB, 0.0f, 1.0f) * 255.0f);
        for (size_t i = 0; i < g.colorBuf.size(); i += 4) {
            g.colorBuf[i + 0] = r; g.colorBuf[i + 1] = gr; g.colorBuf[i + 2] = b; g.colorBuf[i + 3] = 255u;
        }
    }
    if ((mask & kGL_DEPTH_BUFFER_BIT) && !g.depthBuf.empty()) {
        std::fill(g.depthBuf.begin(), g.depthBuf.end(), 1.0f);
    }
#endif
    w32_ret(ctx, 1, 0u);
}

void setCap(uint32_t cap, bool on) {
    auto& g = gls();
    if (cap == kGL_TEXTURE_2D) g.units[g.activeTexUnit].enabled = on;
    else if (cap == kGL_BLEND) g.blend = on;
    else if (cap == kGL_DEPTH_TEST) g.depthTest = on;
    else if (cap == kGL_ALPHA_TEST) g.alphaTest = on;
    else if (cap == kGL_CULL_FACE) g.cullFace = on;
    else if (cap == kGL_LIGHTING) g.lighting = on;
    else if (cap == kGL_COLOR_MATERIAL) g.colorMaterial = on;
    else if (cap >= kGL_LIGHT0 && cap < kGL_LIGHT0 + 8) g.lights[cap - kGL_LIGHT0].enabled = on;
}

void gl_glEnable(CpuContext* ctx)  { setCap(w32_arg(ctx, 0), true);  w32_ret(ctx, 1, 0u); }
void gl_glDisable(CpuContext* ctx) { setCap(w32_arg(ctx, 0), false); w32_ret(ctx, 1, 0u); }

void gl_glBlendFunc(CpuContext* ctx) {
    gls().blendSrc = w32_arg(ctx, 0);
    gls().blendDst = w32_arg(ctx, 1);
    w32_ret(ctx, 2, 0u);
}
void gl_glAlphaFunc(CpuContext* ctx) {
    gls().alphaFunc = w32_arg(ctx, 0);
    gls().alphaRef = argF32(ctx, 1);
    w32_ret(ctx, 2, 0u);
}
void gl_glDepthFunc(CpuContext* ctx) { gls().depthFunc = w32_arg(ctx, 0); w32_ret(ctx, 1, 0u); }
void gl_glDepthMask(CpuContext* ctx) { gls().depthMask = (w32_arg(ctx, 0) != 0); w32_ret(ctx, 1, 0u); }
void gl_glCullFace(CpuContext* ctx)  { gls().cullMode = w32_arg(ctx, 0); w32_ret(ctx, 1, 0u); }
void gl_glColorMaterial(CpuContext* ctx) { gls().colorMaterialMode = w32_arg(ctx, 1); w32_ret(ctx, 2, 0u); }

// Matrix stack
void gl_glMatrixMode(CpuContext* ctx)   { gls().matrixMode = w32_arg(ctx, 0); w32_ret(ctx, 1, 0u); }
void gl_glLoadIdentity(CpuContext* ctx) { curStack().back() = Mat4::identity(); w32_ret(ctx, 0, 0u); }
void gl_glPushMatrix(CpuContext* ctx) {
    auto& st = curStack();
    if (st.size() < 64) st.push_back(st.back());
    w32_ret(ctx, 0, 0u);
}
void gl_glPopMatrix(CpuContext* ctx) {
    auto& st = curStack();
    if (st.size() > 1) st.pop_back();
    w32_ret(ctx, 0, 0u);
}
void gl_glLoadMatrixf(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    if (va) std::memcpy(curStack().back().m, ctx->mem + va, 64);
    w32_ret(ctx, 1, 0u);
}
void gl_glMultMatrixf(CpuContext* ctx) {
    uint32_t va = w32_arg(ctx, 0);
    if (va) {
        Mat4 b{};
        std::memcpy(b.m, ctx->mem + va, 64);
        curStack().back() = matMul(curStack().back(), b);
    }
    w32_ret(ctx, 1, 0u);
}

// Lighting & Materials
void gl_glLightf(CpuContext* ctx) {
    uint32_t lid = w32_arg(ctx, 0), pn = w32_arg(ctx, 1);
    float v = argF32(ctx, 2);
    if (lid >= kGL_LIGHT0 && lid < kGL_LIGHT0 + 8) {
        auto& L = gls().lights[lid - kGL_LIGHT0];
        if (pn == kGL_CONSTANT_ATTEN) L.constAtten = v;
        else if (pn == kGL_LINEAR_ATTEN) L.linAtten = v;
        else if (pn == kGL_QUAD_ATTEN) L.quadAtten = v;
    }
    w32_ret(ctx, 3, 0u);
}
void gl_glLightfv(CpuContext* ctx) {
    uint32_t lid = w32_arg(ctx, 0), pn = w32_arg(ctx, 1), va = w32_arg(ctx, 2);
    if (va && lid >= kGL_LIGHT0 && lid < kGL_LIGHT0 + 8) {
        auto& g = gls();
        auto& L = g.lights[lid - kGL_LIGHT0];
        float v[4];
        std::memcpy(v, ctx->mem + va, 16);
        if (pn == kGL_AMBIENT) std::memcpy(L.ambient, v, 16);
        else if (pn == kGL_DIFFUSE) std::memcpy(L.diffuse, v, 16);
        else if (pn == kGL_SPECULAR) std::memcpy(L.specular, v, 16);
        else if (pn == kGL_POSITION) {
            matTransformPoint(g.mvStack.back(), v[0], v[1], v[2], v[3],
                              L.position[0], L.position[1], L.position[2], L.position[3]);
        }
    }
    w32_ret(ctx, 3, 0u);
}
void gl_glLightModelf(CpuContext* ctx)  { w32_ret(ctx, 2, 0u); }
void gl_glLightModelfv(CpuContext* ctx) {
    uint32_t pn = w32_arg(ctx, 0), va = w32_arg(ctx, 1);
    if (va && pn == kGL_LIGHT_MODEL_AMBIENT) {
        std::memcpy(gls().lightModelAmbient, ctx->mem + va, 16);
    }
    w32_ret(ctx, 2, 0u);
}
void gl_glMaterialf(CpuContext* ctx) {
    if (w32_arg(ctx, 1) == kGL_SHININESS) gls().matShininess = argF32(ctx, 2);
    w32_ret(ctx, 3, 0u);
}
void gl_glMaterialfv(CpuContext* ctx) {
    uint32_t pn = w32_arg(ctx, 1), va = w32_arg(ctx, 2);
    if (va) {
        auto& g = gls();
        if (pn == kGL_AMBIENT) std::memcpy(g.matAmbient, ctx->mem + va, 16);
        else if (pn == kGL_DIFFUSE) std::memcpy(g.matDiffuse, ctx->mem + va, 16);
        else if (pn == kGL_AMBIENT_AND_DIFFUSE) {
            std::memcpy(g.matAmbient, ctx->mem + va, 16);
            std::memcpy(g.matDiffuse, ctx->mem + va, 16);
        } else if (pn == kGL_SPECULAR) std::memcpy(g.matSpecular, ctx->mem + va, 16);
        else if (pn == kGL_EMISSION) std::memcpy(g.matEmission, ctx->mem + va, 16);
    }
    w32_ret(ctx, 3, 0u);
}

// Textures & Multitexturing
void gl_glActiveTextureARB(CpuContext* ctx) {
    int unit = static_cast<int>(w32_arg(ctx, 0) - kGL_TEXTURE0_ARB);
    gls().activeTexUnit = std::clamp(unit, 0, 1);
    w32_ret(ctx, 1, 0u);
}
void gl_glClientActiveTextureARB(CpuContext* ctx) {
    int unit = static_cast<int>(w32_arg(ctx, 0) - kGL_TEXTURE0_ARB);
    gls().clientActiveTexUnit = std::clamp(unit, 0, 1);
    w32_ret(ctx, 1, 0u);
}
void gl_glGenTextures(CpuContext* ctx) {
    int32_t n = static_cast<int32_t>(w32_arg(ctx, 0));
    uint32_t outVa = w32_arg(ctx, 1);
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    for (int32_t i = 0; i < n; ++i) {
        uint32_t id = g.nextTexId++;
        g.textures[id] = Texture2D{};
        if (outVa) mem_wr32(ctx->mem, outVa + static_cast<uint32_t>(i * 4), id);
    }
    w32_ret(ctx, 2, 0u);
}
void gl_glDeleteTextures(CpuContext* ctx) {
    int32_t n = static_cast<int32_t>(w32_arg(ctx, 0));
    uint32_t inVa = w32_arg(ctx, 1);
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    for (int32_t i = 0; i < n && inVa; ++i) {
        uint32_t id = mem_rd32(ctx->mem, inVa + static_cast<uint32_t>(i * 4));
        auto it = g.textures.find(id);
        if (it != g.textures.end()) {
#ifdef TB_ANDROID_APP
            if (it->second.glesId) g.pendingDeleteGlesIds.push_back(it->second.glesId);
#endif
            g.textures.erase(it);
        }
    }
    w32_ret(ctx, 2, 0u);
}
void gl_glBindTexture(CpuContext* ctx) {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    g.units[g.activeTexUnit].boundTex = w32_arg(ctx, 1);
    w32_ret(ctx, 2, 0u);
}
void gl_glTexParameterf(CpuContext* ctx) {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    uint32_t pn = w32_arg(ctx, 1);
    uint32_t val = static_cast<uint32_t>(argF32(ctx, 2));
    auto it = g.textures.find(g.units[g.activeTexUnit].boundTex);
    if (it != g.textures.end()) {
        if (pn == kGL_TEXTURE_MIN_FILTER) it->second.minFilter = val;
        else if (pn == kGL_TEXTURE_MAG_FILTER) it->second.magFilter = val;
        else if (pn == kGL_TEXTURE_WRAP_S) it->second.wrapS = val;
        else if (pn == kGL_TEXTURE_WRAP_T) it->second.wrapT = val;
    }
    w32_ret(ctx, 3, 0u);
}
void gl_glTexParameteri(CpuContext* ctx) {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    uint32_t pn = w32_arg(ctx, 1);
    uint32_t val = w32_arg(ctx, 2);
    auto it = g.textures.find(g.units[g.activeTexUnit].boundTex);
    if (it != g.textures.end()) {
        if (pn == kGL_TEXTURE_MIN_FILTER) it->second.minFilter = val;
        else if (pn == kGL_TEXTURE_MAG_FILTER) it->second.magFilter = val;
        else if (pn == kGL_TEXTURE_WRAP_S) it->second.wrapS = val;
        else if (pn == kGL_TEXTURE_WRAP_T) it->second.wrapT = val;
    }
    w32_ret(ctx, 3, 0u);
}
void gl_glTexEnvf(CpuContext* ctx) {
    auto& g = gls();
    uint32_t pn = w32_arg(ctx, 1);
    uint32_t val = static_cast<uint32_t>(argF32(ctx, 2));
    if (pn == kGL_TEXTURE_ENV_MODE) g.units[g.activeTexUnit].envMode = val;
    w32_ret(ctx, 3, 0u);
}

void unpackPixelsToRgba(const uint8_t* src, int w, int h, uint32_t ifmt, uint32_t fmt, uint8_t* dstRgba) {
    const bool isIntensity = (ifmt >= 0x8049u && ifmt <= 0x804Du);
    const bool isRgbOnly = (ifmt == 3u || ifmt == kGL_RGB || ifmt == 0x8050u || ifmt == 0x8051u || ifmt == 0x8052u);
    const bool isAlphaOnly = (ifmt == kGL_ALPHA || (ifmt >= 0x803Bu && ifmt <= 0x803Eu));
    const bool isLumOnly = (ifmt == 1u || ifmt == kGL_LUMINANCE || (ifmt >= 0x803Fu && ifmt <= 0x8042u));
    int count = w * h;
    for (int i = 0; i < count; ++i) {
        uint8_t r = 255, g = 255, b = 255, a = 255;
        if (fmt == kGL_RGBA) {
            r = src[i * 4 + 0]; g = src[i * 4 + 1]; b = src[i * 4 + 2]; a = src[i * 4 + 3];
        } else if (fmt == kGL_BGRA_EXT) {
            b = src[i * 4 + 0]; g = src[i * 4 + 1]; r = src[i * 4 + 2]; a = src[i * 4 + 3];
        } else if (fmt == kGL_RGB) {
            r = src[i * 3 + 0]; g = src[i * 3 + 1]; b = src[i * 3 + 2];
        } else if (fmt == kGL_BGR_EXT) {
            b = src[i * 3 + 0]; g = src[i * 3 + 1]; r = src[i * 3 + 2];
        } else if (fmt == kGL_LUMINANCE_ALPHA) {
            r = g = b = src[i * 2 + 0]; a = src[i * 2 + 1];
        } else if (fmt == kGL_LUMINANCE) {
            r = g = b = src[i];
        } else if (fmt == kGL_ALPHA) {
            a = src[i];
        }
        if (isIntensity) {
            g = b = a = r;
        } else if (isAlphaOnly) {
            r = g = b = 255u;
        } else if (isLumOnly) {
            g = b = r;
            a = 255u;
        } else if (isRgbOnly) {
            a = 255u;
        }
        dstRgba[i * 4 + 0] = r; dstRgba[i * 4 + 1] = g;
        dstRgba[i * 4 + 2] = b; dstRgba[i * 4 + 3] = a;
    }
}

void gl_glTexImage2D(CpuContext* ctx) {
    int level = static_cast<int>(w32_arg(ctx, 1));
    uint32_t ifmt = w32_arg(ctx, 2);
    int w = static_cast<int>(w32_arg(ctx, 3));
    int h = static_cast<int>(w32_arg(ctx, 4));
    uint32_t fmt = w32_arg(ctx, 6);
    uint32_t pxVa = w32_arg(ctx, 8);
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    if (level == 0 && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
        auto& tex = g.textures[g.units[g.activeTexUnit].boundTex];
        tex.width = w;
        tex.height = h;
        tex.internalFormat = ifmt;
        tex.rgba.assign(static_cast<size_t>(w * h * 4), 255u);
        if (pxVa) unpackPixelsToRgba(ctx->mem + pxVa, w, h, ifmt, fmt, tex.rgba.data());
#ifdef TB_ANDROID_APP
        tex.dirty = true;
#endif
    }
    w32_ret(ctx, 9, 0u);
}

void gl_glTexSubImage2D(CpuContext* ctx) {
    int level = static_cast<int>(w32_arg(ctx, 1));
    int xoff = static_cast<int>(w32_arg(ctx, 2));
    int yoff = static_cast<int>(w32_arg(ctx, 3));
    int w = static_cast<int>(w32_arg(ctx, 4));
    int h = static_cast<int>(w32_arg(ctx, 5));
    uint32_t fmt = w32_arg(ctx, 6);
    uint32_t pxVa = w32_arg(ctx, 8);
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    auto it = g.textures.find(g.units[g.activeTexUnit].boundTex);
    if (level == 0 && it != g.textures.end() && pxVa && w > 0 && h > 0) {
        auto& tex = it->second;
        std::vector<uint8_t> tmp(static_cast<size_t>(w * h * 4));
        unpackPixelsToRgba(ctx->mem + pxVa, w, h, tex.internalFormat, fmt, tmp.data());
        for (int row = 0; row < h; ++row) {
            int dy = yoff + row;
            if (dy < 0 || dy >= tex.height) continue;
            for (int col = 0; col < w; ++col) {
                int dx = xoff + col;
                if (dx < 0 || dx >= tex.width) continue;
                std::memcpy(&tex.rgba[(dy * tex.width + dx) * 4], &tmp[(row * w + col) * 4], 4);
            }
        }
#ifdef TB_ANDROID_APP
        tex.dirty = true;
#endif
    }
    w32_ret(ctx, 9, 0u);
}

// Vertex Arrays
void gl_glEnableClientState(CpuContext* ctx) {
    auto& g = gls();
    uint32_t arr = w32_arg(ctx, 0);
    if (arr == kGL_VERTEX_ARRAY) g.vertArr.enabled = true;
    else if (arr == kGL_NORMAL_ARRAY) g.normArr.enabled = true;
    else if (arr == kGL_COLOR_ARRAY) g.colArr.enabled = true;
    else if (arr == kGL_TEXTURE_COORD_ARRAY) g.units[g.clientActiveTexUnit].texCoordArr.enabled = true;
    w32_ret(ctx, 1, 0u);
}
void gl_glDisableClientState(CpuContext* ctx) {
    auto& g = gls();
    uint32_t arr = w32_arg(ctx, 0);
    if (arr == kGL_VERTEX_ARRAY) g.vertArr.enabled = false;
    else if (arr == kGL_NORMAL_ARRAY) g.normArr.enabled = false;
    else if (arr == kGL_COLOR_ARRAY) g.colArr.enabled = false;
    else if (arr == kGL_TEXTURE_COORD_ARRAY) g.units[g.clientActiveTexUnit].texCoordArr.enabled = false;
    w32_ret(ctx, 1, 0u);
}
void gl_glVertexPointer(CpuContext* ctx) {
    auto& a = gls().vertArr;
    a.size = static_cast<int>(w32_arg(ctx, 0));
    a.type = w32_arg(ctx, 1);
    a.stride = static_cast<int>(w32_arg(ctx, 2));
    a.ptrVa = w32_arg(ctx, 3);
    w32_ret(ctx, 4, 0u);
}
void gl_glNormalPointer(CpuContext* ctx) {
    auto& a = gls().normArr;
    a.size = 3;
    a.type = w32_arg(ctx, 0);
    a.stride = static_cast<int>(w32_arg(ctx, 1));
    a.ptrVa = w32_arg(ctx, 2);
    w32_ret(ctx, 3, 0u);
}
void gl_glColorPointer(CpuContext* ctx) {
    auto& a = gls().colArr;
    a.size = static_cast<int>(w32_arg(ctx, 0));
    a.type = w32_arg(ctx, 1);
    a.stride = static_cast<int>(w32_arg(ctx, 2));
    a.ptrVa = w32_arg(ctx, 3);
    w32_ret(ctx, 4, 0u);
}
void gl_glTexCoordPointer(CpuContext* ctx) {
    auto& g = gls();
    auto& a = g.units[g.clientActiveTexUnit].texCoordArr;
    a.size = static_cast<int>(w32_arg(ctx, 0));
    a.type = w32_arg(ctx, 1);
    a.stride = static_cast<int>(w32_arg(ctx, 2));
    a.ptrVa = w32_arg(ctx, 3);
    w32_ret(ctx, 4, 0u);
}

void gl_glDrawArrays(CpuContext* ctx) {
    uint32_t mode = w32_arg(ctx, 0);
    int first = static_cast<int>(w32_arg(ctx, 1));
    int count = static_cast<int>(w32_arg(ctx, 2));
    auto& g = gls();
    if (count > 0 && count <= 65536 && g.vertArr.enabled) {
        std::vector<GlVertex> raw(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) fetchVertex(g, ctx->mem, static_cast<uint32_t>(first + i), raw[i]);
        std::vector<GlVertex> tris;
        convertToTriangles(mode, raw, tris);
        submitTriangles(g, tris);
    }
    w32_ret(ctx, 3, 0u);
}

void gl_glDrawElements(CpuContext* ctx) {
    uint32_t mode = w32_arg(ctx, 0);
    int count = static_cast<int>(w32_arg(ctx, 1));
    uint32_t type = w32_arg(ctx, 2);
    uint32_t idxVa = w32_arg(ctx, 3);
    auto& g = gls();
    if (count > 0 && count <= 65536 && idxVa && g.vertArr.enabled) {
        std::vector<GlVertex> raw(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            uint32_t vi = 0;
            if (type == kGL_UNSIGNED_SHORT) vi = mem_rd16(ctx->mem, idxVa + static_cast<uint32_t>(i * 2));
            else if (type == kGL_UNSIGNED_BYTE) vi = mem_rd8(ctx->mem, idxVa + static_cast<uint32_t>(i));
            else vi = mem_rd32(ctx->mem, idxVa + static_cast<uint32_t>(i * 4));
            fetchVertex(g, ctx->mem, vi, raw[i]);
        }
        std::vector<GlVertex> tris;
        convertToTriangles(mode, raw, tris);
        submitTriangles(g, tris);
    }
    w32_ret(ctx, 4, 0u);
}

void gl_glMultiTexCoord2fARB(CpuContext* ctx) {
    int unit = std::clamp(static_cast<int>(w32_arg(ctx, 0) - kGL_TEXTURE0_ARB), 0, 1);
    gls().units[unit].curU = argF32(ctx, 1);
    gls().units[unit].curV = argF32(ctx, 2);
    w32_ret(ctx, 3, 0u);
}

void gl_stub0(CpuContext* ctx) { w32_ret(ctx, 0, 0u); }
void gl_stub1(CpuContext* ctx) { w32_ret(ctx, 1, 0u); }
void gl_stub2(CpuContext* ctx) { w32_ret(ctx, 2, 0u); }
void gl_stub3(CpuContext* ctx) { w32_ret(ctx, 3, 0u); }
void gl_stub4(CpuContext* ctx) { w32_ret(ctx, 4, 0u); }

// Minimal stored-DEFLATE PNG writer (zero zlib dependency)
uint32_t crc32Bytes(const uint8_t* data, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (-(c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}
uint32_t adler32Bytes(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}
void pushBe32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((x >> 24) & 0xFF); v.push_back((x >> 16) & 0xFF);
    v.push_back((x >> 8) & 0xFF);  v.push_back(x & 0xFF);
}
void pushPngChunk(std::vector<uint8_t>& out, const char tag[4], const std::vector<uint8_t>& data) {
    pushBe32(out, static_cast<uint32_t>(data.size()));
    size_t start = out.size();
    out.insert(out.end(), tag, tag + 4);
    out.insert(out.end(), data.begin(), data.end());
    pushBe32(out, crc32Bytes(out.data() + start, out.size() - start));
}

}  // namespace

void gl1Init(int logicalWidth, int logicalHeight) {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    g.logicalW = logicalWidth;
    g.logicalH = logicalHeight;
    if (g.surfW <= 0) g.surfW = logicalWidth;
    if (g.surfH <= 0) g.surfH = logicalHeight;
    g.vpX = 0; g.vpY = 0; g.vpW = logicalWidth; g.vpH = logicalHeight;
    g.mvStack = {Mat4::identity()};
    g.projStack = {Mat4::identity()};
    g.units[0] = TexUnit{};
    g.units[1] = TexUnit{};
    g.lights[0].diffuse[0] = g.lights[0].diffuse[1] = g.lights[0].diffuse[2] = 1.0f;
    g.lights[0].specular[0] = g.lights[0].specular[1] = g.lights[0].specular[2] = 1.0f;
#ifndef TB_ANDROID_APP
    g.colorBuf.assign(static_cast<size_t>(logicalWidth * logicalHeight * 4), 0u);
    g.depthBuf.assign(static_cast<size_t>(logicalWidth * logicalHeight), 1.0f);
#endif
    g.drawCalls = 0;
}

void gl1ResizeSurface(int surfWidth, int surfHeight, bool aspectFill) {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    g.surfW = std::max(1, surfWidth);
    g.surfH = std::max(1, surfHeight);
    g.aspectFill = aspectFill;
}

void gl1Shutdown() {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
#ifdef TB_ANDROID_APP
    gl1DestroyGles2();
#endif
    g.textures.clear();
}

void gl1SetHideCursor(bool hide) {
    gls().hideCursor.store(hide, std::memory_order_release);
}

uint32_t gl1ResolveProc(const char* name) {
    if (!name || !*name) return 0;
    std::string s(name);
    auto& a = guestArena();
    static const std::unordered_map<std::string, ThunkFn> kProcs = {
        {"wglCreateContext", gl_wglCreateContext},
        {"wglDeleteContext", gl_wglDeleteContext},
        {"wglMakeCurrent", gl_wglMakeCurrent},
        {"wglGetProcAddress", gl_wglGetProcAddress},
        {"wglGetExtensionsStringARB", gl_wglGetExtensionsStringARB},
        {"wglSwapIntervalEXT", gl_wglSwapIntervalEXT},
        {"wglGetSwapIntervalEXT", gl_wglGetSwapIntervalEXT},
        {"glGetError", gl_glGetError},
        {"glGetString", gl_glGetString},
        {"glGetIntegerv", gl_glGetIntegerv},
        {"glGetFloatv", gl_glGetFloatv},
        {"glViewport", gl_glViewport},
        {"glClearColor", gl_glClearColor},
        {"glClear", gl_glClear},
        {"glEnable", gl_glEnable},
        {"glDisable", gl_glDisable},
        {"glBlendFunc", gl_glBlendFunc},
        {"glAlphaFunc", gl_glAlphaFunc},
        {"glDepthFunc", gl_glDepthFunc},
        {"glDepthMask", gl_glDepthMask},
        {"glCullFace", gl_glCullFace},
        {"glColorMaterial", gl_glColorMaterial},
        {"glMatrixMode", gl_glMatrixMode},
        {"glLoadIdentity", gl_glLoadIdentity},
        {"glPushMatrix", gl_glPushMatrix},
        {"glPopMatrix", gl_glPopMatrix},
        {"glLoadMatrixf", gl_glLoadMatrixf},
        {"glMultMatrixf", gl_glMultMatrixf},
        {"glLightf", gl_glLightf},
        {"glLightfv", gl_glLightfv},
        {"glLightModelf", gl_glLightModelf},
        {"glLightModelfv", gl_glLightModelfv},
        {"glMaterialf", gl_glMaterialf},
        {"glMaterialfv", gl_glMaterialfv},
        {"glActiveTextureARB", gl_glActiveTextureARB},
        {"glClientActiveTextureARB", gl_glClientActiveTextureARB},
        {"glGenTextures", gl_glGenTextures},
        {"glDeleteTextures", gl_glDeleteTextures},
        {"glBindTexture", gl_glBindTexture},
        {"glTexParameterf", gl_glTexParameterf},
        {"glTexParameteri", gl_glTexParameteri},
        {"glTexEnvf", gl_glTexEnvf},
        {"glTexImage2D", gl_glTexImage2D},
        {"glTexSubImage2D", gl_glTexSubImage2D},
        {"glEnableClientState", gl_glEnableClientState},
        {"glDisableClientState", gl_glDisableClientState},
        {"glVertexPointer", gl_glVertexPointer},
        {"glNormalPointer", gl_glNormalPointer},
        {"glColorPointer", gl_glColorPointer},
        {"glTexCoordPointer", gl_glTexCoordPointer},
        {"glDrawArrays", gl_glDrawArrays},
        {"glDrawElements", gl_glDrawElements},
        {"glMultiTexCoord2fARB", gl_glMultiTexCoord2fARB},
        {"glFlush", gl_stub0},
        {"glFinish", gl_stub0},
        {"glHint", gl_stub2},
        {"glShadeModel", gl_stub1},
        {"glFrontFace", gl_stub1},
        {"glPixelStorei", gl_stub2},
    };
    auto it = kProcs.find(s);
    if (it != kProcs.end()) {
        return a.registerThunk("gl:" + s, it->second);
    }
    return 0;  // Returning 0 tells OpenGLRenderAPI optional extensions (e.g. buffer_region) are unsupported
}

bool gl1SaveFramePpm(const std::string& path) {
    auto& g = gls();
    if (g.colorBuf.empty()) return false;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << "P6\n" << g.logicalW << " " << g.logicalH << "\n255\n";
    for (size_t i = 0; i < g.colorBuf.size(); i += 4) {
        f.write(reinterpret_cast<const char*>(&g.colorBuf[i]), 3);
    }
    return true;
}

bool gl1SaveFramePng(const std::string& path) {
    auto& g = gls();
    if (g.colorBuf.empty()) return false;
    const uint32_t w = static_cast<uint32_t>(g.logicalW);
    const uint32_t h = static_cast<uint32_t>(g.logicalH);
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (w * 4u + 1u));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        const uint8_t* row = &g.colorBuf[static_cast<size_t>(y) * w * 4u];
        raw.insert(raw.end(), row, row + w * 4u);
    }
    std::vector<uint8_t> zlibData;
    zlibData.push_back(0x78);
    zlibData.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        uint16_t blk = static_cast<uint16_t>(std::min<size_t>(65535u, raw.size() - pos));
        bool last = (pos + blk >= raw.size());
        zlibData.push_back(last ? 1 : 0);
        zlibData.push_back(blk & 0xFF);
        zlibData.push_back((blk >> 8) & 0xFF);
        uint16_t nblk = ~blk;
        zlibData.push_back(nblk & 0xFF);
        zlibData.push_back((nblk >> 8) & 0xFF);
        zlibData.insert(zlibData.end(), raw.begin() + pos, raw.begin() + pos + blk);
        pos += blk;
    }
    pushBe32(zlibData, adler32Bytes(raw.data(), raw.size()));

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    pushBe32(ihdr, w); pushBe32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    pushPngChunk(png, "IHDR", ihdr);
    pushPngChunk(png, "IDAT", zlibData);
    pushPngChunk(png, "IEND", {});
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return true;
}

uint32_t gl1NonBlackPixels() {
    auto& g = gls();
    uint32_t cnt = 0;
    for (size_t i = 0; i < g.colorBuf.size(); i += 4) {
        if (g.colorBuf[i] > 4 || g.colorBuf[i + 1] > 4 || g.colorBuf[i + 2] > 4) ++cnt;
    }
    return cnt;
}

uint64_t gl1DrawCallCount() { return gls().drawCalls; }
void gl1ResetFrameStats()   { gls().drawCalls = 0; }

#ifdef TB_ANDROID_APP
namespace {
GLuint compileGlShader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
        __android_log_print(ANDROID_LOG_ERROR, "Tumblebugs", "[GL1->GLES2] shader compile error: %s", log);
    }
    return s;
}
}  // namespace

void gl1InitGles2() {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    if (g.prog) { glDeleteProgram(g.prog); g.prog = 0; }
    if (g.whiteTex) { glDeleteTextures(1, &g.whiteTex); g.whiteTex = 0; }
    g.pendingDeleteGlesIds.clear();
    const char* vsSrc =
        "attribute vec3 a_pos;\n"
        "attribute vec2 a_uv0;\n"
        "attribute vec2 a_uv1;\n"
        "attribute vec4 a_col;\n"
        "uniform mat4 u_mvp;\n"
        "varying vec2 v_uv0;\n"
        "varying vec2 v_uv1;\n"
        "varying vec4 v_col;\n"
        "void main() {\n"
        "  v_uv0 = a_uv0;\n"
        "  v_uv1 = a_uv1;\n"
        "  v_col = a_col;\n"
        "  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
        "}\n";
    const char* fsSrc =
        "precision mediump float;\n"
        "varying vec2 v_uv0;\n"
        "varying vec2 v_uv1;\n"
        "varying vec4 v_col;\n"
        "uniform int u_useTex0;\n"
        "uniform int u_useTex1;\n"
        "uniform int u_envMode0;\n"
        "uniform int u_envMode1;\n"
        "uniform sampler2D u_tex0;\n"
        "uniform sampler2D u_tex1;\n"
        "uniform int u_alphaTest;\n"
        "uniform int u_alphaFunc;\n"
        "uniform float u_alphaRef;\n"
        "void main() {\n"
        "  vec4 c = v_col;\n"
        "  if (u_useTex0 == 1) {\n"
        "    vec4 t0 = texture2D(u_tex0, v_uv0);\n"
        "    if (u_envMode0 == 1) c = t0;\n"
        "    else if (u_envMode0 == 2) { c.rgb += t0.rgb; c.a *= t0.a; }\n"
        "    else c *= t0;\n"
        "  }\n"
        "  if (u_useTex1 == 1) {\n"
        "    vec4 t1 = texture2D(u_tex1, v_uv1);\n"
        "    if (u_envMode1 == 1) c = t1;\n"
        "    else if (u_envMode1 == 2) { c.rgb += t1.rgb; c.a *= t1.a; }\n"
        "    else c *= t1;\n"
        "  }\n"
        "  if (u_alphaTest == 1) {\n"
        "    bool pass = true;\n"
        "    if (u_alphaFunc == 512) pass = false;\n"
        "    else if (u_alphaFunc == 513) pass = (c.a < u_alphaRef);\n"
        "    else if (u_alphaFunc == 515) pass = (c.a <= u_alphaRef);\n"
        "    else if (u_alphaFunc == 516) pass = (c.a > u_alphaRef);\n"
        "    else if (u_alphaFunc == 518) pass = (c.a >= u_alphaRef);\n"
        "    if (!pass) discard;\n"
        "  }\n"
        "  gl_FragColor = c;\n"
        "}\n";

    GLuint vs = compileGlShader(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = compileGlShader(GL_FRAGMENT_SHADER, fsSrc);
    g.prog = glCreateProgram();
    glAttachShader(g.prog, vs);
    glAttachShader(g.prog, fs);
    glLinkProgram(g.prog);
    GLint linked = 0;
    glGetProgramiv(g.prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(g.prog, sizeof(log) - 1, nullptr, log);
        __android_log_print(ANDROID_LOG_ERROR, "Tumblebugs", "[GL1->GLES2] program link error: %s", log);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);

    g.aPos = glGetAttribLocation(g.prog, "a_pos");
    g.aUv0 = glGetAttribLocation(g.prog, "a_uv0");
    g.aUv1 = glGetAttribLocation(g.prog, "a_uv1");
    g.aCol = glGetAttribLocation(g.prog, "a_col");
    g.uMvp = glGetUniformLocation(g.prog, "u_mvp");
    g.uUseTex0 = glGetUniformLocation(g.prog, "u_useTex0");
    g.uUseTex1 = glGetUniformLocation(g.prog, "u_useTex1");
    g.uEnvMode0 = glGetUniformLocation(g.prog, "u_envMode0");
    g.uEnvMode1 = glGetUniformLocation(g.prog, "u_envMode1");
    g.uTex0 = glGetUniformLocation(g.prog, "u_tex0");
    g.uTex1 = glGetUniformLocation(g.prog, "u_tex1");
    g.uAlphaTest = glGetUniformLocation(g.prog, "u_alphaTest");
    g.uAlphaFunc = glGetUniformLocation(g.prog, "u_alphaFunc");
    g.uAlphaRef = glGetUniformLocation(g.prog, "u_alphaRef");

    glGenTextures(1, &g.whiteTex);
    glBindTexture(GL_TEXTURE_2D, g.whiteTex);
    uint8_t white[4] = {255, 255, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    // Re-upload any textures created prior to surface recreate
    for (auto& kv : g.textures) {
        kv.second.glesId = 0;
        kv.second.dirty = true;
    }
    g.glesReady = true;
}

void gl1DestroyGles2() {
    auto& g = gls();
    std::lock_guard<std::recursive_mutex> lk(g.mu);
    g.glesReady = false;
    g.prog = 0;
    g.whiteTex = 0;
    g.pendingDeleteGlesIds.clear();
    for (auto& kv : g.textures) {
        kv.second.glesId = 0;
        kv.second.dirty = true;
    }
}

void gl1SetSwapCallback(void (*fn)()) { gls().swapCallback = fn; }
#endif

}  // namespace tb
