// The virtual webcam's pictures: `scribbler-gui --camera ID NAME`, started by the printer's run
// process (host/core/src/webcam.rs) when the camera NAME's stream is read, ended by it (its stdin
// closed) two seconds after the last picture was asked for. Nothing is shown.
//
// On stdin: "want SEQ mjpeg|yuyv WIDTH HEIGHT" (one at a time). On stdout: "frame LEN" and LEN
// bytes (a JPEG, or WIDTH*HEIGHT*2 bytes of YUYV), or "same" (nothing moved since the picture
// before: the camera sends that again - nothing is drawn or encoded), or "none TEXT"; and once,
// before the first answer, "info render=..." (what it draws with).
//
// The picture is the 3D view's scene (scene3d.h) from where the camera is placed (the printer's
// status: attachments.cameras[NAME] pos, look, fov, on), drawn on the GPU where the session has
// OpenGL (an offscreen surface and a framebuffer: scene3d_gl.h, the 3D view's shaders), else by
// softraster.h. SCRIBBLER_CAMERA_SOFTWARE=1 (or the camera's render=software) draws in software;
// SCRIBBLER_CAMERA_QUALITY=1..100 sets the JPEG quality (80); SCRIBBLER_CAMERA_STATS=1 writes the
// time each part of a frame took to stderr (the run directory's NAME-camera.log) every 30 frames.
#pragma once
#include <QBuffer>
#include <QGuiApplication>
#include <QImageWriter>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <cstdio>
#include <iostream>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include <memory>
#include <string>
#include "scene3d.h"
#include "scene3d_gl.h"
#include "softraster.h"

class CameraRenderer
{
public:
    CameraRenderer(const QString &id, const QString &name) : id(id), name(name), scene(id)
    {
        if (qEnvironmentVariableIntValue("SCRIBBLER_CAMERA_THREADS") > 0)      // (the software painter's; up to 4 by default)
            soft.setThreads(qEnvironmentVariableIntValue("SCRIBBLER_CAMERA_THREADS"));
    }

    // OpenGL off the screen, if the platform gives it (desktop GL 3.3 core, else GLES 3).
    bool startGpu()
    {
        for (int es = 0; es < 2; es++) {
            QSurfaceFormat f;
            f.setRenderableType(es ? QSurfaceFormat::OpenGLES : QSurfaceFormat::OpenGL);
            f.setVersion(3, es ? 0 : 3);
            if (!es)
                f.setProfile(QSurfaceFormat::CoreProfile);
            f.setDepthBufferSize(24);
            auto c = std::make_unique<QOpenGLContext>();
            c->setFormat(f);
            if (!c->create())
                continue;
            auto s = std::make_unique<QOffscreenSurface>();
            s->setFormat(c->format());
            s->create();
            if (!s->isValid() || !c->makeCurrent(s.get()))
                continue;
            if (!gl.init(c->isOpenGLES())) {
                c->doneCurrent();
                continue;
            }
            const char *r = reinterpret_cast<const char *>(c->functions()->glGetString(GL_RENDERER));
            what = QStringLiteral("gpu: %1 (%2)").arg(r ? r : "?", c->isOpenGLES() ? "OpenGL ES" : "OpenGL");
            ctx = std::move(c);
            surface = std::move(s);
            return true;
        }
        return false;
    }

    // For measuring: `--camera ID NAME --bench N FORMAT WIDTHxHEIGHT` draws and encodes N pictures as
    // if each were asked for and the scene had changed each time, and says what each part took.
    int bench(bool software, int count, const QByteArray &fmt, int w, int h)
    {
        if (software || !startGpu())
            what = software ? QStringLiteral("software (as asked)") : QStringLiteral("software (no OpenGL here)");
        follow();
        scene.takeIn();
        double drawn = 0, encoded = 0, bytes = 0;
        QElapsedTimer t;
        for (int i = 0; i < count; i++) {
            t.start();
            const QImage img = draw(w, h);
            const qint64 t1 = t.nsecsElapsed();
            const QByteArray b = fmt == "yuyv" ? yuyv(img) : jpeg(img);
            drawn += double(t1) / 1e6, encoded += double(t.nsecsElapsed() - t1) / 1e6, bytes += double(b.size());
            if (i == 0 && qEnvironmentVariableIsSet("SCRIBBLER_CAMERA_BENCH_SAVE")) {
                QFile f(qEnvironmentVariable("SCRIBBLER_CAMERA_BENCH_SAVE"));
                if (f.open(QIODevice::WriteOnly))
                    f.write(b);
            }
        }
        printf("%s %dx%d q%d: drawn %.2f ms, encoded %.2f ms, %.0f bytes a picture (%d pictures) - %s\n", fmt.constData(), w, h, quality,
               drawn / count, encoded / count, bytes / count, count, qPrintable(what));
        return 0;
    }

    int run(bool software)
    {
        if (software || !startGpu())
            what = software ? QStringLiteral("software (as asked)") : QStringLiteral("software (no OpenGL here)");
        bool told = false;
        std::string line;
        QElapsedTimer statusClock;
        while (std::getline(std::cin, line)) {
            char fmt[16] = {};
            unsigned seq = 0;
            int w = 0, h = 0;
            if (sscanf(line.c_str(), "want %u %15s %d %d", &seq, fmt, &w, &h) != 4 || w < 16 || h < 16 || w > 3840 || h > 2160) {
                say("none what?\n");
                continue;
            }
            if (!told) {
                say(QStringLiteral("info render=%1\n").arg(what).toUtf8());
                told = true;
            }
            QElapsedTimer t;
            t.start();
            if (!statusClock.isValid() || statusClock.elapsed() > 1000) {
                follow();
                statusClock.start();
            }
            const bool moved = scene.takeIn();
            const QByteArray want = QByteArray(fmt) + ' ' + QByteArray::number(w) + 'x' + QByteArray::number(h);
            if (!moved && want == last && !lastFrame.isEmpty()) {
                n.same++;
                say("same\n");
                continue;
            }
            const qint64 t0 = t.nsecsElapsed();
            QImage img = draw(w, h);
            const qint64 t1 = t.nsecsElapsed();
            lastFrame = strcmp(fmt, "yuyv") == 0 ? yuyv(img) : jpeg(img);
            const qint64 t2 = t.nsecsElapsed();
            last = want;
            say(QByteArray("frame ") + QByteArray::number(lastFrame.size()) + '\n');
            say(lastFrame);
            n.add(t0, t1 - t0, t2 - t1, lastFrame.size());
            if (n.frames == 30)
                n.report(what);
        }
        if (ctx) {
            gl.drop(scene);
            fbo.reset();
            ctx->doneCurrent();
        }
        return 0;
    }

private:
    QString id, name, what;
    Scene3D scene;
    SceneGl gl;
    SoftRaster soft;
    std::unique_ptr<QOpenGLContext> ctx;
    std::unique_ptr<QOffscreenSurface> surface;
    std::unique_ptr<QOpenGLFramebufferObject> fbo, flat;
    QByteArray last, lastFrame;
    bool sized = false;
    int quality = qBound(1, qEnvironmentVariableIntValue("SCRIBBLER_CAMERA_QUALITY") ? qEnvironmentVariableIntValue("SCRIBBLER_CAMERA_QUALITY") : 80, 100);
    struct Stats {
        bool on = qEnvironmentVariableIsSet("SCRIBBLER_CAMERA_STATS");
        int frames = 0, same = 0;
        double scene = 0, drawn = 0, encoded = 0, bytes = 0;
        void add(qint64 s, qint64 d, qint64 e, qint64 b)
        {
            frames++;
            scene += double(s) / 1e6, drawn += double(d) / 1e6, encoded += double(e) / 1e6, bytes += double(b);
        }
        void report(const QString &what)
        {
            if (on)
                fprintf(stderr, "camera: %d frames (%d unchanged between): scene %.2f ms, drawn %.2f ms, encoded %.2f ms, %.0f bytes - %s\n", frames, same,
                        scene / frames, drawn / frames, encoded / frames, bytes / frames, qPrintable(what));
            *this = Stats();
        }
    } n;

    static void say(const QByteArray &b)
    {
        fwrite(b.constData(), 1, size_t(b.size()), stdout);
        fflush(stdout);
    }

    // The printer as its status has it now: what it is, what is fitted, where the camera is.
    void follow()
    {
        char *t = nvm_status_json(id.toUtf8().constData());
        const QJsonObject s = QJsonDocument::fromJson(QByteArray(t)).object();
        nvm_string_free(t);
        const QJsonArray b = s["bed"].toArray();
        if (!sized && b.size() == 3) {
            scene.setBed(b[0].toDouble(), b[1].toDouble(), b[2].toDouble());
            scene.setKind(s["kinematics"].toString() == "corexy");
            scene.setLook(s["model"].toString());
            sized = true;
        }
        scene.setFitted(s["settings"].toObject());
        const QJsonObject p = s["printer"].toObject();
        QVector<double> corners;
        for (const auto &v : p["gantry"].toArray())
            corners.append(v.toDouble());
        if (corners.size() == 4)
            scene.setGantry(corners);
        const QJsonObject ch = p["changer"].toObject();
        QVector<double> px;
        QVector<int> at;
        for (const auto &v : ch["place_x"].toArray())
            px.append(v.toDouble());
        for (const auto &v : ch["at"].toArray())
            at.append(v.toInt());
        scene.setChanger(ch["place_y"].toDouble(), px, at, ch["clamp_open"].toBool());
        if (p["docks"].isObject()) {
            const QJsonObject d = p["docks"].toObject();
            QVector<double> dx;
            QVector<int> dat;
            for (const auto &v : d["x"].toArray())
                dx.append(v.toDouble());
            for (const auto &v : d["at"].toArray())
                dat.append(v.toString() == "carriage" ? 1 : v.toString() == "out" ? 2 : 0);
            scene.setDocks(d["y"].toDouble(), dx, dat, d["tool"].toInt(-1));
            scene.setPlate(d["plate"].toBool(true));
        }
        if (p["selector"].isObject())
            scene.setSelector(p["selector"].toObject()["angle"].toDouble());
        for (const auto &c : s["attachments"].toObject()["cameras"].toObject()["attached"].toArray()) {
            const QJsonObject cam = c.toObject();
            if (cam["name"].toString() != name)
                continue;
            auto vec = [](const QJsonValue &v) {
                const QJsonArray a = v.toArray();
                return QVector3D(float(a[0].toDouble()), float(a[1].toDouble()), float(a[2].toDouble()));
            };
            const QString on = cam["on"].toString();
            scene.setMount(vec(cam["pos"]), vec(cam["look"]), float(cam["fov"].toDouble(60)), on == "head" ? 1 : on == "bed" ? 2 : 0);
        }
        // SCRIBBLER_CAMERA_PLACE="X,Y,Z X,Y,Z FOV [frame|head|bed]": another place, to try one (--bench)
        const QStringList place = qEnvironmentVariable("SCRIBBLER_CAMERA_PLACE").split(' ', Qt::SkipEmptyParts);
        if (place.size() >= 3) {
            auto v3 = [](const QString &x) {
                const QStringList c = x.split(',');
                return QVector3D(c.value(0).toFloat(), c.value(1).toFloat(), c.value(2).toFloat());
            };
            const QString on = place.value(3, "frame");
            scene.setMount(v3(place[0]), v3(place[1]), place[2].toFloat(), on == "head" ? 1 : on == "bed" ? 2 : 0);
        }
    }

    QImage draw(int w, int h)
    {
        if (ctx) {
            if (!fbo || fbo->size() != QSize(w, h)) {
                QOpenGLFramebufferObjectFormat f;
                f.setAttachment(QOpenGLFramebufferObject::Depth);
                f.setSamples(4);
                fbo = std::make_unique<QOpenGLFramebufferObject>(w, h, f);
            }
            fbo->bind();
            ctx->functions()->glViewport(0, 0, w, h);
            scene.paint(gl, w, h);
            fbo->release();
            return fbo->toImage().convertToFormat(QImage::Format_RGB32);     // (read back: this frame only)
        }
        soft.setSize(w, h);
        scene.paint(soft, w, h);
        return soft.image();
    }

    QByteArray jpeg(const QImage &img) const
    {
        QByteArray out;
        QBuffer b(&out);
        b.open(QIODevice::WriteOnly);
        QImageWriter wr(&b, "jpeg");
        wr.setQuality(quality);
        if (!wr.write(img))
            fprintf(stderr, "camera: no JPEG: %s\n", qPrintable(wr.errorString()));
        return out;
    }

    // YUYV (YUY2): BT.601, video range, two pixels in four bytes Y0 U Y1 V
    static QByteArray yuyv(const QImage &img)
    {
        const int w = img.width() & ~1, h = img.height();
        QByteArray out(qsizetype(img.width()) * h * 2, Qt::Uninitialized);
        uchar *o = reinterpret_cast<uchar *>(out.data());
        for (int y = 0; y < h; y++) {
            const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
            for (int x = 0; x < w; x += 2) {
                const QRgb a = row[x], b = row[x + 1];
                auto Y = [](QRgb c) { return uchar((66 * qRed(c) + 129 * qGreen(c) + 25 * qBlue(c) + 128) / 256 + 16); };
                const int r = (qRed(a) + qRed(b)) / 2, g = (qGreen(a) + qGreen(b)) / 2, bl = (qBlue(a) + qBlue(b)) / 2;
                *o++ = Y(a);
                *o++ = uchar((-38 * r - 74 * g + 112 * bl + 128) / 256 + 128);
                *o++ = Y(b);
                *o++ = uchar((112 * r - 94 * g - 18 * bl + 128) / 256 + 128);
            }
        }
        return out;
    }
};

// main()'s first step when the first argument is --camera (before any QApplication is made).
inline int cameraMain(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: scribbler-gui --camera ID NAME (the run process starts it)\n");
        return 2;
    }
    const QString render = qEnvironmentVariable("SCRIBBLER_CAMERA_RENDER");
    bool software = qEnvironmentVariableIsSet("SCRIBBLER_CAMERA_SOFTWARE") || render == "software";
#ifdef Q_OS_MACOS
    qputenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1");      // no Dock icon
#endif
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    // a desktop session's platform where there is one (its GPU); no display: drawn in software
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        if (software || (!qEnvironmentVariableIsSet("WAYLAND_DISPLAY") && !qEnvironmentVariableIsSet("DISPLAY")))
            qputenv("QT_QPA_PLATFORM", "offscreen");
        else
            qputenv("QT_QPA_PLATFORM", "wayland;xcb;offscreen");
    }
#endif
    if (software)
        qputenv("QT_QPA_PLATFORM", "offscreen");
#ifdef Q_OS_WIN
    _setmode(_fileno(stdout), _O_BINARY);       // (pictures are bytes: no \n made \r\n)
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    QGuiApplication app(argc, argv);
    CameraRenderer r(QString::fromLocal8Bit(argv[2]), QString::fromLocal8Bit(argv[3]));
    if (argc >= 8 && !strcmp(argv[4], "--bench")) {
        int w = 1280, h = 720;
        sscanf(argv[7], "%dx%d", &w, &h);
        return r.bench(software, qMax(1, atoi(argv[5])), argv[6], w, h);
    }
    return r.run(software);
}
