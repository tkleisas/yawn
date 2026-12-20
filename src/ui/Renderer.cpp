#include "ui/Renderer.h"
#include "ui/GlCaps.h"
#include "util/Logger.h"
#include <cstddef>
#include <cstring>
#include <cmath>

namespace yawn {
namespace ui {

// No #version line and no layout() qualifiers — the version comes from
// GlCaps::glslVersionLine() at compile time (GLSL 3.30 or 1.40 for the
// GL 3.1 fallback path) and attribute locations are bound with
// glBindAttribLocation before linking. Keep the bodies in the common
// 1.40/3.30 subset.
static const char* kVertexShader = R"(
in vec2 aPos;
in vec2 aTexCoord;
in vec4 aColor;

uniform mat4 uProjection;

out vec2 vTexCoord;
out vec4 vColor;

void main() {
    gl_Position = uProjection * vec4(aPos, 0.0, 1.0);
    vTexCoord = aTexCoord;
    vColor = aColor;
}
)";

static const char* kFragmentShader = R"(
in vec2 vTexCoord;
in vec4 vColor;

uniform sampler2D uTexture;

out vec4 FragColor;

void main() {
    vec4 texColor = texture(uTexture, vTexCoord);
    FragColor = vColor * texColor;
}
)";

static const char* kSdfVertexShader = R"(
in vec2 aPos;
in vec2 aLocal;
in vec4 aParams;
in float aMode;
in vec4 aColor;
in vec4 aBorderColor;

uniform mat4 uProjection;

out vec2 vLocal;
out vec4 vParams;
out float vMode;
out vec4 vColor;
out vec4 vBorderColor;

void main() {
    gl_Position = uProjection * vec4(aPos, 0.0, 1.0);
    vLocal = aLocal;
    vParams = aParams;
    vMode = aMode;
    vColor = aColor;
    vBorderColor = aBorderColor;
}
)";

static const char* kSdfFragmentShader = R"(
in vec2 vLocal;
in vec4 vParams;
in float vMode;
in vec4 vColor;
in vec4 vBorderColor;

out vec4 FragColor;

void main() {
    if (vMode < 0.5) {
        // Mode 0: Rounded rectangle with optional crisp AA border
        vec2 halfSize = vParams.xy;
        float r = vParams.z;
        float borderT = vParams.w;
        vec2 q = abs(vLocal) - (halfSize - vec2(r));
        float d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
        float outerA = 1.0 - smoothstep(-0.5, 0.5, d);
        if (outerA <= 0.001) discard;
        if (borderT > 0.0) {
            float innerD = d + borderT;
            float borderMix = smoothstep(-0.5, 0.5, innerD);
            float fillA = vColor.a * (1.0 - borderMix);
            float bordA = vBorderColor.a * borderMix;
            float outA = fillA + bordA;
            vec3 outRgb = outA > 0.0001
                ? (vColor.rgb * fillA + vBorderColor.rgb * bordA) / outA
                : vec3(0.0);
            FragColor = vec4(outRgb, outA * outerA);
        } else {
            FragColor = vec4(vColor.rgb, vColor.a * outerA);
        }
    } else if (vMode < 1.5) {
        // Mode 1: Anti-aliased arc with rounded endcaps
        // vParams = (radius, halfThickness, midAngle, halfSweep)
        float ca = cos(-vParams.z);
        float sa = sin(-vParams.z);
        vec2 p = vec2(ca * vLocal.x - sa * vLocal.y,
                      sa * vLocal.x + ca * vLocal.y);
        p.y = abs(p.y);
        float scx = cos(vParams.w);
        float scy = sin(vParams.w);
        float d;
        if (p.x * scy < p.y * scx) {
            d = length(p - vParams.x * vec2(scx, scy)) - vParams.y;
        } else {
            d = abs(length(p) - vParams.x) - vParams.y;
        }
        float alpha = 1.0 - smoothstep(-0.5, 0.5, d);
        if (alpha <= 0.001) discard;
        FragColor = vec4(vColor.rgb, vColor.a * alpha);
    } else {
        // Mode 2: Anti-aliased line segment with rounded caps (capsule)
        // vParams = (halfLength, halfThickness, 0, 0)
        vec2 q = vec2(max(abs(vLocal.x) - vParams.x, 0.0), vLocal.y);
        float d = length(q) - vParams.y;
        float alpha = 1.0 - smoothstep(-0.5, 0.5, d);
        if (alpha <= 0.001) discard;
        FragColor = vec4(vColor.rgb, vColor.a * alpha);
    }
}
)";

static GLuint compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    const char* sources[2] = { GlCaps::glslVersionLine(), source };
    glShaderSource(shader, 2, sources, nullptr);
    glCompileShader(shader);

    GLint success;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOG_ERROR("UI", "Shader compile error: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

Renderer2D::~Renderer2D() {
    shutdown();
}

bool Renderer2D::init() {
    // Compile shaders
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (!vs || !fs) return false;

    m_shaderProgram = glCreateProgram();
    glAttachShader(m_shaderProgram, vs);
    glAttachShader(m_shaderProgram, fs);
    // Bind attribute locations pre-link (replaces layout() qualifiers,
    // which GLSL 1.40 lacks). Must match the glVertexAttribPointer
    // indices below.
    glBindAttribLocation(m_shaderProgram, 0, "aPos");
    glBindAttribLocation(m_shaderProgram, 1, "aTexCoord");
    glBindAttribLocation(m_shaderProgram, 2, "aColor");
    glLinkProgram(m_shaderProgram);

    GLint success;
    glGetProgramiv(m_shaderProgram, GL_LINK_STATUS, &success);
    if (!success) {
        char log[512];
        glGetProgramInfoLog(m_shaderProgram, sizeof(log), nullptr, log);
        LOG_ERROR("UI", "Shader link error: %s", log);
        return false;
    }
    glDeleteShader(vs);
    glDeleteShader(fs);

    m_locProjection = glGetUniformLocation(m_shaderProgram, "uProjection");
    m_locTexture = glGetUniformLocation(m_shaderProgram, "uTexture");

    // Create white 1x1 texture for solid-color rendering
    uint32_t white = 0xFFFFFFFF;
    glGenTextures(1, &m_whiteTexture);
    glBindTexture(GL_TEXTURE_2D, m_whiteTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    // Create VAO, VBO, EBO
    glGenVertexArrays(1, &m_vao);
    glGenBuffers(1, &m_vbo);
    glGenBuffers(1, &m_ebo);

    glBindVertexArray(m_vao);

    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferData(GL_ARRAY_BUFFER, kMaxVertices * sizeof(Vertex), nullptr, GL_DYNAMIC_DRAW);

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, kMaxIndices * sizeof(uint32_t), nullptr, GL_DYNAMIC_DRAW);

    // Position (vec2)
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, x));
    glEnableVertexAttribArray(0);

    // TexCoord (vec2)
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)offsetof(Vertex, u));
    glEnableVertexAttribArray(1);

    // Color (vec4 normalized)
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), (void*)offsetof(Vertex, r));
    glEnableVertexAttribArray(2);

    glBindVertexArray(0);

    m_vertices.reserve(kMaxVertices);
    m_indices.reserve(kMaxIndices);

    // Compile SDF anti-aliased shape shader
    GLuint sdfVs = compileShader(GL_VERTEX_SHADER, kSdfVertexShader);
    GLuint sdfFs = compileShader(GL_FRAGMENT_SHADER, kSdfFragmentShader);
    if (!sdfVs || !sdfFs) return false;

    m_sdfProgram = glCreateProgram();
    glAttachShader(m_sdfProgram, sdfVs);
    glAttachShader(m_sdfProgram, sdfFs);
    glBindAttribLocation(m_sdfProgram, 0, "aPos");
    glBindAttribLocation(m_sdfProgram, 1, "aLocal");
    glBindAttribLocation(m_sdfProgram, 2, "aParams");
    glBindAttribLocation(m_sdfProgram, 3, "aMode");
    glBindAttribLocation(m_sdfProgram, 4, "aColor");
    glBindAttribLocation(m_sdfProgram, 5, "aBorderColor");
    glLinkProgram(m_sdfProgram);

    glGetProgramiv(m_sdfProgram, GL_LINK_STATUS, &success);
    if (!success) {
        char log[512];
        glGetProgramInfoLog(m_sdfProgram, sizeof(log), nullptr, log);
        LOG_ERROR("UI", "SDF shader link error: %s", log);
        return false;
    }
    glDeleteShader(sdfVs);
    glDeleteShader(sdfFs);

    m_locSdfProjection = glGetUniformLocation(m_sdfProgram, "uProjection");

    glGenVertexArrays(1, &m_sdfVao);
    glGenBuffers(1, &m_sdfVbo);
    glGenBuffers(1, &m_sdfEbo);

    glBindVertexArray(m_sdfVao);
    glBindBuffer(GL_ARRAY_BUFFER, m_sdfVbo);
    glBufferData(GL_ARRAY_BUFFER, kMaxSdfVertices * sizeof(SdfVertex), nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_sdfEbo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, kMaxSdfIndices * sizeof(uint32_t), nullptr, GL_DYNAMIC_DRAW);

    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(SdfVertex), (void*)offsetof(SdfVertex, x));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(SdfVertex), (void*)offsetof(SdfVertex, lx));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(SdfVertex), (void*)offsetof(SdfVertex, p0));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(SdfVertex), (void*)offsetof(SdfVertex, mode));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SdfVertex), (void*)offsetof(SdfVertex, r));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(5, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(SdfVertex), (void*)offsetof(SdfVertex, br));
    glEnableVertexAttribArray(5);

    glBindVertexArray(0);

    m_sdfVertices.reserve(kMaxSdfVertices);
    m_sdfIndices.reserve(kMaxSdfIndices);

    return true;
}

void Renderer2D::shutdown() {
    if (m_vao) { glDeleteVertexArrays(1, &m_vao); m_vao = 0; }
    if (m_vbo) { glDeleteBuffers(1, &m_vbo); m_vbo = 0; }
    if (m_ebo) { glDeleteBuffers(1, &m_ebo); m_ebo = 0; }
    if (m_shaderProgram) { glDeleteProgram(m_shaderProgram); m_shaderProgram = 0; }
    if (m_whiteTexture) { glDeleteTextures(1, &m_whiteTexture); m_whiteTexture = 0; }
    if (m_sdfVao) { glDeleteVertexArrays(1, &m_sdfVao); m_sdfVao = 0; }
    if (m_sdfVbo) { glDeleteBuffers(1, &m_sdfVbo); m_sdfVbo = 0; }
    if (m_sdfEbo) { glDeleteBuffers(1, &m_sdfEbo); m_sdfEbo = 0; }
    if (m_sdfProgram) { glDeleteProgram(m_sdfProgram); m_sdfProgram = 0; }
}

void Renderer2D::beginFrame(int windowWidth, int windowHeight) {
    m_windowWidth = windowWidth;
    m_windowHeight = windowHeight;

    m_vertices.clear();
    m_indices.clear();
    m_sdfVertices.clear();
    m_sdfIndices.clear();
    m_currentTexture = m_whiteTexture;
    m_clipStack.clear();

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);

    // Orthographic projection (top-left origin)
    std::memset(m_proj, 0, sizeof(m_proj));
    m_proj[0] = 2.0f / windowWidth;
    m_proj[5] = -2.0f / windowHeight;
    m_proj[10] = -1.0f;
    m_proj[12] = -1.0f;
    m_proj[13] = 1.0f;
    m_proj[15] = 1.0f;

    glUseProgram(m_sdfProgram);
    glUniformMatrix4fv(m_locSdfProjection, 1, GL_FALSE, m_proj);

    glUseProgram(m_shaderProgram);
    glUniformMatrix4fv(m_locProjection, 1, GL_FALSE, m_proj);
    glUniform1i(m_locTexture, 0);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    glBindVertexArray(m_vao);
}

void Renderer2D::endFrame() {
    flush();
    flushSdf();
    glBindVertexArray(0);
    glUseProgram(0);
    glDisable(GL_SCISSOR_TEST);
}

void Renderer2D::flush() {
    if (m_vertices.empty()) return;

    glUseProgram(m_shaderProgram);
    glBindVertexArray(m_vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_currentTexture);

    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0,
        m_vertices.size() * sizeof(Vertex), m_vertices.data());

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ebo);
    glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0,
        m_indices.size() * sizeof(uint32_t), m_indices.data());

    glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(m_indices.size()),
                   GL_UNSIGNED_INT, nullptr);

    m_vertices.clear();
    m_indices.clear();
}

void Renderer2D::flushSdf() {
    if (m_sdfVertices.empty()) return;

    glUseProgram(m_sdfProgram);
    glBindVertexArray(m_sdfVao);

    glBindBuffer(GL_ARRAY_BUFFER, m_sdfVbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0,
        m_sdfVertices.size() * sizeof(SdfVertex), m_sdfVertices.data());

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_sdfEbo);
    glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0,
        m_sdfIndices.size() * sizeof(uint32_t), m_sdfIndices.data());

    glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(m_sdfIndices.size()),
                   GL_UNSIGNED_INT, nullptr);

    m_sdfVertices.clear();
    m_sdfIndices.clear();

    // Restore basic program/VAO state for subsequent calls
    glUseProgram(m_shaderProgram);
    glBindVertexArray(m_vao);
}

void Renderer2D::ensureBasicBatch() {
    if (!m_sdfVertices.empty()) flushSdf();
}

void Renderer2D::ensureSdfBatch() {
    if (!m_vertices.empty()) flush();
}

void Renderer2D::addQuad(float x0, float y0, float x1, float y1,
                          float u0, float v0, float u1, float v1,
                          Color color) {
    ensureBasicBatch();
    if (m_vertices.size() + 4 > kMaxVertices) {
        flush();
    }

    uint32_t base = static_cast<uint32_t>(m_vertices.size());

    m_vertices.push_back({x0, y0, u0, v0, color.r, color.g, color.b, color.a});
    m_vertices.push_back({x1, y0, u1, v0, color.r, color.g, color.b, color.a});
    m_vertices.push_back({x1, y1, u1, v1, color.r, color.g, color.b, color.a});
    m_vertices.push_back({x0, y1, u0, v1, color.r, color.g, color.b, color.a});

    m_indices.push_back(base + 0);
    m_indices.push_back(base + 1);
    m_indices.push_back(base + 2);
    m_indices.push_back(base + 0);
    m_indices.push_back(base + 2);
    m_indices.push_back(base + 3);
}

void Renderer2D::drawRect(float x, float y, float w, float h, Color color) {
    ensureBasicBatch();
    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    addQuad(x, y, x + w, y + h, 0, 0, 1, 1, color);
}

void Renderer2D::drawGradientRect(float x, float y, float w, float h,
                                  Color topColor, Color bottomColor) {
    ensureBasicBatch();
    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    if (m_vertices.size() + 4 > kMaxVertices) flush();
    uint32_t base = static_cast<uint32_t>(m_vertices.size());
    m_vertices.push_back({x,     y,     0, 0, topColor.r,    topColor.g,    topColor.b,    topColor.a});
    m_vertices.push_back({x + w, y,     1, 0, topColor.r,    topColor.g,    topColor.b,    topColor.a});
    m_vertices.push_back({x + w, y + h, 1, 1, bottomColor.r, bottomColor.g, bottomColor.b, bottomColor.a});
    m_vertices.push_back({x,     y + h, 0, 1, bottomColor.r, bottomColor.g, bottomColor.b, bottomColor.a});
    m_indices.push_back(base + 0);
    m_indices.push_back(base + 1);
    m_indices.push_back(base + 2);
    m_indices.push_back(base + 0);
    m_indices.push_back(base + 2);
    m_indices.push_back(base + 3);
}

void Renderer2D::drawRectOutline(float x, float y, float w, float h,
                                  Color color, float thickness) {
    float t = thickness;
    drawRect(x, y, w, t, color);               // top
    drawRect(x, y + h - t, w, t, color);       // bottom
    drawRect(x, y + t, t, h - 2 * t, color);   // left
    drawRect(x + w - t, y + t, t, h - 2 * t, color); // right
}

void Renderer2D::addTriVert(float x, float y, Color color) {
    ensureBasicBatch();
    if (m_vertices.size() + 1 > kMaxVertices) flush();
    m_vertices.push_back({x, y, 0.0f, 0.0f, color.r, color.g, color.b, color.a});
}

void Renderer2D::drawTriangle(float x0, float y0, float x1, float y1,
                               float x2, float y2, Color color) {
    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    if (m_vertices.size() + 3 > kMaxVertices) flush();
    uint32_t base = static_cast<uint32_t>(m_vertices.size());
    addTriVert(x0, y0, color);
    addTriVert(x1, y1, color);
    addTriVert(x2, y2, color);
    m_indices.push_back(base + 0);
    m_indices.push_back(base + 1);
    m_indices.push_back(base + 2);
}

void Renderer2D::drawFilledCircle(float cx, float cy, float radius,
                                   Color color, int segments) {
    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    if (segments < 6) segments = 6;
    if (m_vertices.size() + static_cast<size_t>(segments) + 1 > kMaxVertices) flush();
    uint32_t base = static_cast<uint32_t>(m_vertices.size());
    // Center vertex
    addTriVert(cx, cy, color);
    // Perimeter vertices
    for (int i = 0; i <= segments; ++i) {
        float angle = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        addTriVert(cx + radius * std::cos(angle), cy + radius * std::sin(angle), color);
    }
    // Fan triangles
    for (int i = 0; i < segments; ++i) {
        m_indices.push_back(base);
        m_indices.push_back(base + 1 + i);
        m_indices.push_back(base + 2 + i);
    }
}

void Renderer2D::drawPie(float cx, float cy, float radius, float startAngle,
                          float sweepAngle, Color color, int segments) {
    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    if (sweepAngle <= 0.0f || radius <= 0.0f) return;
    constexpr float kTwoPi = 2.0f * 3.14159265f;
    if (sweepAngle > kTwoPi) sweepAngle = kTwoPi;
    if (segments < 6) segments = 6;
    // Scale the wedge's segment count to its share of a full circle so
    // small slices stay cheap and full ones stay smooth (min 1).
    int segs = static_cast<int>(segments * (sweepAngle / kTwoPi) + 0.5f);
    if (segs < 1) segs = 1;
    if (m_vertices.size() + static_cast<size_t>(segs) + 2 > kMaxVertices) flush();
    uint32_t base = static_cast<uint32_t>(m_vertices.size());
    addTriVert(cx, cy, color);  // hub
    for (int i = 0; i <= segs; ++i) {
        float a = startAngle + sweepAngle * (static_cast<float>(i) /
                                             static_cast<float>(segs));
        addTriVert(cx + radius * std::cos(a), cy + radius * std::sin(a), color);
    }
    for (int i = 0; i < segs; ++i) {
        m_indices.push_back(base);
        m_indices.push_back(base + 1 + i);
        m_indices.push_back(base + 2 + i);
    }
}

void Renderer2D::drawRoundedRect(float x, float y, float w, float h,
                                  float radius, Color color, int cornerSegs) {
    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    if (radius <= 0 || cornerSegs < 1) { drawRect(x, y, w, h, color); return; }
    if (radius > w * 0.5f) radius = w * 0.5f;
    if (radius > h * 0.5f) radius = h * 0.5f;
    // Inner body (3 rects)
    drawRect(x + radius, y, w - 2 * radius, h, color);
    drawRect(x, y + radius, radius, h - 2 * radius, color);
    drawRect(x + w - radius, y + radius, radius, h - 2 * radius, color);
    // 4 corner fans
    float cx[4] = {x + radius, x + w - radius, x + w - radius, x + radius};
    float cy[4] = {y + radius, y + radius, y + h - radius, y + h - radius};
    float startAngle[4] = {3.14159265f, 1.5f * 3.14159265f, 0.0f, 0.5f * 3.14159265f};
    for (int c = 0; c < 4; ++c) {
        uint32_t base = static_cast<uint32_t>(m_vertices.size());
        addTriVert(cx[c], cy[c], color);
        for (int i = 0; i <= cornerSegs; ++i) {
            float angle = startAngle[c] + static_cast<float>(i) * 0.5f * 3.14159265f / static_cast<float>(cornerSegs);
            addTriVert(cx[c] + radius * std::cos(angle), cy[c] + radius * std::sin(angle), color);
        }
        for (int i = 0; i < cornerSegs; ++i) {
            m_indices.push_back(base);
            m_indices.push_back(base + 1 + i);
            m_indices.push_back(base + 2 + i);
        }
    }
}

void Renderer2D::drawLine(float x1, float y1, float x2, float y2,
                           Color color, float thickness) {
    ensureBasicBatch();
    float dx = x2 - x1;
    float dy = y2 - y1;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.01f) return;
    // Perpendicular unit vector
    float nx = -dy / len * thickness * 0.5f;
    float ny =  dx / len * thickness * 0.5f;

    if (m_currentTexture != m_whiteTexture) {
        flush();
        m_currentTexture = m_whiteTexture;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    if (m_vertices.size() + 4 > kMaxVertices) flush();

    uint32_t base = static_cast<uint32_t>(m_vertices.size());
    m_vertices.push_back({x1 + nx, y1 + ny, 0, 0, color.r, color.g, color.b, color.a});
    m_vertices.push_back({x1 - nx, y1 - ny, 0, 0, color.r, color.g, color.b, color.a});
    m_vertices.push_back({x2 - nx, y2 - ny, 0, 0, color.r, color.g, color.b, color.a});
    m_vertices.push_back({x2 + nx, y2 + ny, 0, 0, color.r, color.g, color.b, color.a});
    m_indices.push_back(base + 0);
    m_indices.push_back(base + 1);
    m_indices.push_back(base + 2);
    m_indices.push_back(base + 0);
    m_indices.push_back(base + 2);
    m_indices.push_back(base + 3);
}

void Renderer2D::drawTexturedQuad(float x, float y, float w, float h,
                                   float u0, float v0, float u1, float v1,
                                   Color color, GLuint textureId) {
    ensureBasicBatch();
    if (m_currentTexture != textureId) {
        flush();
        m_currentTexture = textureId;
        glBindTexture(GL_TEXTURE_2D, m_currentTexture);
    }
    addQuad(x, y, x + w, y + h, u0, v0, u1, v1, color);
}

// ─── GPU-antialiased SDF primitives ─────────────────────────────────

void Renderer2D::drawRoundedRectWithBorder(float x, float y, float w, float h,
                                            float radius, Color fillColor,
                                            Color borderColor, float borderThickness) {
    if (w <= 0.0f || h <= 0.0f) return;
    ensureSdfBatch();
    if (m_sdfVertices.size() + 4 > kMaxSdfVertices) flushSdf();

    const float halfW = w * 0.5f;
    const float halfH = h * 0.5f;
    float r = radius < 0.0f ? 0.0f : radius;
    if (r > halfW) r = halfW;
    if (r > halfH) r = halfH;

    const float cx = x + halfW;
    const float cy = y + halfH;
    const float pad = 1.0f;
    const float qx = halfW + pad;
    const float qy = halfH + pad;

    const uint32_t base = static_cast<uint32_t>(m_sdfVertices.size());
    auto push = [&](float lx, float ly) {
        m_sdfVertices.push_back({
            cx + lx, cy + ly, lx, ly,
            halfW, halfH, r, borderThickness, 0.0f,
            fillColor.r, fillColor.g, fillColor.b, fillColor.a,
            borderColor.r, borderColor.g, borderColor.b, borderColor.a
        });
    };
    push(-qx, -qy);
    push( qx, -qy);
    push( qx,  qy);
    push(-qx,  qy);
    m_sdfIndices.push_back(base + 0);
    m_sdfIndices.push_back(base + 1);
    m_sdfIndices.push_back(base + 2);
    m_sdfIndices.push_back(base + 0);
    m_sdfIndices.push_back(base + 2);
    m_sdfIndices.push_back(base + 3);
}

void Renderer2D::drawRoundedRectAA(float x, float y, float w, float h,
                                   float radius, Color fillColor) {
    drawRoundedRectWithBorder(x, y, w, h, radius, fillColor, Color{0, 0, 0, 0}, 0.0f);
}

void Renderer2D::drawRoundedRectOutlineAA(float x, float y, float w, float h,
                                          float radius, Color borderColor, float thickness) {
    drawRoundedRectWithBorder(x, y, w, h, radius, Color{0, 0, 0, 0}, borderColor, thickness);
}

void Renderer2D::drawCircleAA(float cx, float cy, float radius, Color fillColor) {
    if (radius <= 0.0f) return;
    drawRoundedRectWithBorder(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f,
                              radius, fillColor, Color{0, 0, 0, 0}, 0.0f);
}

void Renderer2D::drawCircleOutlineAA(float cx, float cy, float radius,
                                     Color color, float thickness) {
    if (radius <= 0.0f || thickness <= 0.0f) return;
    drawRoundedRectWithBorder(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f,
                              radius, Color{0, 0, 0, 0}, color, thickness);
}

void Renderer2D::drawArcAA(float cx, float cy, float radius, float startAngle,
                           float sweepAngle, float thickness, Color color) {
    if (radius <= 0.0f || thickness <= 0.0f) return;
    const float absSweep = std::abs(sweepAngle);
    if (absSweep < 1e-4f) return;

    ensureSdfBatch();
    if (m_sdfVertices.size() + 4 > kMaxSdfVertices) flushSdf();

    constexpr float kTwoPi = 2.0f * 3.14159265f;
    const float clampedSweep = absSweep > kTwoPi ? kTwoPi : absSweep;
    const float halfSweep = clampedSweep * 0.5f;
    const float midAngle  = startAngle + (sweepAngle >= 0.0f ? halfSweep : -halfSweep);
    const float halfThick = thickness * 0.5f;
    const float extent    = radius + halfThick + 1.5f;

    const uint32_t base = static_cast<uint32_t>(m_sdfVertices.size());
    auto push = [&](float lx, float ly) {
        m_sdfVertices.push_back({
            cx + lx, cy + ly, lx, ly,
            radius, halfThick, midAngle, halfSweep, 1.0f,
            color.r, color.g, color.b, color.a,
            0, 0, 0, 0
        });
    };
    push(-extent, -extent);
    push( extent, -extent);
    push( extent,  extent);
    push(-extent,  extent);
    m_sdfIndices.push_back(base + 0);
    m_sdfIndices.push_back(base + 1);
    m_sdfIndices.push_back(base + 2);
    m_sdfIndices.push_back(base + 0);
    m_sdfIndices.push_back(base + 2);
    m_sdfIndices.push_back(base + 3);
}

void Renderer2D::drawLineAA(float x1, float y1, float x2, float y2,
                            Color color, float thickness) {
    if (thickness <= 0.0f) return;
    const float dx = x2 - x1;
    const float dy = y2 - y1;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1e-4f) {
        drawCircleAA(x1, y1, thickness * 0.5f, color);
        return;
    }

    ensureSdfBatch();
    if (m_sdfVertices.size() + 4 > kMaxSdfVertices) flushSdf();

    const float ux = dx / len;
    const float uy = dy / len;
    const float nx = -uy;
    const float ny =  ux;
    const float mx = (x1 + x2) * 0.5f;
    const float my = (y1 + y2) * 0.5f;
    const float halfLen = len * 0.5f;
    const float halfThick = thickness * 0.5f;
    const float extL = halfLen + halfThick + 1.5f;
    const float extW = halfThick + 1.5f;

    const uint32_t base = static_cast<uint32_t>(m_sdfVertices.size());
    auto push = [&](float along, float perp) {
        const float sx = mx + ux * along + nx * perp;
        const float sy = my + uy * along + ny * perp;
        m_sdfVertices.push_back({
            sx, sy, along, perp,
            halfLen, halfThick, 0.0f, 0.0f, 2.0f,
            color.r, color.g, color.b, color.a,
            0, 0, 0, 0
        });
    };
    push(-extL, -extW);
    push( extL, -extW);
    push( extL,  extW);
    push(-extL,  extW);
    m_sdfIndices.push_back(base + 0);
    m_sdfIndices.push_back(base + 1);
    m_sdfIndices.push_back(base + 2);
    m_sdfIndices.push_back(base + 0);
    m_sdfIndices.push_back(base + 2);
    m_sdfIndices.push_back(base + 3);
}

void Renderer2D::drawWaveform(const float* samples, int sampleCount,
                               float x, float y, float w, float h,
                               Color color) {
    if (sampleCount <= 0 || w <= 0) return;

    float midY = y + h * 0.5f;
    float halfH = h * 0.5f;
    int numBars = static_cast<int>(w);
    if (numBars <= 0) numBars = 1;
    float barWidth = w / numBars;

    for (int i = 0; i < numBars; ++i) {
        int startSample = static_cast<int>((static_cast<int64_t>(i) * sampleCount) / numBars);
        int endSample   = static_cast<int>((static_cast<int64_t>(i + 1) * sampleCount) / numBars);
        if (endSample > sampleCount) endSample = sampleCount;

        float minVal = 0.0f, maxVal = 0.0f;
        for (int s = startSample; s < endSample; ++s) {
            float v = samples[s];
            if (v < minVal) minVal = v;
            if (v > maxVal) maxVal = v;
        }

        float top = midY - maxVal * halfH;
        float bot = midY - minVal * halfH;
        float barH = bot - top;
        if (barH < 0.5f) { top = midY - 0.25f; barH = 0.5f; }

        drawRect(x + i * barWidth, top, barWidth, barH, color);
    }
}

void Renderer2D::drawWaveformStereo(const float* ch0, const float* ch1,
                                     int sampleCount,
                                     float x, float y, float w, float h,
                                     Color color) {
    if (sampleCount <= 0 || w <= 0) return;
    float halfH = h * 0.5f;
    float sepY = y + halfH;
    // Top half = channel 0, bottom half = channel 1
    drawWaveform(ch0, sampleCount, x, y, w, halfH - 0.5f, color);
    drawRect(x, sepY - 0.5f, w, 1.0f, Color{50, 50, 55, 128});
    drawWaveform(ch1, sampleCount, x, sepY + 0.5f, w, halfH - 0.5f, color);
}

void Renderer2D::pushClip(float x, float y, float w, float h) {
    flush();
    flushSdf();
    m_clipStack.push_back({x, y, w, h});
    glEnable(GL_SCISSOR_TEST);
    glScissor(static_cast<int>(x),
              m_windowHeight - static_cast<int>(y + h),
              static_cast<int>(w),
              static_cast<int>(h));
}

void Renderer2D::popClip() {
    flush();
    flushSdf();
    if (!m_clipStack.empty()) {
        m_clipStack.pop_back();
    }
    if (m_clipStack.empty()) {
        glDisable(GL_SCISSOR_TEST);
    } else {
        auto& c = m_clipStack.back();
        glScissor(static_cast<int>(c.x),
                  m_windowHeight - static_cast<int>(c.y + c.h),
                  static_cast<int>(c.w),
                  static_cast<int>(c.h));
    }
}

} // namespace ui
} // namespace yawn
