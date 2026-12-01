// The window's own widgets: the printer's screen, the picture of the machine, the temperatures.
#pragma once
#include <QtWidgets>
#include <QtConcurrent>
#include <functional>
#include "nocry_vm.h"

inline QJsonObject take(char *s)
{
    QJsonObject o = QJsonDocument::fromJson(QByteArray(s)).object();
    nvm_string_free(s);
    return o;
}

// Runs work on a worker thread and hands its answer to done on the thread of ctx; nothing
// happens if ctx is gone by then.
template <class Work>
void async(QObject *ctx, Work work, std::function<void(const QJsonObject &)> done)
{
    auto *w = new QFutureWatcher<QJsonObject>(ctx);
    QObject::connect(w, &QFutureWatcher<QJsonObject>::finished, ctx, [w, done] {
        done(w->result());
        w->deleteLater();
    });
    w->setFuture(QtConcurrent::run(work));
}

inline QIcon themed(const char *name, QStyle::StandardPixmap fallback)
{
    return QIcon::fromTheme(QString::fromLatin1(name), qApp->style()->standardIcon(fallback));
}

// The printer's touch screen, live; the mouse is the finger.
class ScreenView : public QWidget
{
public:
    explicit ScreenView(const QString &id, QWidget *parent = nullptr) : QWidget(parent)
    {
        screen = nvm_screen_open(id.toUtf8().constData());
        setMinimumSize(160, 120);
        setCursor(Qt::PointingHandCursor);
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { refresh(); });
        t->start(33);
    }
    ~ScreenView() override { nvm_screen_close(screen); }

    // 0: as large as the widget allows; else screen pixels times this
    void setZoom(double z)
    {
        zoom = z;
        updateGeometry();
        update();
    }
    void setInteractive(bool on)
    {
        interactive = on;
        setCursor(on ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }
    bool connected() const { return nvm_screen_connected(screen); }
    QImage image() const { return img.copy(); }
    QSize screenSize() const { return img.isNull() ? fallback : img.size(); }
    void setFallbackSize(QSize s) { fallback = s; }
    std::function<void()> onResize;     // the screen's own size became known or changed

    QSize sizeHint() const override
    {
        QSize s = screenSize();
        return zoom > 0 ? s * zoom : s;
    }

protected:
    void refresh()
    {
        quint64 g = nvm_screen_generation(screen);
        if (g == generation)
            return;
        generation = g;
        int w = 0, h = 0;
        nvm_screen_size(screen, &w, &h);
        if (!connected() || w <= 0 || h <= 0) {
            if (!img.isNull()) {
                img = QImage();
                update();
            }
            return;
        }
        bool resized = img.size() != QSize(w, h);
        if (resized)
            img = QImage(w, h, QImage::Format_RGB32);
        nvm_screen_copy(screen, img.bits(), quint64(img.sizeInBytes()));
        if (resized) {
            updateGeometry();
            if (onResize)
                onResize();
        }
        update();
    }

    QRectF target() const
    {
        QSizeF s = screenSize();
        if (zoom > 0)
            s *= zoom;
        else
            s.scale(size(), Qt::KeepAspectRatio);
        return QRectF(QPointF((width() - s.width()) / 2, (height() - s.height()) / 2), s);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), QColor(24, 24, 26));
        QRectF r = target();
        if (img.isNull()) {
            p.fillRect(r, Qt::black);
            p.setPen(QColor(150, 150, 155));
            p.drawText(r, Qt::AlignCenter | Qt::TextWordWrap, tr("The printer is off"));
            return;
        }
        // whole multiples stay crisp; anything else is smoothed
        double f = r.width() / img.width();
        p.setRenderHint(QPainter::SmoothPixmapTransform, qAbs(f - qRound(f)) > 0.01);
        p.drawImage(r, img);
    }

    void finger(QMouseEvent *e, bool down)
    {
        if (img.isNull() || !interactive)
            return;
        QRectF r = target();
        int x = int((e->position().x() - r.x()) * img.width() / r.width());
        int y = int((e->position().y() - r.y()) * img.height() / r.height());
        nvm_screen_pointer(screen, x, y, down);
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton) {
            pressed = true;
            finger(e, true);
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (pressed)
            finger(e, true);
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton && pressed) {
            pressed = false;
            finger(e, false);
        }
    }
    // the wheel: on a printer whose screen has a knob (the SV08's LCD) each notch is a turn of it
    void wheelEvent(QWheelEvent *e) override
    {
        if (img.isNull() || !interactive)
            return;
        wheelTurn += e->angleDelta().y();
        int notches = wheelTurn / 120;
        wheelTurn -= notches * 120;
        QRectF r = target();
        if (notches)
            nvm_screen_wheel(screen, int((e->position().x() - r.x()) * img.width() / r.width()),
                             int((e->position().y() - r.y()) * img.height() / r.height()), notches);
        e->accept();
    }

private:
    nvm_screen *screen;
    QImage img;
    int wheelTurn = 0;                  // eighths of a degree not yet made a notch of
    QSize fallback{480, 272};
    quint64 generation = ~quint64(0);
    double zoom = 1;
    bool pressed = false, interactive = true;
};

// The machine from above: the bed, the plastic laid on it, the nozzle. Each new layer is drawn
// over a dimmed picture of those below, so the top one stands out.
class MachineView : public QWidget
{
public:
    explicit MachineView(const QString &id, QWidget *parent = nullptr) : QWidget(parent)
    {
        motion = nvm_motion_open(id.toUtf8().constData());
        setMinimumSize(180, 180);
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { poll(); });
        t->start(100);
    }
    ~MachineView() override { nvm_motion_close(motion); }

    void setBed(double x, double y, double z)
    {
        bedX = x > 0 ? x : 220;
        bedY = y > 0 ? y : 220;
        tall = z > 0 ? z : 250;
        redraw = true;
        update();
    }
    void clearPlastic()
    {
        nvm_motion_clear(motion);
        poll();
    }
    double filamentUsed() const { return used; }
    bool known() const { return pos[0] >= 0; }
    QSize sizeHint() const override { return {300, 300}; }

protected:
    void poll()
    {
        quint32 e = 0;
        uint64_t n = 0;
        float t[7];
        double p[7];
        hasTail = nvm_motion_poll(motion, &e, &n, p, &used, t);
        bool changed = e != epoch || n != uint64_t(strands.size() / 7) || hasTail || memcmp(p, pos, sizeof p) != 0;
        memcpy(pos, p, sizeof p);
        memcpy(tail, t, sizeof t);
        if (e != epoch) {
            epoch = e;
            strands.clear();
            redraw = true;
        }
        qsizetype have = strands.size() / 7;
        if (qsizetype(n) > have) {
            strands.resize(qsizetype(n) * 7);
            nvm_motion_strands(motion, uint64_t(have), n - uint64_t(have), strands.data() + have * 7);
        }
        if (changed)
            update();
    }

    // where the bed is in the widget, and how many pixels a millimetre is
    QRectF bedRect(double *scale) const
    {
        const double gauge = 34, margin = 10;
        double s = qMin((width() - gauge - 2 * margin) / bedX, (height() - 2 * margin) / bedY);
        if (scale)
            *scale = s;
        QSizeF sz(bedX * s, bedY * s);
        return QRectF(QPointF(margin + (width() - gauge - 2 * margin - sz.width()) / 2, (height() - sz.height()) / 2), sz);
    }
    QPointF at(const QRectF &bed, double s, double x, double y) const { return {bed.left() + x * s, bed.bottom() - y * s}; }

    void strand(QPainter &p, const QRectF &bed, double s, const float *v, QColor c)
    {
        // as wide as the plastic: filament of 1.75 mm squeezed into a strand 0.2 mm high
        double len = std::hypot(v[2] - v[0], v[3] - v[1]);
        double w = len > 0.01 ? qBound(0.2, double(v[6]) * 2.405 / (len * 0.2), 1.2) : 0.4;
        p.setPen(QPen(c, qMax(1.0, w * s), Qt::SolidLine, Qt::RoundCap));
        p.drawLine(at(bed, s, v[0], v[1]), at(bed, s, v[2], v[3]));
    }

    void paintEvent(QPaintEvent *) override
    {
        const QPalette pal = palette();
        const bool dark = pal.window().color().lightness() < 128;
        const QColor bedColour = dark ? QColor(52, 54, 60) : QColor(226, 228, 232);
        const QColor grid = dark ? QColor(70, 73, 80) : QColor(205, 208, 214);
        const QColor plastic(232, 126, 36);
        double s = 1;
        QRectF bed = bedRect(&s);
        qreal dpr = devicePixelRatioF();
        if (layer.size() != size() * dpr || redraw) {
            layer = QPixmap(size() * dpr);
            layer.setDevicePixelRatio(dpr);
            layer.fill(Qt::transparent);
            drawn = 0;
            layerZ = -1e9;
            redraw = false;
        }
        qsizetype n = strands.size() / 7;
        if (drawn < n) {
            QPainter lp(&layer);
            lp.setRenderHint(QPainter::Antialiasing);
            for (; drawn < n; drawn++) {
                const float *v = strands.constData() + drawn * 7;
                if (v[4] + v[5] > layerZ + 0.05) {      // a layer further up: what lies below fades
                    QColor veil = bedColour;
                    veil.setAlpha(70);
                    lp.fillRect(bed, veil);
                    layerZ = v[4] + v[5];
                }
                strand(lp, bed, s, v, plastic);
            }
        }
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.fillRect(bed, bedColour);
        p.setPen(QPen(grid, 1));
        for (double x = 50; x < bedX; x += 50)
            p.drawLine(at(bed, s, x, 0), at(bed, s, x, bedY));
        for (double y = 50; y < bedY; y += 50)
            p.drawLine(at(bed, s, 0, y), at(bed, s, bedX, y));
        p.drawPixmap(0, 0, layer);
        if (hasTail)
            strand(p, bed, s, tail, plastic.lighter(125));
        p.setPen(QPen(pal.mid().color(), 1));
        p.setBrush(Qt::NoBrush);
        p.drawRect(bed);

        // how high the nozzle is over the bed
        QRectF g(width() - 30, bed.top(), 10, bed.height());
        p.fillRect(g, bedColour);
        p.drawRect(g);
        if (known()) {
            double z = qBound(0.0, pos[3], tall);
            double y = g.bottom() - z / tall * g.height();
            p.fillRect(QRectF(g.left(), y, g.width(), g.bottom() - y), plastic);
            p.setPen(pal.windowText().color());
            QFont f = font();
            f.setPointSizeF(f.pointSizeF() * 0.85);
            p.setFont(f);
            p.drawText(QRectF(g.left() - 30, qMax(g.top(), y - 16), 70, 14), Qt::AlignHCenter, QString::number(pos[3], 'f', 1));

            QPointF c = at(bed, s, pos[1], pos[2]);
            p.setPen(QPen(dark ? Qt::white : Qt::black, 1.5));
            p.setBrush(QColor(220, 60, 50));
            p.drawEllipse(c, 4.5, 4.5);
            p.drawLine(c + QPointF(-9, 0), c + QPointF(-5, 0));
            p.drawLine(c + QPointF(5, 0), c + QPointF(9, 0));
            p.drawLine(c + QPointF(0, -9), c + QPointF(0, -5));
            p.drawLine(c + QPointF(0, 5), c + QPointF(0, 9));
        } else {
            p.setPen(pal.placeholderText().color());
            p.drawText(bed, Qt::AlignCenter | Qt::TextWordWrap, tr("Starts with the printer"));
        }
    }

private:
    nvm_motion *motion;
    QVector<float> strands;
    QPixmap layer;
    qsizetype drawn = 0;
    double layerZ = -1e9;
    bool redraw = true, hasTail = false;
    quint32 epoch = 0;
    double pos[7] = {-1, 0, 0, 0, 0, 0, 0}, used = 0;
    float tail[7] = {};
    double bedX = 220, bedY = 220, tall = 250;
};

// The last minutes of nozzle and bed temperature.
class TempGraph : public QWidget
{
public:
    explicit TempGraph(QWidget *parent = nullptr) : QWidget(parent) { setMinimumHeight(70); }
    void add(double hotend, double bed)
    {
        h.append(hotend);
        b.append(bed);
        if (h.size() > 600) {
            h.removeFirst();
            b.removeFirst();
        }
        update();
    }
    void clear()
    {
        h.clear();
        b.clear();
        update();
    }
    QSize sizeHint() const override { return {260, 80}; }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPalette pal = palette();
        QRectF r = QRectF(rect()).adjusted(28, 4, -2, -4);
        p.fillRect(r, pal.base());
        double top = 100;
        for (double v : h)
            top = qMax(top, v);
        top = std::ceil((top + 10) / 50) * 50;
        QFont f = font();
        f.setPointSizeF(f.pointSizeF() * 0.8);
        p.setFont(f);
        for (double v = 0; v <= top; v += top > 200 ? 100 : 50) {
            double y = r.bottom() - v / top * r.height();
            p.setPen(QPen(pal.mid().color(), 0.5));
            p.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
            p.setPen(pal.placeholderText().color());
            p.drawText(QRectF(0, y - 7, 25, 14), Qt::AlignRight | Qt::AlignVCenter, QString::number(v));
        }
        auto line = [&](const QVector<double> &d, QColor c) {
            if (d.size() < 2)
                return;
            QPolygonF pts;
            for (qsizetype i = 0; i < d.size(); i++)
                pts << QPointF(r.right() - (d.size() - 1 - i) * r.width() / 599.0, r.bottom() - qBound(0.0, d[i], top) / top * r.height());
            p.setPen(QPen(c, 1.6));
            p.drawPolyline(pts);
        };
        line(b, QColor(60, 130, 220));
        line(h, QColor(225, 90, 50));
    }

private:
    QVector<double> h, b;
};

// A strip of lights, each in the colour it shows.
class LedStrip : public QWidget
{
public:
    explicit LedStrip(QWidget *parent = nullptr) : QWidget(parent) { setFixedHeight(18); }
    void set(const QVector<QColor> &c)
    {
        if (c != colours) {
            colours = c;
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(palette().mid().color(), 1));
        // 17 pixels a light, closer together when the strip is longer than the widget is wide
        const double step = colours.isEmpty() ? 17.0 : qMin(17.0, (width() - 2.0) / colours.size());
        for (qsizetype i = 0; i < colours.size(); i++) {
            p.setBrush(colours[i]);
            p.drawEllipse(QRectF(1 + i * step, 2, qMin(13.0, step - 1), 13));
        }
    }

private:
    QVector<QColor> colours;
};
