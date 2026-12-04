// Draws the 3D scene (scene3d.h) without a GPU, into a QImage: what scene3d_gl.h's shaders do,
// done here - each box an instance of its unit shape, placed, coloured by layer or height, lit
// by the same two lights with the same highlight - and a depth buffer.  For the virtual webcam
// (camera.h) where there is no OpenGL (a printer run without a desktop session, a server, CI),
// or when asked for (SCRIBBLER_CAMERA_SOFTWARE=1, `render=software`).
// How: draw() places, lights and clips each box's triangles and keeps them in the picture's
// coordinates; end() fills them, the picture cut into bands of rows filled side by side (up to
// four threads), each band taking the triangles in the order they came (the faint ones last).
// Differences to the GPU's picture: each triangle has one colour, its corners' light averaged
// (the GPU lights each pixel: flat faces look the same, round ones show their facets), and there
// is no multisampling (edges are not smoothed).
#pragma once
#include <QImage>
#include <QMatrix4x4>
#include <QThread>
#include <QVector3D>
#include <QVector4D>
#include <algorithm>
#include <cmath>
#include <thread>
#include <vector>
#include "scene3d.h"

class SoftRaster : public Scene3D::Painter
{
public:
    using Boxes = Scene3D::Boxes;
    static constexpr int STRIDE = Scene3D::STRIDE;

    SoftRaster()
    {
        for (int m = 0; m < Scene3D::MESHES; m++) {
            std::vector<quint16> idx;
            const std::vector<float> v = Scene3D::meshVertices(Scene3D::Mesh(m), idx);
            meshes[m].v = v;
            if (idx.empty())
                for (size_t k = 0; k < v.size() / 6; k++)
                    meshes[m].idx.push_back(quint32(k));
            else
                meshes[m].idx.assign(idx.begin(), idx.end());
        }
        threads = qBound(1, QThread::idealThreadCount(), 4);
    }

    // The picture drawn last (begin() makes it w x h).
    const QImage &image() const { return img; }
    void setSize(int w, int h)
    {
        if (img.width() != w || img.height() != h) {
            img = QImage(w, h, QImage::Format_RGB32);
            depth.assign(size_t(w) * size_t(h), 0.f);
        }
    }
    void setThreads(int n) { threads = qBound(1, n, 16); }

    void begin(const QMatrix4x4 &view, const QVector3D &eye, bool byHeight, float zmax, float now, float cut) override
    {
        m = view;
        from = eye;
        height = byHeight;
        top = std::max(zmax, 0.4f);
        layerNow = now;
        cutAt = cut;
        by = QVector3D();
        faintOn = false;
        tris.clear();
    }
    void shift(const QVector3D &b) override { by = b; }
    void faint(bool on) override { faintOn = on; }

    void draw(Boxes &b, size_t upTo = size_t(-1), int verts = -1) override
    {
        const Mesh &mesh = meshes[b.mesh];
        const size_t n = std::min(b.count(), upTo);
        size_t corners = verts < 0 ? mesh.idx.size() : std::min(mesh.idx.size(), size_t(verts));
        corners -= corners % 3;
        const size_t nv = mesh.v.size() / 6;
        clip.resize(nv);
        lit.resize(nv);
        for (size_t i = 0; i < n; i++) {
            const float *d = &b.data[i * STRIDE];
            const float layer = d[11];
            if (layer >= 0 && layer > cutAt)
                continue;
            const QVector3D a(d[0], d[1], d[2]), e(d[3], d[4], d[5]);
            const QVector3D dir = e - a;
            const float len = dir.length();
            const QVector3D along = len > 1e-6f ? dir / len : QVector3D(1, 0, 0);
            QVector3D up = std::fabs(along.z()) > 0.99f ? QVector3D(0, 1, 0) : QVector3D(0, 0, 1);
            const QVector3D side = QVector3D::crossProduct(up, along).normalized();
            up = QVector3D::crossProduct(along, side);
            const float grow = layer >= 0 ? d[6] * 0.5f : 0;
            float c[3] = {d[8], d[9], d[10]};
            colour(c, a.z(), layer);
            // a box wholly outside the picture is not looked at further (its middle and its size)
            const float reach = 0.5f * (len + 2 * grow) + d[6] + d[7];
            const QVector4D cm = m.map(QVector4D(a + dir * 0.5f + by, 1));
            if (cm.w() > reach * 2 && (cm.x() - reach * 2 > cm.w() || cm.x() + reach * 2 < -cm.w() || cm.y() - reach * 2 > cm.w() || cm.y() + reach * 2 < -cm.w()))
                continue;
            for (size_t k = 0; k < nv; k++) {
                const float *v = &mesh.v[k * 6];
                const QVector3D p = a + along * (v[0] * (len + 2 * grow) - grow) + side * (v[1] * d[6]) + up * (v[2] * d[7]) + by;
                clip[k] = m.map(QVector4D(p, 1));
                lit[k] = light(along * v[3] + side * v[4] + up * v[5], p, c);
            }
            for (size_t t = 0; t < corners; t += 3)
                triangle(mesh.idx[t], mesh.idx[t + 1], mesh.idx[t + 2]);
        }
    }

    void end() override
    {
        img.fill(qRgb(20, 22, 26));         // (0.078, 0.086, 0.102)
        std::fill(depth.begin(), depth.end(), 2.f);
        const int H = img.height(), parts = std::min(threads, std::max(1, H / 32));
        std::vector<std::thread> pool;
        for (int k = 1; k < parts; k++)
            pool.emplace_back([this, k, parts, H] { band(H * k / parts, H * (k + 1) / parts); });
        band(0, H / parts);
        for (auto &t : pool)
            t.join();
    }

private:
    struct Mesh {
        std::vector<float> v;
        std::vector<quint32> idx;
    };
    // a triangle in the picture: corners (x, y in pixels, z depth -1..1), its colour, see-through or not
    struct Tri {
        float x[3], y[3], z[3];
        float minY, maxY;
        QRgb rgb;
        bool faint;
    };
    Mesh meshes[Scene3D::MESHES];
    QImage img;
    std::vector<float> depth;
    std::vector<Tri> tris;
    QMatrix4x4 m;
    QVector3D from, by;
    bool height = false, faintOn = false;
    float top = 0.4f, layerNow = 0, cutAt = 1e9f;
    int threads = 1;
    std::vector<QVector4D> clip;
    std::vector<QVector3D> lit;

    // the shader's hue(): clamp(abs(fract(h + (0, 2/3, 1/3)) * 6 - 3) - 1, 0, 1)
    static QVector3D hue(float h)
    {
        auto part = [](float x) { return std::clamp(std::fabs((x - std::floor(x)) * 6.f - 3.f) - 1.f, 0.f, 1.f); };
        return {part(h), part(h + 2.f / 3.f), part(h + 1.f / 3.f)};
    }
    // the shader's colour of a box: plastic by height, the layer being printed lighter, layers told apart
    void colour(float *c, float z, float layer) const
    {
        if (layer < 0)
            return;
        if (height) {
            const QVector3D h = hue(0.66f - 0.66f * std::clamp(z / top, 0.f, 1.f));
            for (int k = 0; k < 3; k++)
                c[k] = 0.2f + (h[k] - 0.2f) * 0.85f;
        } else if (layer == layerNow) {
            for (int k = 0; k < 3; k++)
                c[k] = c[k] + (1 - c[k]) * 0.3f;
        } else if (std::fmod(layer, 2.f) >= 1.f) {
            for (int k = 0; k < 3; k++)
                c[k] *= 0.82f;
        }
    }
    // the shader's light: two lamps and a highlight of the first
    QVector3D light(QVector3D n, const QVector3D &p, const float *c) const
    {
        static const QVector3D l1 = QVector3D(0.35f, -0.5f, 0.8f).normalized(), l2 = QVector3D(-0.6f, 0.4f, 0.3f).normalized();
        n.normalize();
        const float n1 = QVector3D::dotProduct(n, l1);
        const float d = 0.36f + 0.52f * std::max(n1, 0.f) + 0.2f * std::max(QVector3D::dotProduct(n, l2), 0.f);
        const QVector3D r = 2 * n1 * n - l1;      // reflect(-l1, n)
        const float s = std::pow(std::max(QVector3D::dotProduct(r, (from - p).normalized()), 0.f), 24.f) * 0.18f;
        return {c[0] * d + s, c[1] * d + s, c[2] * d + s};
    }

    void triangle(quint32 i0, quint32 i1, quint32 i2)
    {
        const QVector4D in[3] = {clip[i0], clip[i1], clip[i2]};
        // all three outside one side of the view: nothing of it shows
        for (int axis = 0; axis < 3; axis++) {
            if (in[0][axis] > in[0].w() && in[1][axis] > in[1].w() && in[2][axis] > in[2].w())
                return;
            if (in[0][axis] < -in[0].w() && in[1][axis] < -in[1].w() && in[2][axis] < -in[2].w())
                return;
        }
        const QVector3D c = (lit[i0] + lit[i1] + lit[i2]) / 3;
        const QRgb rgb = qRgb(int(std::clamp(c.x(), 0.f, 1.f) * 255.f + 0.5f), int(std::clamp(c.y(), 0.f, 1.f) * 255.f + 0.5f),
                              int(std::clamp(c.z(), 0.f, 1.f) * 255.f + 0.5f));
        // clipped against the near plane (z >= -w): what is behind the eye goes
        QVector4D poly[4];
        int np = 0;
        for (int k = 0; k < 3; k++) {
            const QVector4D &p = in[k], &q = in[(k + 1) % 3];
            const float dp = p.z() + p.w(), dq = q.z() + q.w();
            if (dp >= 0)
                poly[np++] = p;
            if ((dp >= 0) != (dq >= 0) && np < 4)
                poly[np++] = p + (q - p) * (dp / (dp - dq));
        }
        if (np < 3)
            return;
        float sx[4], sy[4], sz[4];
        const float w = float(img.width()), h = float(img.height());
        for (int k = 0; k < np; k++) {
            const float iw = 1.f / std::max(poly[k].w(), 1e-6f);
            sx[k] = (poly[k].x() * iw + 1) * 0.5f * w;
            sy[k] = (1 - poly[k].y() * iw) * 0.5f * h;
            sz[k] = poly[k].z() * iw;
        }
        for (int k = 1; k + 1 < np; k++) {
            // counter-clockwise from outside is the front: in the picture (y down) a negative area
            const float area = (sx[k] - sx[0]) * (sy[k + 1] - sy[0]) - (sx[k + 1] - sx[0]) * (sy[k] - sy[0]);
            if (!(area < 0))
                continue;
            Tri t{{sx[0], sx[k], sx[k + 1]}, {sy[0], sy[k], sy[k + 1]}, {sz[0], sz[k], sz[k + 1]}, 0, 0, rgb, faintOn};
            t.minY = std::min({t.y[0], t.y[1], t.y[2]});
            t.maxY = std::max({t.y[0], t.y[1], t.y[2]});
            const float minX = std::min({t.x[0], t.x[1], t.x[2]}), maxX = std::max({t.x[0], t.x[1], t.x[2]});
            if (t.maxY < 0 || t.minY > h || maxX < 0 || minX > w)
                continue;
            tris.push_back(t);
        }
    }

    // Fills the rows y0 .. y1 - 1 with every triangle that reaches them, in their order.
    void band(int y0, int y1)
    {
        const int W = img.width();
        for (const Tri &t : tris) {
            if (t.maxY < float(y0) || t.minY >= float(y1))
                continue;
            const float x0 = t.x[0], x1 = t.x[1], x2 = t.x[2], v0 = t.y[0], v1 = t.y[1], v2 = t.y[2];
            const int minx = std::max(0, int(std::floor(std::min({x0, x1, x2})))), maxx = std::min(W - 1, int(std::ceil(std::max({x0, x1, x2}))));
            const int miny = std::max(y0, int(std::floor(t.minY))), maxy = std::min(y1 - 1, int(std::ceil(t.maxY)));
            if (minx > maxx || miny > maxy)
                continue;
            const float inv = 1.f / ((x1 - x0) * (v2 - v0) - (x2 - x0) * (v1 - v0));
            // the weights of corners 0 and 1 at a pixel's middle change by these from one pixel to the next
            const float a0 = (v1 - v2) * inv, a1 = (v2 - v0) * inv;
            const float dz0 = t.z[0] - t.z[2], dz1 = t.z[1] - t.z[2], z2 = t.z[2];
            const float qr = float(qRed(t.rgb)), qg = float(qGreen(t.rgb)), qb = float(qBlue(t.rgb));
            for (int y = miny; y <= maxy; y++) {
                const float px = float(minx) + 0.5f, py = float(y) + 0.5f;
                float w0 = ((x1 - px) * (v2 - py) - (x2 - px) * (v1 - py)) * inv;
                float w1 = ((x2 - px) * (v0 - py) - (x0 - px) * (v2 - py)) * inv;
                QRgb *row = reinterpret_cast<QRgb *>(img.scanLine(y));
                float *drow = &depth[size_t(y) * size_t(W)];
                for (int x = minx; x <= maxx; x++, w0 += a0, w1 += a1) {
                    const float w2 = 1 - w0 - w1;
                    if (w0 < 0 || w1 < 0 || w2 < 0)
                        continue;
                    const float z = z2 + w0 * dz0 + w1 * dz1;
                    if (z < -1 || z > 1 || z >= drow[x])
                        continue;
                    if (t.faint) {
                        const QRgb o = row[x];
                        row[x] = qRgb(int(qr * 0.16f + float(qRed(o)) * 0.84f), int(qg * 0.16f + float(qGreen(o)) * 0.84f), int(qb * 0.16f + float(qBlue(o)) * 0.84f));
                    } else {
                        drow[x] = z;
                        row[x] = t.rgb;
                    }
                }
            }
        }
    }
};
