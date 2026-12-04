// The machine at work in 3D: the printer moving, the plastic it lays down strand by strand.
// The scene is scene3d.h; this is its widget: drawn with OpenGL 3.3 core (or OpenGL ES 3) by
// scene3d_gl.h, turned and moved with the mouse; after tools/printer-view.py.
#pragma once
#include <QtWidgets>
#include <QOpenGLWidget>
#include <QSurfaceFormat>
#include "scene3d.h"
#include "scene3d_gl.h"

class Machine3D : public QOpenGLWidget, public Scene3D
{
public:
    // Asks for the OpenGL this widget needs. Call before the QApplication is made: macOS gives
    // a core profile only when the default format asks for one.
    static void setDefaultFormat()
    {
        QSurfaceFormat f = QSurfaceFormat::defaultFormat();
        f.setRenderableType(QSurfaceFormat::OpenGL);
        f.setVersion(3, 3);
        f.setProfile(QSurfaceFormat::CoreProfile);
        f.setDepthBufferSize(24);
        f.setSamples(4);
        QSurfaceFormat::setDefaultFormat(f);
    }

    explicit Machine3D(const QString &id, QWidget *parent = nullptr) : QOpenGLWidget(parent), Scene3D(id)
    {
        setMinimumSize(180, 180);
        setCursor(Qt::OpenHandCursor);
        setContextMenuPolicy(Qt::PreventContextMenu);       // the right button moves the picture
        setToolTip(tr("Drag: turn. Shift-drag or right button: move. Wheel: nearer, farther."));
        auto *t = new QTimer(this);
#ifdef Q_OS_WIN
        t->setTimerType(Qt::PreciseTimer);      // (by Windows' clock tick a 40 ms timer comes every 47 ms: widgets.h FineTimers)
#endif
        connect(t, &QTimer::timeout, this, [this] {
            poll();
            if (stats.on)
                QWidget::update();
        });
        t->start(40);
    }
    ~Machine3D() override
    {
        disconnect(lost);
        if (context()) {
            makeCurrent();
            gl.drop(*this);
            doneCurrent();
        }
    }

    QSize sizeHint() const override { return {300, 300}; }

protected:
    void redraw() override
    {
        Scene3D::redraw();
        QWidget::update();
    }

    void resizeGL(int, int) override
    {
        viewW = width();
        viewH = height();
        if (!turned && view != Part)
            applyView(view);
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        dragging = true;
        panning = (e->modifiers() & Qt::ShiftModifier) || e->button() != Qt::LeftButton;
        last = e->position();
        setCursor(Qt::ClosedHandCursor);
    }
    void mouseReleaseEvent(QMouseEvent *) override
    {
        dragging = false;
        setCursor(Qt::OpenHandCursor);
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!dragging)
            return;
        const float dx = float(e->position().x() - last.x()), dy = float(e->position().y() - last.y());
        last = e->position();
        if (panning) {
            const QVector3D f = (at - eye()).normalized(), s = QVector3D::crossProduct(f, {0, 0, 1}).normalized(), u = QVector3D::crossProduct(s, f);
            const float k = dist / 900;
            at += -s * dx * k + u * dy * k;
        } else {
            az -= dx * 0.006f;
            el = qBound(-0.2f, el + dy * 0.006f, 1.5607f);
        }
        turned = true;
        redraw();
    }
    void wheelEvent(QWheelEvent *e) override
    {
        // a notch of the wheel (120) brings the picture about an eighth nearer
        dist = qBound(15.f, dist * std::exp(-float(e->angleDelta().y()) * 0.001f), 5000.f);
        turned = true;
        e->accept();
        redraw();
    }

    void initializeGL() override
    {
        // the context can go and another come (the widget moved to another window): then
        // everything on the card is made again from what the scene keeps
        lost = connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, [this] {
            makeCurrent();
            gl.drop(*this);
            doneCurrent();
        });
        gl.init(context()->isOpenGLES());
    }

    void paintGL() override
    {
        stats.start();
        if (!gl.ready()) {
            gl.clear();
            return;
        }
        paint(gl, width(), height());
        if (stats.on)
            stats.frame(this);
    }

    // SCRIBBLER_FRAME_STATS=1: the picture is drawn 25 times a second whether or not anything
    // moved, each frame waited for to its end on the card, and the time a frame took is written
    // to stderr every 250 frames (mean and worst, ms) - to measure the view beside running printers
    struct FrameStats {
        bool on = envSet("FRAME_STATS");
        QElapsedTimer t;
        double sum = 0, worst = 0;
        int n = 0;
        void start() { if (on) t.start(); }
        void frame(Machine3D *w)
        {
            w->gl.finish();
            const double ms = double(t.nsecsElapsed()) / 1e6;
            sum += ms;
            worst = qMax(worst, ms);
            if (++n == 250) {
                fprintf(stderr, "Machine3D: %d frames, mean %.3f ms, worst %.3f ms, %llu boxes of machine, %llu strands\n", n, sum / n, worst,
                        static_cast<unsigned long long>(w->machineBoxes()), static_cast<unsigned long long>(w->plastic.count()));
                sum = worst = 0;
                n = 0;
            }
        }
    } stats;

private:
    SceneGl gl;
    QMetaObject::Connection lost;
    bool dragging = false, panning = false;
    QPointF last;
};
