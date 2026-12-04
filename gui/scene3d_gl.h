// Draws the 3D scene (scene3d.h) with OpenGL 3.3 core or OpenGL ES 3: every box an instance of a
// unit shape (a cube, a cylinder, a coil), placed, coloured and lit by the shaders below.  The 3D
// view draws with it into its widget; the virtual webcam (camera.h) into a framebuffer off the
// screen.  init() and drop() with the context current.
#pragma once
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include "scene3d.h"

class SceneGl : public Scene3D::Painter, protected QOpenGLExtraFunctions
{
public:
    using Boxes = Scene3D::Boxes;
    using Mesh = Scene3D::Mesh;
    static constexpr int STRIDE = Scene3D::STRIDE;

    // Makes the shaders and the shapes in the current context; false (said) if it cannot.
    bool init(bool gles)
    {
        initializeOpenGLFunctions();
        // everything is drawn as boxes: from a to b, so wide, so high, hanging below the line a-b
        static const char *vs = R"(
layout(location=0) in vec3 corner;      // of a unit cube: x along (0..1), y across (-.5...5), z down (0..-1)
layout(location=1) in vec3 normal;
layout(location=2) in vec3 a;
layout(location=3) in vec3 b;
layout(location=4) in vec2 wh;
layout(location=5) in vec4 colour;      // a = layer number, or -1 for the machine
uniform mat4 view; uniform vec3 shift; uniform float cut, now, byheight, zmax;
out vec3 vn; out vec4 vc; out vec3 vp;
vec3 hue(float h) { return clamp(abs(fract(h + vec3(0., 2./3., 1./3.)) * 6. - 3.) - 1., 0., 1.); }
void main() {
  vec3 d = b - a; float len = length(d);
  vec3 along = len > 1e-6 ? d / len : vec3(1., 0., 0.);
  vec3 up = abs(along.z) > 0.99 ? vec3(0., 1., 0.) : vec3(0., 0., 1.);
  vec3 side = normalize(cross(up, along)); up = cross(along, side);
  float grow = colour.a >= 0. ? wh.x * 0.5 : 0.;            // strands overlap at their ends
  vec3 p = a + along * (corner.x * (len + 2. * grow) - grow) + side * corner.y * wh.x + up * corner.z * wh.y + shift;
  vn = along * normal.x + side * normal.y + up * normal.z; vp = p;
  vec3 c = colour.rgb;
  if (colour.a >= 0.) {
    if (byheight > 0.5) c = mix(vec3(.2), hue(0.66 - 0.66 * clamp((a.z) / max(zmax, 0.4), 0., 1.)), 0.85);
    else if (colour.a == now) c = mix(c, vec3(1.), 0.3);                              // the layer being printed
    else c = mix(c, c * 0.82, mod(colour.a, 2.));                                     // layers told apart
  }
  vc = vec4(c, 1.);
  gl_Position = (colour.a >= 0. && colour.a > cut) ? vec4(2., 2., 2., 1.) : view * vec4(p, 1.);
})";
        static const char *fs = R"(
in vec3 vn; in vec4 vc; in vec3 vp; out vec4 o; uniform vec3 eye; uniform float alpha;
void main() {
  vec3 n = normalize(vn), l1 = normalize(vec3(0.35, -0.5, 0.8)), l2 = normalize(vec3(-0.6, 0.4, 0.3));
  float d = 0.36 + 0.52 * max(dot(n, l1), 0.) + 0.2 * max(dot(n, l2), 0.);
  float s = pow(max(dot(reflect(-l1, n), normalize(eye - vp)), 0.), 24.) * 0.18;
  o = vec4(vc.rgb * d + s, alpha);
})";
        // the same text serves OpenGL 3.3 and OpenGL ES 3 (ANGLE, where Windows has no OpenGL)
        const QByteArray head = gles ? "#version 300 es\nprecision highp float;\n" : "#version 330 core\n";
        prog = new QOpenGLShaderProgram;
        ok = prog->addShaderFromSourceCode(QOpenGLShader::Vertex, head + vs)
             && prog->addShaderFromSourceCode(QOpenGLShader::Fragment, head + fs) && prog->link();
        if (!ok) {
            qWarning("SceneGl: %s", qPrintable(prog->log()));
            return false;
        }
        std::vector<quint16> idx;
        for (int m = 0; m < Scene3D::MESHES; m++) {
            const std::vector<float> v = Scene3D::meshVertices(Mesh(m), idx);
            meshData(Mesh(m), v, idx);
        }
        return true;
    }
    bool ready() const { return ok; }

    // Forgets what is on the graphics card (the scene's boxes keep their data).
    void drop(Scene3D &scene)
    {
        for (Boxes *b : scene.allBoxes()) {
            if (b->buf)
                glDeleteBuffers(1, &b->buf);
            if (b->vao)
                glDeleteVertexArrays(1, &b->vao);
            b->buf = b->vao = 0;
            b->cap = b->sent = 0;
        }
        for (GLuint *ms : {meshBuf, meshIdx})
            for (int k = 0; k < Scene3D::MESHES; k++) {
                if (ms[k])
                    glDeleteBuffers(1, &ms[k]);
                ms[k] = 0;
            }
        delete prog;
        prog = nullptr;
        ok = false;
    }

    // The background alone (no shaders: nothing else can be drawn).
    void clear()
    {
        glClearColor(0.078f, 0.086f, 0.102f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    void finish() { glFinish(); }

    void begin(const QMatrix4x4 &view, const QVector3D &eye, bool byHeight, float zmax, float now, float cut) override
    {
        clear();
        glEnable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        // every box is closed and its faces wound counter-clockwise from outside (the unit cube's,
        // turned by a right-handed frame): the faces turned away need not be drawn
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);
        prog->bind();
        prog->setUniformValue("view", view);
        prog->setUniformValue("eye", eye);
        prog->setUniformValue("byheight", byHeight ? 1.f : 0.f);
        prog->setUniformValue("zmax", zmax);
        prog->setUniformValue("now", now);
        prog->setUniformValue("cut", cut);
        prog->setUniformValue("alpha", 1.f);
    }
    void shift(const QVector3D &by) override { prog->setUniformValue("shift", by); }
    void faint(bool on) override
    {
        if (on) {
            // over what is solid: they hide nothing (no depth written), and the picture's own alpha stays as it was
            prog->setUniformValue("alpha", 0.16f);
            glEnable(GL_BLEND);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            glDepthMask(GL_FALSE);
        } else {
            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
            prog->setUniformValue("alpha", 1.f);
        }
    }
    // Sends the boxes the card does not have yet, and draws them all, or the first `upTo`; of
    // their shape all of it, or its first `verts` corners (a coil laid so far).
    void draw(Boxes &b, size_t upTo = size_t(-1), int verts = -1) override
    {
        size_t n = b.count();
        if (!n || !upTo || !verts || !meshBuf[b.mesh])
            return;
        if (!b.vao) {
            glGenVertexArrays(1, &b.vao);
            glGenBuffers(1, &b.buf);
            glBindVertexArray(b.vao);
            glBindBuffer(GL_ARRAY_BUFFER, meshBuf[b.mesh]);
            if (meshIdx[b.mesh])
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, meshIdx[b.mesh]);     // (kept by the vertex array)
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, nullptr);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<void *>(12));
            glBindBuffer(GL_ARRAY_BUFFER, b.buf);
            const int parts[4][3] = {{2, 3, 0}, {3, 3, 12}, {4, 2, 24}, {5, 4, 32}};        // a, b, wh, colour: one of each for a box
            for (auto &p : parts) {
                glEnableVertexAttribArray(GLuint(p[0]));
                glVertexAttribPointer(GLuint(p[0]), p[1], GL_FLOAT, GL_FALSE, STRIDE * 4, reinterpret_cast<void *>(quintptr(p[2])));
                glVertexAttribDivisor(GLuint(p[0]), 1);
            }
        }
        glBindBuffer(GL_ARRAY_BUFFER, b.buf);
        if (n > b.cap) {
            // no room: a buffer twice as big, and everything is sent again
            b.cap = qMax(qMax(n, b.cap * 2), size_t(256));
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(b.cap * STRIDE * 4), nullptr, GL_DYNAMIC_DRAW);
            b.sent = 0;
        }
        if (b.sent < n) {
            glBufferSubData(GL_ARRAY_BUFFER, GLintptr(b.sent * STRIDE * 4), GLsizeiptr((n - b.sent) * STRIDE * 4), &b.data[b.sent * STRIDE]);
            b.sent = n;
        }
        glBindVertexArray(b.vao);
        const GLsizei all = meshVerts[b.mesh], count = verts < 0 ? all : qMin(GLsizei(verts), all);
        if (meshIdx[b.mesh])
            glDrawElementsInstanced(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, nullptr, GLsizei(qMin(n, upTo)));
        else
            glDrawArraysInstanced(GL_TRIANGLES, 0, count, GLsizei(qMin(n, upTo)));
    }
    void end() override
    {
        glBindVertexArray(0);
        prog->release();
    }

private:
    // a shape's corners (position, normal) onto the card; with `idx`, its triangles as indices
    // of them (the coils: each corner is shared by six triangles)
    void meshData(Mesh m, const std::vector<float> &v, const std::vector<quint16> &idx = {})
    {
        glGenBuffers(1, &meshBuf[m]);
        glBindBuffer(GL_ARRAY_BUFFER, meshBuf[m]);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(v.size() * sizeof(float)), v.data(), GL_STATIC_DRAW);
        meshVerts[m] = GLsizei(idx.empty() ? v.size() / 6 : idx.size());
        if (!idx.empty()) {
            glGenBuffers(1, &meshIdx[m]);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, meshIdx[m]);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(quint16)), idx.data(), GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
    }

    QOpenGLShaderProgram *prog = nullptr;
    GLuint meshBuf[Scene3D::MESHES] = {};       // the shapes on the card (Mesh), and how many corners each has
    GLsizei meshVerts[Scene3D::MESHES] = {};    // (corners, or indices where meshIdx has them)
    GLuint meshIdx[Scene3D::MESHES] = {};
    bool ok = false;
};
