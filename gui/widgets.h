// The window's own widgets: the printer's screen, the picture of the machine, the temperatures.
#pragma once
#include <QtWidgets>
#include <QtConcurrent>
#include <QtMath>
#include <functional>
#include "scribbler.h"
#include "macos_activity.h"
#include "timing.h"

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

// A list's columns as a person wants them: every divider can be dragged, a double click on one
// fits its column to what is in it, one column (`fill`, the describing one) takes the width
// that is left, the others are as wide as their contents until they are dragged, and what was
// dragged is remembered under `key` for the next window. A list too narrow for all of it
// scrolls sideways rather than squeeze the filling column under `least`. Call fit() after the
// rows changed.
class Columns : public QObject
{
public:
    Columns(QTreeWidget *tree, int fill, const QString &key, int least = 180)
        : QObject(tree), tree(tree), fill(fill), key("columns/" + key), least(least)
    {
        auto *h = tree->header();
        h->setStretchLastSection(false);
        h->setSectionResizeMode(QHeaderView::Interactive);
        h->setSectionsMovable(false);
        tree->setTextElideMode(Qt::ElideMiddle);
        const QStringList saved = QSettings().value(this->key).toStringList();
        for (int c = 0; c < tree->columnCount(); c++) {
            chosen << (c < saved.size() && c != fill ? saved[c].toInt() : 0);
            grown << 0;
        }
        connect(h, &QHeaderView::sectionResized, this, [this](int c, int was, int now) { dragged(c, was, now); });
        // (the view's own answer to the double click has fitted the column already: it is no longer one dragged)
        connect(h, &QHeaderView::sectionHandleDoubleClicked, this, [this](int c) {
            if (c >= 0 && c < chosen.size()) {
                chosen[c] = 0;
                grown[c] = 0;
                remember();
                fit();
            }
        });
        tree->viewport()->installEventFilter(this);
    }

    // The columns nobody dragged, as wide as their contents (while `growing`, never narrower
    // than a moment ago: a state that changes as work goes on would make the dividers dance);
    // the filling column, what is left.
    void fit(bool growing = false)
    {
        const int room = tree->viewport()->width();
        QList<int> widths;
        int all = least;
        for (int c = 0; c < chosen.size(); c++) {
            int w = c == fill ? 0 : chosen[c];
            if (c != fill && w <= 0) {
                // (a column's contents may be long: not more than half of the list)
                w = qMin(qMax(static_cast<QAbstractItemView *>(tree)->sizeHintForColumn(c), tree->header()->sectionSizeHint(c)) + 6, qMax(120, room / 2));
                grown[c] = w = growing ? qMax(w, grown[c]) : w;
            }
            widths << w;
            all += w;
        }
        // more than the list is wide: the widest of the columns nobody dragged give way, down
        // to a width that still says something, before the list has to scroll sideways
        while (all > room) {
            int widest = -1;
            for (int c = 0; c < widths.size(); c++)
                if (c != fill && chosen[c] <= 0 && widths[c] > 90 && (widest < 0 || widths[c] > widths[widest]))
                    widest = c;
            if (widest < 0)
                break;
            const int less = qMin(all - room, qMin(widths[widest] - 90, 24));
            widths[widest] -= less;
            all -= less;
        }
        own = true;
        for (int c = 0; c < widths.size(); c++)
            if (c != fill)
                tree->header()->resizeSection(c, widths[c]);
        own = false;
        rest();
    }

    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (e->type() == QEvent::Resize)
            QTimer::singleShot(0, this, [this] { rest(); });
        return QObject::eventFilter(o, e);
    }

private:
    void rest()
    {
        int others = 0;
        for (int c = 0; c < chosen.size(); c++)
            if (c != fill)
                others += tree->header()->sectionSize(c);
        own = true;
        tree->header()->resizeSection(fill, qMax(least, tree->viewport()->width() - others));
        own = false;
    }

    void dragged(int c, int was, int now)
    {
        if (own || c < 0 || c >= chosen.size())
            return;
        if (c == fill) {
            // the filling column's own divider: the column after it gives or takes
            const int next = c + 1;
            if (next < chosen.size()) {
                chosen[next] = qMax(40, tree->header()->sectionSize(next) - (now - was));
                own = true;
                tree->header()->resizeSection(next, chosen[next]);
                own = false;
            }
        } else {
            chosen[c] = qMax(30, now);
        }
        remember();
        rest();
    }

    void remember()
    {
        QStringList l;
        for (int w : chosen)
            l << QString::number(w);
        QSettings().setValue(key, l);
    }

    QTreeWidget *tree;
    int fill;
    QString key;
    int least;
    QList<int> chosen, grown;      // widths chosen by dragging (0: as the contents), and the widest fitted
    bool own = false;
};

// A cell of a list that can show work going on: BusyRole on the item's column is -1 for work
// without a measure (a block that moves), 0 to 100 for a share done (a bar), unset for none.
// The list is to be repainted while anything is busy (Busy::watch does that).
class Busy : public QStyledItemDelegate
{
public:
    enum { Role = Qt::UserRole + 40, Width = 64 };
    using QStyledItemDelegate::QStyledItemDelegate;

    // On these columns of a list; the list is repainted ten times a second while a cell is busy.
    static void watch(QTreeWidget *tree, std::initializer_list<int> columns)
    {
        auto *d = new Busy(tree);
        for (int c : columns)
            tree->setItemDelegateForColumn(c, d);
        auto *t = new QTimer(tree);
        connect(t, &QTimer::timeout, tree, [tree, columns = QList<int>(columns)] {
            for (QTreeWidgetItemIterator it(tree); *it; ++it)
                for (int c : columns)
                    if ((*it)->data(c, Role).isValid()) {
                        tree->viewport()->update();
                        return;
                    }
        });
        t->start(100);
    }

    static void set(QTreeWidgetItem *it, int column, bool busy, int percent = -1)
    {
        const QVariant v = busy ? QVariant(qBound(-1, percent, 100)) : QVariant();
        if (it->data(column, Role) != v)
            it->setData(column, Role, v);
    }

    QSize sizeHint(const QStyleOptionViewItem &o, const QModelIndex &i) const override
    {
        QSize s = QStyledItemDelegate::sizeHint(o, i);
        if (i.data(Role).isValid())
            s.rwidth() += Width + 10;
        return s;
    }

    void paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &i) const override
    {
        const QVariant v = i.data(Role);
        if (!v.isValid()) {
            // (what is said of a thing is cut at its end, not in its middle as a path is)
            QStyleOptionViewItem plain = option;
            plain.textElideMode = Qt::ElideRight;
            QStyledItemDelegate::paint(p, plain, i);
            return;
        }
        QStyleOptionViewItem o = option;
        initStyleOption(&o, i);
        const QWidget *w = option.widget;
        QStyle *style = w ? w->style() : QApplication::style();
        // the row's own background under all of the cell, the text in what the bar leaves
        QStyleOptionViewItem back = o;
        back.text.clear();
        back.icon = QIcon();
        style->drawControl(QStyle::CE_ItemViewItem, &back, p, w);
        QStyleOptionViewItem words = option;
        words.rect.setRight(option.rect.right() - Width - 10);
        words.textElideMode = Qt::ElideRight;
        words.state &= ~QStyle::State_HasFocus;
        QStyledItemDelegate::paint(p, words, i);
        const QRectF track(option.rect.right() - Width - 4, option.rect.center().y() - 3, Width, 7);
        const bool marked = option.state & QStyle::State_Selected;
        QColor ink = o.palette.color(marked ? QPalette::HighlightedText : QPalette::Highlight);
        QColor bed = o.palette.color(marked ? QPalette::HighlightedText : QPalette::Text);
        bed.setAlphaF(0.22);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(Qt::NoPen);
        p->setBrush(bed);
        p->drawRoundedRect(track, 3.5, 3.5);
        p->setBrush(ink);
        const int percent = v.toInt();
        if (percent >= 0) {
            if (percent > 0)
                p->drawRoundedRect(QRectF(track.left(), track.top(), qMax(7.0, track.width() * percent / 100.0), track.height()), 3.5, 3.5);
        } else {
            // a block that goes to and fro, once in a second and a half
            const double phase = (QDateTime::currentMSecsSinceEpoch() % 1500) / 750.0;      // 0 .. 2
            const double at = phase < 1 ? phase : 2 - phase, block = track.width() * 0.3;
            p->drawRoundedRect(QRectF(track.left() + (track.width() - block) * at, track.top(), block, track.height()), 3.5, 3.5);
        }
        p->restore();
    }
};

// Windows keeps time for timers and waits by a clock tick of 15.6 ms unless a program asks for a
// finer one, and Windows 11 may ignore the request for a window that is covered or minimised.
// While a printer's screen or 3D view exists, this program asks for 1 ms and declines that
// (and the "efficiency" speed that goes with it); the views' own timers are exact ones there
// (a 33 ms timer by the tick comes every 47 ms). On macOS it tells the system of an activity
// that is not to be napped or have its timers put off (macos_activity.h). Nothing on Linux.
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <mmsystem.h>
// windows.h's old macros would rename ordinary variables here and in what includes this
#undef near
#undef far
#undef small
#endif
class FineTimers
{
public:
    FineTimers() { hold(1); }
    ~FineTimers() { hold(-1); }
    FineTimers(const FineTimers &) = delete;
    FineTimers &operator=(const FineTimers &) = delete;
    static void exact(QTimer *t)
    {
#ifdef Q_OS_WIN
        t->setTimerType(Qt::PreciseTimer);
#else
        Q_UNUSED(t);
#endif
    }

private:
    static void hold(int by)
    {
#ifdef Q_OS_WIN
        static int held = 0;
        const bool was = held > 0;
        held += by;
        if (!was && held > 0) {
            // ProcessPowerThrottling (4): execution speed (1) and timer resolution (4) under this
            // program's control and off; Windows 10 knows the first only and refuses the pair
            struct { ULONG version, control, state; } t = { 1, 0x1 | 0x4, 0 };
            typedef BOOL (WINAPI *SetInfo)(HANDLE, int, void *, DWORD);
            HMODULE k = GetModuleHandleW(L"kernel32.dll");
            auto set = k ? reinterpret_cast<SetInfo>(reinterpret_cast<void *>(GetProcAddress(k, "SetProcessInformation"))) : nullptr;
            if (set && !set(GetCurrentProcess(), 4, &t, sizeof(t))) {
                t.control = 0x1;
                set(GetCurrentProcess(), 4, &t, sizeof(t));
            }
            timeBeginPeriod(1);
        } else if (was && held <= 0) {
            timeEndPeriod(1);
        }
#elif defined(Q_OS_MACOS)
        static int held = 0;
        static void *activity = nullptr;
        const bool was = held > 0;
        held += by;
        if (!was && held > 0) {
            activity = macActivityBegin("an emulated printer is shown");
        } else if (was && held <= 0) {
            macActivityEnd(activity);
            activity = nullptr;
        }
#else
        Q_UNUSED(by);
#endif
    }
};

// The printer's touch screen, live; the mouse is the finger.
class ScreenView : public QWidget
{
public:
    // (endpoint: another of the printer's screens than its own - the SV08's touch screen beside its LCD)
    explicit ScreenView(const QString &id, QWidget *parent = nullptr, const QString &endpoint = QString()) : QWidget(parent)
    {
        screen = endpoint.isEmpty() ? nvm_screen_open(id.toUtf8().constData())
                                    : nvm_screen_open_at(id.toUtf8().constData(), endpoint.toUtf8().constData());
        setMinimumSize(160, 120);
        setCursor(Qt::PointingHandCursor);
        auto *t = new QTimer(this);
        FineTimers::exact(t);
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
    // A printer whose screen is not emulated yet (the Snapmaker U1's): what to say in the
    // picture's place while it runs, so that a blank window is not taken for a broken one.
    void setNote(const QString &text)
    {
        note = text;
        update();
    }
    void setInteractive(bool on)
    {
        interactive = on;
        setCursor(on ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }
    // A screen with a knob under it (the SV08's LCD of 128 x 64 dots, which the emulator shows
    // four pixels a dot): the picture keeps to whole pixels a dot, and with the keyboard's
    // focus the arrow keys turn the knob and Enter presses it.
    void setKnob(bool on)
    {
        knob = on;
        setFocusPolicy(on ? Qt::ClickFocus : Qt::NoFocus);     // (not by Tab, nor at the window's start)
        QSizePolicy sp = sizePolicy();
        sp.setHeightForWidth(on);
        setSizePolicy(sp);
        updateGeometry();
        update();
    }
    // The knob turned by so many detents: to the right (clockwise, the way that goes down a
    // menu's list) above zero. On the wire a detent is a notch of the mouse wheel, down for right.
    void turnKnob(int detents)
    {
        if (!img.isNull() && interactive && detents)
            nvm_screen_wheel(screen, img.width() / 2, img.height() / 2, -detents);
    }
    // ... and pressed, or let go (the left mouse button on the wire)
    void pressKnob(bool down)
    {
        if (!img.isNull() && interactive && down != knobDown) {
            // a press lasts at least 120 ms: the firmware looks at the button every few ms
            // of its own time, and a click of the mouse can be quicker than that
            if (!down && knobHeld.isValid() && knobHeld.elapsed() < 120) {
                QTimer::singleShot(int(120 - knobHeld.elapsed()), this, [this] { pressKnob(false); });
                return;
            }
            knobDown = down;
            if (down)
                knobHeld.start();
            nvm_screen_pointer(screen, img.width() / 2, img.height() / 2, down);
        }
    }
    // a short press
    void clickKnob()
    {
        pressKnob(true);
        QTimer::singleShot(150, this, [this] { pressKnob(false); });
    }
    // The mouse came over the screen or its knob, or left: while it is there the keys go to
    // the knob, without a click first; whoever had them before gets them back after. (After
    // a click on the screen they stay, as with any other part of the window.)
    void hover(bool in)
    {
        if (!knob)
            return;
        if (in && !hasFocus()) {
            keysFrom = QApplication::focusWidget();
            lent = true;
            setFocus(Qt::OtherFocusReason);
        } else if (!in && lent) {
            lent = false;
            if (hasFocus()) {
                if (keysFrom && keysFrom->isVisible())
                    keysFrom->setFocus(Qt::OtherFocusReason);
                else
                    clearFocus();
            }
        }
    }
    // A screen that takes the width it is given and is as high as its picture then is (the
    // SV08's touch screen above its knob LCD): it does not make the window wider.
    void setFitWidth(bool on)
    {
        fitWidth = on;
        zoom = on ? 0 : zoom;
        QSizePolicy sp = sizePolicy();
        sp.setHeightForWidth(on);
        setSizePolicy(sp);
        updateGeometry();
        update();
    }
    // the point of the widget at x, y from 0 to 1 across the picture (the selftest's finger)
    QPointF pictureAt(double x, double y) const
    {
        QRectF r = target();
        return r.topLeft() + QPointF(x * r.width(), y * r.height());
    }
    bool connected() const { return nvm_screen_connected(screen); }
    QImage image() const { return img.copy(); }
    QSize screenSize() const { return img.isNull() ? fallback : img.size(); }
    void setFallbackSize(QSize s) { fallback = s; }
    std::function<void()> onResize;     // the screen's own size became known or changed

    QSize sizeHint() const override
    {
        if (knob)       // (the window is not made wider for it: see target())
            return knobDots() * 2 + QSize(8, 8);
        QSize s = screenSize();
        if (fitWidth)   // (nor for this one)
            return QSize(264, 264 * s.height() / qMax(1, s.width()));
        return zoom > 0 ? s * zoom : s;
    }
    // a knob display is as high as its picture at the whole scale that the width allows (the
    // layout centres it, with its knob, in the room there is)
    bool hasHeightForWidth() const override { return knob || fitWidth; }
    int heightForWidth(int w) const override
    {
        if (fitWidth) {
            const QSize s = screenSize();
            return w * s.height() / qMax(1, s.width());
        }
        const QSize dots = knobDots();
        return knob ? dots.height() * qMax(1, (w - 8) / dots.width()) + 8 : -1;
    }
    // the dots of a knob display (the emulator's picture of it: four pixels a dot)
    QSize knobDots() const
    {
        return img.isNull() || img.width() % 4 || img.height() % 4 ? QSize(128, 64) : img.size() / 4;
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
        if (knob) {
            // whatever the zoom: as large as fits, in whole pixels a dot of the display (the
            // emulator's picture has four pixels a dot), centred, down at the knob under it
            const QSize dots = knobDots();
            const int k = qMax(1, qMin((width() - 8) / dots.width(), (height() - 8) / dots.height()));
            s = QSizeF(dots.width() * k, dots.height() * k);
            return QRectF(QPointF((width() - s.width()) / 2, qMax(0.0, height() - s.height() - 4)), s);
        }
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
        if (!note.isEmpty()) {
            // a screen that is not emulated yet: said, in the picture's place
            p.fillRect(r, Qt::black);
            p.setPen(QColor(190, 190, 195));
            // (within what is in view of the picture's place: the window may show less than all of it)
            const QRectF seen = QRectF(visibleRegion().boundingRect()) & r;
            p.drawText(seen.adjusted(12, 12, -12, -12), Qt::AlignCenter | Qt::TextWordWrap, note);
            return;
        }
        // whole multiples stay crisp; anything else is smoothed
        double f = r.width() / img.width();
        p.setRenderHint(QPainter::SmoothPixmapTransform, qAbs(f - qRound(f)) > 0.01);
        p.drawImage(r, img);
        if (knob && hasFocus()) {               // the keys go to the knob
            p.setPen(QPen(palette().color(QPalette::Highlight), 2));
            p.drawRect((r.adjusted(-3, -3, 3, 3) & QRectF(rect()).adjusted(1, 1, -1, -1)));
        }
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
        if (knob) {
            setFocus(Qt::MouseFocusReason);
            lent = false;                       // a click: the keys stay here when the mouse leaves
        }
        if (e->button() == Qt::LeftButton) {
            pressed = true;
            if (knob)                           // a click on the picture presses the knob
                pressKnob(true);
            else
                finger(e, true);
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (pressed && !knob)
            finger(e, true);
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton && pressed) {
            pressed = false;
            if (knob)
                pressKnob(false);
            else
                finger(e, false);
        }
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        if (!knob)
            return QWidget::keyPressEvent(e);
        switch (e->key()) {
        case Qt::Key_Right: case Qt::Key_Down: turnKnob(1); break;
        case Qt::Key_Left: case Qt::Key_Up: turnKnob(-1); break;
        case Qt::Key_Return: case Qt::Key_Enter: case Qt::Key_Space:
            if (!e->isAutoRepeat())
                pressKnob(true);
            break;
        default: return QWidget::keyPressEvent(e);
        }
    }
    void keyReleaseEvent(QKeyEvent *e) override
    {
        if (knob && !e->isAutoRepeat() && (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter || e->key() == Qt::Key_Space))
            pressKnob(false);
        else
            QWidget::keyReleaseEvent(e);
    }
    void focusInEvent(QFocusEvent *) override { update(); }
    void focusOutEvent(QFocusEvent *) override
    {
        pressKnob(false);
        lent = false;
        update();
    }
    void enterEvent(QEnterEvent *) override { hover(true); }
    void leaveEvent(QEvent *) override { hover(false); }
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
    FineTimers fine;
    nvm_screen *screen;
    QImage img;
    QString note;                       // said in the picture's place (setNote)
    int wheelTurn = 0;                  // eighths of a degree not yet made a notch of
    QSize fallback{480, 272};
    quint64 generation = ~quint64(0);
    double zoom = 1;
    bool pressed = false, interactive = true, knob = false, knobDown = false, fitWidth = false;
    QElapsedTimer knobHeld;             // since the knob was pressed
    bool lent = false;                  // the keys are here only while the mouse is (hover)
    QPointer<QWidget> keysFrom;         // ... and go back to this
};

// The knob under a screen that has one: a dial to turn (the wheel over it, or dragged round by
// the mouse) and to press (a click on it), with a button for each of the three beside it, and a
// lamp for the beeper. It does to the ScreenView what the wheel and a click on the picture do.
class KnobDial : public QWidget
{
public:
    explicit KnobDial(ScreenView *screen, QWidget *parent = nullptr) : QWidget(parent), screen(screen)
    {
        setFixedSize(76, 76);
        setCursor(Qt::PointingHandCursor);
        setToolTip(tr("The printer's knob. Turn: the mouse wheel over it, or drag its rim round. Press: click its middle (hold for a long press)."));
    }
    // a detent to the right (clockwise) or, below zero, to the left
    void turn(int detents)
    {
        angle += detents * 18;
        screen->turnKnob(detents);
        update();
    }
    void press(bool down)
    {
        held = down;
        screen->pressKnob(down);
        update();
    }
    void click()
    {
        press(true);
        QTimer::singleShot(150, this, [this] { press(false); });
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPointF c(width() / 2.0, height() / 2.0);
        const double r = qMin(width(), height()) / 2.0 - 4;
        const bool on = isEnabled();
        // the ring of detents round it
        p.setPen(QPen(QColor(on ? 150 : 90, on ? 150 : 90, on ? 155 : 95), 1.5));
        for (int k = 0; k < 20; k++) {
            const double a = qDegreesToRadians(k * 18.0);
            p.drawLine(c + QPointF(qSin(a), -qCos(a)) * (r - 4), c + QPointF(qSin(a), -qCos(a)) * r);
        }
        // the knob: smaller while pressed in
        const double kr = (r - 8) * (held ? 0.93 : 1);
        QRadialGradient g(c - QPointF(kr * 0.3, kr * 0.3), kr * 1.6);
        g.setColorAt(0, on ? QColor(92, 94, 100) : QColor(60, 60, 64));
        g.setColorAt(1, on ? QColor(34, 35, 38) : QColor(40, 40, 43));
        p.setPen(QPen(QColor(16, 16, 18), 2));
        p.setBrush(g);
        p.drawEllipse(c, kr, kr);
        // its middle, where a click presses it
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(on ? QColor(120, 122, 130) : QColor(70, 70, 74), 1));
        p.drawEllipse(c, (r - 8) * 0.55 * (held ? 0.93 : 1), (r - 8) * 0.55 * (held ? 0.93 : 1));
        // its mark
        const double a = qDegreesToRadians(double(angle));
        p.setPen(Qt::NoPen);
        p.setBrush(on ? QColor(240, 244, 255) : QColor(120, 120, 125));
        p.drawEllipse(c + QPointF(qSin(a), -qCos(a)) * kr * 0.7, 3.5, 3.5);
    }
    void wheelEvent(QWheelEvent *e) override
    {
        wheelTurn += e->angleDelta().y();
        int notches = wheelTurn / 120;
        wheelTurn -= notches * 120;
        if (notches)
            turn(-notches);                     // the wheel down: to the right, down a list
        e->accept();
    }
    double angleAt(const QPointF &at) const { return qRadiansToDegrees(qAtan2(at.x() - width() / 2.0, height() / 2.0 - at.y())); }
    // the middle of the knob: a click there presses it (for as long as the button is held);
    // anywhere else on it the mouse turns it, dragged round
    bool inMiddle(const QPointF &at) const
    {
        return QLineF(at, QPointF(width() / 2.0, height() / 2.0)).length() < (qMin(width(), height()) / 2.0 - 12) * 0.55;
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton)
            return;
        down = true;
        dragged = false;
        from = e->position();
        last = angleAt(from);
        carried = 0;
        if (inMiddle(from)) {
            middle = true;
            press(true);
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!down || middle)
            return;
        if (!dragged && (e->position() - from).manhattanLength() < 6)
            return;
        dragged = true;
        double now = angleAt(e->position()), d = now - last;
        d += d > 180 ? -360 : d < -180 ? 360 : 0;
        last = now;
        carried += d;
        int detents = int(carried / 18);
        carried -= detents * 18;
        if (detents)
            turn(detents);
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton || !down)
            return;
        down = false;
        if (middle) {
            middle = false;
            press(false);
        } else if (!dragged)
            click();
    }

private:
    ScreenView *screen;
    int angle = 0, wheelTurn = 0;
    bool held = false, down = false, dragged = false, middle = false;
    QPointF from;
    double last = 0, carried = 0;
};

class KnobPanel : public QWidget
{
public:
    explicit KnobPanel(ScreenView *screen, QWidget *parent = nullptr) : QWidget(parent), screen(screen)
    {
        // under the screen, in one row: a step left, the knob (its middle presses it), a step
        // right; under them a line of help and the beeper
        auto *v = new QVBoxLayout(this);
        v->setContentsMargins(4, 4, 4, 4);
        v->setSpacing(2);
        dial = new KnobDial(screen);
        auto *row = new QHBoxLayout;
        row->setSpacing(10);
        left = new QToolButton;
        left->setArrowType(Qt::LeftArrow);
        left->setToolTip(tr("Turn the knob one step to the left: up a list (key: Left or Up)"));
        left->setAutoRepeat(true);
        right = new QToolButton;
        right->setArrowType(Qt::RightArrow);
        right->setToolTip(tr("Turn the knob one step to the right: down a list (key: Right or Down)"));
        right->setAutoRepeat(true);
        for (QAbstractButton *b : {left, right})
            b->setFocusPolicy(Qt::NoFocus);     // the keys stay with the screen
        row->addStretch(1);
        row->addWidget(left);
        row->addWidget(dial);
        row->addWidget(right);
        row->addStretch(1);
        v->addLayout(row);
        connect(left, &QToolButton::clicked, this, [this] { dial->turn(-1); });
        connect(right, &QToolButton::clicked, this, [this] { dial->turn(1); });
        auto *line = new QHBoxLayout;
        line->setSpacing(10);
        hint = new QLabel(tr("Turn: wheel or drag - Press: click the middle - Keys (mouse over the screen or knob): arrows, Enter"));
        hint->setAlignment(Qt::AlignCenter);
        hint->setWordWrap(true);
        QFont f = hint->font();
        f.setPointSizeF(f.pointSizeF() * 0.85);
        hint->setFont(f);
        hint->setToolTip(tr("Right and Down (and the wheel down) go down a list, Left and Up go up; Enter presses the knob. "
                            "The wheel over the screen's picture turns the knob too, and a click on it presses. "
                            "A frame round the screen shows that the keys go to the knob; after a click on the screen they stay there."));
        hint->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        beeper = new QLabel;
        beeper->setFont(f);
        line->addWidget(hint, 1);
        line->addWidget(beeper);
        v->addLayout(line);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);    // (the window is no wider for it)
        setBeeper(false, 0);
    }
    KnobDial *dial;
    QToolButton *left, *right;

    void setRunning(bool on)
    {
        for (QWidget *w : {static_cast<QWidget *>(dial), static_cast<QWidget *>(left), static_cast<QWidget *>(right)})
            w->setEnabled(on);
        dial->update();
    }
    // the beeper: sounding now, and how often it has sounded since the printer was switched on
    void setBeeper(bool on, int count)
    {
        const bool lit = on || count != beeps;
        beeps = count;
        beeper->setText(count ? tr("♪ %1").arg(count) : tr("♪"));
        beeper->setToolTip(tr("The printer's beeper: lit while it sounds, with how often it has since the start. No sound is played."));
        beeper->setStyleSheet(lit ? "color: #ffd24a; font-weight: bold" : "color: gray");
    }

protected:
    // the mouse over the knob's row: the keys go to the knob, as over the screen
    void enterEvent(QEnterEvent *) override { screen->hover(true); }
    void leaveEvent(QEvent *) override { screen->hover(false); }

private:
    ScreenView *screen;
    QLabel *beeper, *hint;
    int beeps = 0;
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

    // the strip's name in the printer's configuration ("Screen_Colour"), written after its lights
    void setName(const QString &n)
    {
        if (n != name) {
            name = n;
            setToolTip(tr("Lights \"%1\" ([neopixel %1] in the printer's configuration), as the firmware drives them").arg(n));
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
        const double room = width() - 2.0 - (name.isEmpty() ? 0 : fontMetrics().horizontalAdvance(name) + 8);
        const double step = colours.isEmpty() ? 17.0 : qMax(3.0, qMin(17.0, room / colours.size()));
        for (qsizetype i = 0; i < colours.size(); i++) {
            p.setBrush(colours[i]);
            p.drawEllipse(QRectF(1 + i * step, 2, qMin(13.0, step - 1), 13));
        }
        if (!name.isEmpty()) {
            p.setPen(palette().color(QPalette::PlaceholderText));
            p.drawText(QRectF(1 + colours.size() * step + 6, 0, width(), height()), Qt::AlignLeft | Qt::AlignVCenter, name);
        }
    }

private:
    QVector<QColor> colours;
    QString name;
};
