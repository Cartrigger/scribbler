// A terminal on one of the printer's serial ports (its Linux console, our shell): the grid of
// cells the library's terminal keeps (host/core/src/term.rs, through nvm_term_...) painted in a
// fixed-width font, and the keys sent to it. Nothing here knows an escape sequence.
#pragma once
#include <cmath>
#include "widgets.h"

class TerminalView : public QWidget
{
public:
    TerminalView(const QString &id, const QString &which, QWidget *parent = nullptr) : QWidget(parent), id(id), which(which)
    {
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setCursor(Qt::IBeamCursor);
        setMinimumSize(200, 120);
        font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        font.setStyleHint(QFont::Monospace);
        font.setKerning(false);
        if (font.pointSizeF() < 10)
            font.setPointSizeF(10);
        measure();
        bar = new QScrollBar(Qt::Vertical, this);
        bar->setCursor(Qt::ArrowCursor);
        connect(bar, &QScrollBar::valueChanged, this, [this](int v) {
            if (term && !settingBar)
                nvm_term_scroll_to(term, quint32(qMax(0, bar->maximum() - v)));
        });
        fitSoon = new QTimer(this);
        fitSoon->setSingleShot(true);
        fitSoon->setInterval(80);
        connect(fitSoon, &QTimer::timeout, this, [this] { fit(); });
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { refresh(); });
        t->start(33);
    }
    ~TerminalView() override
    {
        if (term)
            nvm_term_close(term);
    }

    // whether the printer runs, as the window knows it: for what is said while not connected
    void setRunning(bool on)
    {
        if (running != on) {
            running = on;
            update();
        }
    }
    bool connected() const { return state == 1; }
    std::function<QString()> whyNot;    // what to say while not connected, where the usual words do not fit (adb; empty: nothing)
    QString port() const { return which; }

    // The console and the shell are attached to only when asked (nvm_term_attach): until then the
    // page shows the port's log as the emulator writes it, and the port is free for others.
    void attach()
    {
        open();
        nvm_term_attach(term);
        refresh(true);
    }
    void detach()
    {
        if (term)
            nvm_term_detach(term);
        refresh(true);
    }
    // 0 not attached, 1 attached, 2 another has it (when last asked), 3 attaching
    int portState() const { return state; }
    QString holderName() const { return holder; }
    QString whyOff() const { return why; }
    bool isRunning() const { return running; }
    std::function<void()> stateChanged;     // the state above changed
    // adb: the shell was left ("exit") while the connection lives; shellAgain opens another
    bool shellEnded() const { return term && nvm_term_ended(term); }
    void shellAgain()
    {
        if (term)
            nvm_term_again(term);
    }

    // Keys as if typed (the selftest): the text's characters, with \r for Enter and \x1b for Escape.
    void type(const QString &text)
    {
        for (const QChar c : text) {
            const int key = c == '\r' ? Qt::Key_Return : c == QChar(0x1b) ? Qt::Key_Escape : 0;
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier, key ? QString() : QString(c));
            QApplication::sendEvent(this, &press);
        }
    }
    // The far end is a serial line and is never told the window's size; this types the command that tells it.
    void tellSize()
    {
        if (term && connected()) {
            const QByteArray c = QStringLiteral("stty rows %1 cols %2\r").arg(view.rows).arg(view.cols).toUtf8();
            nvm_term_write(term, reinterpret_cast<const uint8_t *>(c.constData()), quint64(c.size()));
        }
    }
    void scrollBy(int lines)
    {
        if (term)
            nvm_term_scroll_to(term, quint32(qBound(0, int(view.offset) + lines, int(view.scrollback))));
    }

protected:
    void measure()
    {
        const QFontMetricsF m(font);
        cw = qMax(1.0, m.horizontalAdvance(QLatin1Char('M')));
        ch = qMax(1.0, std::ceil(m.height()));
        ascent = m.ascent();
    }

    // The terminal is opened when first looked at. adb's has its own Connect; the console and the
    // shell are attached when asked, or when shown if Preferences say so.
    void open()
    {
        if (!term) {
            term = nvm_term_open(id.toUtf8().constData(), which.toUtf8().constData());
            fit();
        }
    }
    void showEvent(QShowEvent *) override
    {
        open();
        if (which != "adb" && QSettings().value("preferences/terminal-attach-on-open", false).toBool() && (state == 0 || state == 2))
            attach();
    }
    void resizeEvent(QResizeEvent *) override
    {
        const int w = bar->sizeHint().width();
        bar->setGeometry(width() - w, 0, w, height());
        // (when the window has come to rest: at a new width the terminal wraps all its lines anew)
        fitSoon->start();
    }
    void fit()
    {
        if (!term)
            return;
        const int cols = qMax(2, int((width() - bar->width() - 2 * pad) / cw));
        const int rows = qMax(2, int((height() - 2 * pad) / ch));
        nvm_term_resize(term, rows, cols);
    }

    void refresh(bool hidden = false)
    {
        if (!term || (!isVisible() && !hidden))
            return;
        const quint64 g = nvm_term_generation(term);
        if (g == generation)
            return;
        generation = g;
        nvm_term_snapshot(term, &view, nullptr, 0);
        cells.resize(int(view.rows) * view.cols);
        if (!nvm_term_snapshot(term, &view, cells.data(), quint64(cells.size()))) {
            // (its size changed in between: the next round has it)
            generation = ~quint64(0);
            return;
        }
        const QJsonObject st = take(nvm_term_state_json(term));
        const int s = st["state"].toInt();
        if (s != state || st["holder"].toString() != holder || st["why"].toString() != why) {
            state = s;
            holder = st["holder"].toString();
            why = st["why"].toString();
            if (stateChanged)
                stateChanged();
        }
        settingBar = true;
        bar->setRange(0, int(view.scrollback));
        bar->setPageStep(view.rows);
        bar->setValue(int(view.scrollback) - int(view.offset));
        settingBar = false;
        update();
    }

    // ---- painting

    static QColor rgb(quint32 c) { return QColor(int(c >> 16 & 255), int(c >> 8 & 255), int(c & 255)); }
    const QColor ground{24, 24, 26}, ink{208, 207, 204}, marked{58, 92, 140};

    // a place in everything the terminal holds: lines counted from the top of the scrollback
    struct Place {
        qint64 line = 0;
        int col = 0;
        bool operator<(const Place &o) const { return line != o.line ? line < o.line : col < o.col; }
    };
    qint64 topLine() const { return qint64(view.scrollback) - qint64(view.offset); }
    bool selected(int row, int col) const
    {
        if (!hasSel)
            return false;
        const Place a = selA < selB ? selA : selB, b = selA < selB ? selB : selA, p{topLine() + row, col};
        return !(p < a) && !(b < p);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), ground);
        if (cells.isEmpty() || cells.size() < int(view.rows) * view.cols)
            return;
        QFont bold = font, italic = font, boldItalic = font;
        bold.setBold(true);
        italic.setItalic(true);
        boldItalic.setBold(true);
        boldItalic.setItalic(true);
        const bool live = connected();
        for (int row = 0; row < view.rows; row++) {
            const double y = pad + row * ch;
            const nvm_cell *line = cells.constData() + row * view.cols;
            for (int col = 0; col < view.cols; col++) {
                const nvm_cell &c = line[col];
                if (c.attrs & NVM_WIDE_REST)
                    continue;
                QColor fg = c.attrs & NVM_FG_DEFAULT ? ink : rgb(c.fg), bg = c.attrs & NVM_BG_DEFAULT ? ground : rgb(c.bg);
                if (c.attrs & NVM_INVERSE)
                    std::swap(fg, bg);
                if (c.attrs & NVM_DIM)
                    fg = QColor((fg.red() * 3 + bg.red() * 2) / 5, (fg.green() * 3 + bg.green() * 2) / 5, (fg.blue() * 3 + bg.blue() * 2) / 5);
                const bool cursor = live && view.cursor_visible && row == view.cursor_row && col == view.cursor_col;
                if (selected(row, col)) {
                    bg = marked;
                    fg = Qt::white;
                } else if (cursor && hasFocus()) {
                    std::swap(fg, bg);
                }
                const double x = pad + col * cw, w = c.attrs & NVM_WIDE ? 2 * cw : cw;
                if (bg != ground)
                    p.fillRect(QRectF(x, y, w, ch), bg);
                if (cursor && !hasFocus()) {
                    p.setPen(ink);
                    p.drawRect(QRectF(x + 0.5, y + 0.5, w - 1, ch - 1));
                }
                if (c.ch > 32) {
                    // a word at a time where the font allows: each starts on its own cell, so a font whose
                    // characters are not a whole number of pixels wide cannot drift far off the grid
                    int n = 1;
                    char32_t word[64] = {char32_t(c.ch)};
                    if (c.ch < 127 && !(c.attrs & NVM_WIDE) && !cursor)
                        while (n < 64 && col + n < view.cols && line[col + n].ch > 32 && line[col + n].ch < 127 && line[col + n].attrs == c.attrs
                               && line[col + n].fg == c.fg && line[col + n].bg == c.bg && selected(row, col + n) == selected(row, col)
                               && !(live && view.cursor_visible && row == view.cursor_row && col + n == view.cursor_col)) {
                            word[n] = char32_t(line[col + n].ch);
                            n++;
                        }
                    p.setFont(c.attrs & NVM_BOLD ? (c.attrs & NVM_ITALIC ? boldItalic : bold) : c.attrs & NVM_ITALIC ? italic : font);
                    p.setPen(fg);
                    if (n > 1 && bg != ground)
                        p.fillRect(QRectF(x, y, n * cw, ch), bg);
                    p.drawText(QPointF(x, y + ascent), QString::fromUcs4(word, n));
                    if (c.attrs & NVM_UNDERLINE)
                        p.fillRect(QRectF(x, y + ascent + 1, n * w, 1), fg);
                    col += n - 1;
                } else if (c.attrs & NVM_UNDERLINE) {
                    p.fillRect(QRectF(x, y + ascent + 1, w, 1), fg);
                }
            }
        }
        if (live)
            return;
        // not connected: what is shown is the end of the port's log, greyed, and why
        p.fillRect(rect().adjusted(0, 0, -bar->width(), 0), QColor(ground.red(), ground.green(), ground.blue(), which == "adb" ? 120 : 70));
        QString why;
        if (whyNot) {
            why = whyNot();
            if (why.isEmpty())
                return;
        }
        else if (state == 2)
            why = tr("In use by %1. One terminal at a time can have a port; this is its log so far.").arg(holder);
        else if (running)
            why = tr("Not connected. A printer started before its serial ports could be attached to must be switched off and on once; this is the log so far.");
        else
            why = tr("The printer is off: the end of its last log.");
        p.setFont(QApplication::font());
        const QRect room = rect().adjusted(8, 0, -bar->width() - 8, -6);
        QRect box = p.boundingRect(room, Qt::AlignBottom | Qt::AlignLeft | Qt::TextWordWrap, why);
        p.fillRect(box.adjusted(-8, -6, 8, 6), QColor(48, 48, 54));
        p.setPen(QColor(230, 230, 235));
        p.drawText(box, Qt::AlignBottom | Qt::AlignLeft | Qt::TextWordWrap, why);
    }

    // ---- keys

    // On a Mac the key marked Control is Qt's "Meta" (Qt's "Control" is the Command key, which
    // stays the key for the window's own commands); Option makes characters there, not Alt.
#ifdef Q_OS_MACOS
    static constexpr Qt::KeyboardModifier CtrlKey = Qt::MetaModifier, CommandKey = Qt::ControlModifier;
    static constexpr bool AltIsMeta = false;
#else
    static constexpr Qt::KeyboardModifier CtrlKey = Qt::ControlModifier;
    static constexpr bool AltIsMeta = true;
#endif

    // Tab is a key for the far end, not for going to the next widget
    bool focusNextPrevChild(bool) override { return false; }

    bool event(QEvent *e) override
    {
        // the window's shortcuts (Ctrl+P pauses, Ctrl+C copies the screen, Alt+M opens a menu)
        // are keys for the far end while the terminal has the keyboard
        if (e->type() == QEvent::ShortcutOverride) {
#ifdef Q_OS_MACOS
            if (static_cast<QKeyEvent *>(e)->modifiers() & CommandKey)
                return QWidget::event(e);
#endif
            e->accept();
            return true;
        }
        return QWidget::event(e);
    }

    void keyPressEvent(QKeyEvent *e) override
    {
        if (!term)
            return;
        const Qt::KeyboardModifiers m = e->modifiers();
        const bool shift = m & Qt::ShiftModifier, ctrl = m & CtrlKey, alt = AltIsMeta && (m & Qt::AltModifier);
        const int key = e->key();
#ifdef Q_OS_MACOS
        if (m & CommandKey) {
            if (key == Qt::Key_C)
                copy();
            else if (key == Qt::Key_V)
                paste(QClipboard::Clipboard);
            return;
        }
#endif
        // the terminal's own: Ctrl+Shift+C / V and Shift+Insert as terminals have them, Shift+PageUp / PageDown for the scrollback
        if (ctrl && shift && key == Qt::Key_C)
            return copy();
        if ((ctrl && shift && key == Qt::Key_V) || (shift && !ctrl && key == Qt::Key_Insert))
            return paste(QClipboard::Clipboard);
        if (shift && !ctrl && (key == Qt::Key_PageUp || key == Qt::Key_PageDown))
            return scrollBy(key == Qt::Key_PageUp ? view.rows - 1 : -(view.rows - 1));
        const quint32 mods = (shift ? NVM_SHIFT : 0) | (alt ? NVM_ALT : 0) | (ctrl ? NVM_CTRL : 0);
        quint32 code = 0;
        switch (key) {
        case Qt::Key_Return: case Qt::Key_Enter: code = NVM_KEY_ENTER; break;
        case Qt::Key_Tab: code = NVM_KEY_TAB; break;
        case Qt::Key_Backtab: code = NVM_KEY_BACKTAB; break;
        case Qt::Key_Backspace: code = NVM_KEY_BACKSPACE; break;
        case Qt::Key_Escape: code = NVM_KEY_ESCAPE; break;
        case Qt::Key_Up: code = NVM_KEY_UP; break;
        case Qt::Key_Down: code = NVM_KEY_DOWN; break;
        case Qt::Key_Right: code = NVM_KEY_RIGHT; break;
        case Qt::Key_Left: code = NVM_KEY_LEFT; break;
        case Qt::Key_Home: code = NVM_KEY_HOME; break;
        case Qt::Key_End: code = NVM_KEY_END; break;
        case Qt::Key_PageUp: code = NVM_KEY_PAGE_UP; break;
        case Qt::Key_PageDown: code = NVM_KEY_PAGE_DOWN; break;
        case Qt::Key_Insert: code = NVM_KEY_INSERT; break;
        case Qt::Key_Delete: code = NVM_KEY_DELETE; break;
        default:
            if (key >= Qt::Key_F1 && key <= Qt::Key_F12)
                code = NVM_KEY_F0 + 1 + quint32(key - Qt::Key_F1);
        }
        if (code) {
            nvm_term_key(term, code, 0, mods);
            return;
        }
        // a character with Ctrl: by the key, whatever text the platform made of it (Ctrl+C, Ctrl+], Ctrl+Space)
        if (ctrl && key >= Qt::Key_Space && key <= Qt::Key_AsciiTilde) {
            nvm_term_key(term, 0, quint32(key), mods & ~quint32(NVM_SHIFT));
            return;
        }
        const QString text = e->text();
        for (const uint cp : text.toUcs4())
            nvm_term_key(term, 0, cp, alt ? NVM_ALT : 0);
    }

    // ---- the mouse: marking text, the wheel

    Place placeAt(const QPointF &at) const
    {
        const int row = qBound(0, int((at.y() - pad) / ch), qMax(0, int(view.rows) - 1));
        const int col = qBound(0, int((at.x() - pad) / cw), qMax(0, int(view.cols) - 1));
        return {topLine() + row, col};
    }
    QString markedText() const
    {
        if (!term || !hasSel)
            return {};
        const Place a = selA < selB ? selA : selB, b = selA < selB ? selB : selA;
        return take(nvm_term_text_json(term, quint32(qMax<qint64>(0, a.line)), quint32(a.col), quint32(qMax<qint64>(0, b.line)), quint32(b.col)))["text"].toString();
    }
    void copy()
    {
        const QString t = markedText();
        if (!t.isEmpty())
            QApplication::clipboard()->setText(t);
    }
    void paste(QClipboard::Mode mode)
    {
        const QString t = QApplication::clipboard()->text(mode);
        if (term && !t.isEmpty())
            nvm_term_paste(term, t.toUtf8().constData());
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        setFocus();
        if (e->button() == Qt::LeftButton) {
            selA = selB = placeAt(e->position());
            hasSel = false;
            marking = true;
            update();
        } else if (e->button() == Qt::MiddleButton) {
            paste(QApplication::clipboard()->supportsSelection() ? QClipboard::Selection : QClipboard::Clipboard);
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!marking)
            return;
        // beyond the top or the bottom: the view follows
        if (e->position().y() < 0)
            scrollBy(1);
        else if (e->position().y() > height())
            scrollBy(-1);
        selB = placeAt(e->position());
        hasSel = hasSel || selB.line != selA.line || selB.col != selA.col;
        update();
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton || !marking)
            return;
        marking = false;
        // where the desk has a selection of its own (X11), marked text is in it at once
        if (hasSel && QApplication::clipboard()->supportsSelection())
            QApplication::clipboard()->setText(markedText(), QClipboard::Selection);
    }
    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton || cells.isEmpty())
            return;
        // the word under the mouse
        const Place at = placeAt(e->position());
        const int row = int(at.line - topLine());
        auto blank = [&](int col) { return cells[row * view.cols + col].ch <= 32 && !(cells[row * view.cols + col].attrs & NVM_WIDE_REST); };
        if (blank(at.col))
            return;
        int a = at.col, b = at.col;
        while (a > 0 && !blank(a - 1))
            a--;
        while (b + 1 < view.cols && !blank(b + 1))
            b++;
        selA = {at.line, a};
        selB = {at.line, b};
        hasSel = true;
        marking = false;
        if (QApplication::clipboard()->supportsSelection())
            QApplication::clipboard()->setText(markedText(), QClipboard::Selection);
        update();
    }
    void wheelEvent(QWheelEvent *e) override
    {
        if (!term)
            return;
        wheel += e->angleDelta().y();
        const int lines = wheel / 40;       // three lines a notch
        wheel -= lines * 40;
        if (!lines)
            return;
        if (view.alternate && connected()) {
            // a full-screen program has no scrollback: the wheel is its arrow keys
            for (int i = 0; i < qAbs(lines); i++)
                nvm_term_key(term, lines > 0 ? NVM_KEY_UP : NVM_KEY_DOWN, 0, 0);
        } else {
            scrollBy(lines);
        }
    }
    void contextMenuEvent(QContextMenuEvent *e) override
    {
        QMenu menu(this);
        auto *c = menu.addAction(tr("Copy"), this, [this] { copy(); });
        c->setShortcut(QKeySequence(tr("Ctrl+Shift+C")));
        c->setEnabled(hasSel);
        auto *v = menu.addAction(tr("Paste"), this, [this] { paste(QClipboard::Clipboard); });
        v->setShortcut(QKeySequence(tr("Ctrl+Shift+V")));
        v->setEnabled(connected());
        menu.addAction(tr("Mark everything"), this, [this] {
            selA = {0, 0};
            selB = {qint64(view.scrollback) + view.rows - 1, view.cols - 1};
            hasSel = true;
            update();
        });
        menu.addSeparator();
        menu.addAction(tr("Go to the end"), this, [this] { scrollBy(-int(view.offset)); })->setEnabled(view.offset > 0);
        auto *size = menu.addAction(tr("Tell the far end this size (types: stty rows %1 cols %2)").arg(view.rows).arg(view.cols), this, [this] { tellSize(); });
        size->setToolTip(tr("A serial line does not carry the window's size. At a shell prompt this command sets it."));
        size->setEnabled(connected());
        auto *lf = menu.addAction(tr("A line feed alone starts a new line"));
        lf->setCheckable(true);
        lf->setChecked(term && nvm_term_bare_lf(term));
        connect(lf, &QAction::triggered, this, [this](bool on) {
            if (term)
                nvm_term_set_bare_lf(term, on);
        });
        menu.exec(e->globalPos());
    }
    void focusInEvent(QFocusEvent *) override { update(); }
    void focusOutEvent(QFocusEvent *) override { update(); }

private:
    static constexpr int pad = 3;
    QString id, which, holder, why;
    nvm_term *term = nullptr;
    nvm_term_view view{};
    QVector<nvm_cell> cells;
    QScrollBar *bar;
    QTimer *fitSoon;
    QFont font;
    double cw = 8, ch = 16, ascent = 12;
    quint64 generation = 0;
    int state = 0, wheel = 0;
    bool running = false, settingBar = false, hasSel = false, marking = false;
    Place selA, selB;
};

// The board's console or our shell on its spare UART: the terminal, and above it whether it is
// attached, with Attach / Detach. The emulator serves one client a port, so the page takes it only
// when asked (or when shown, if Preferences say so) and lets go when asked, when the window
// closes, or when the printer stops; until then it shows the port's log as the board writes it.
class SerialPage : public QWidget
{
public:
    SerialPage(const QString &id, const QString &which, QWidget *parent = nullptr) : QWidget(parent)
    {
        auto *l = new QVBoxLayout(this);
        l->setContentsMargins(0, 0, 0, 0);
        l->setSpacing(0);
        auto *row = new QHBoxLayout;
        row->setContentsMargins(6, 4, 6, 4);
        button = new QPushButton(tr("Attach"));
        label = new QLabel;
        label->setWordWrap(true);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        row->addWidget(button);
        row->addWidget(label, 1);
        l->addLayout(row);
        terminal = new TerminalView(id, which);
        terminal->whyNot = [] { return QString(); };    // (the line above says it)
        terminal->stateChanged = [this] { look(); };
        l->addWidget(terminal, 1);
        port = which == "shell" ? tr("the shell port") : tr("the console");
        connect(button, &QPushButton::clicked, this, [this] {
            const int s = terminal->portState();
            s == 1 || s == 3 ? detach() : attach();
        });
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { look(); });
        t->start(500);
        look();
    }

    TerminalView *terminal;
    void attach()
    {
        terminal->attach();
        terminal->setFocus();
        look();
    }
    void detach()
    {
        terminal->detach();
        look();
    }

private:
    void look()
    {
        const int s = terminal->portState();
        const bool running = terminal->isRunning();
        const QString why = terminal->whyOff();
        button->setText(s == 1 || s == 3 ? tr("Detach") : tr("Attach"));
        button->setEnabled(s == 1 || s == 3 || running);
        button->setToolTip(s == 1 || s == 3 ? tr("Let go of %1: scribbler console and scripts can have it then").arg(port)
                                            : tr("Take %1 to type on it. Only one program can have it at a time. (Preferences can make this tab attach by itself when opened.)").arg(port));
        const QString text = s == 1 ? tr("Attached: what you type goes to the board. Nothing else (scribbler console, a script) can use %1 until you detach.").arg(port)
                             : s == 3 ? tr("Attaching…")
                             : s == 2 ? tr("Not attached: %1 is in use by %2. This is its log as it comes; Attach tries again.").arg(port, terminal->holderName())
                             : !running ? tr("The printer is off: the end of its last log.")
                             : !why.isEmpty() ? tr("Not attached: %1. This is the log as it comes.").arg(why)
                                              : tr("Not attached: this is the log as the board writes it, and %1 stays free for scribbler console and scripts. Attach to type.").arg(port);
        if (text != label->text())
            label->setText(text);
    }

    QPushButton *button;
    QLabel *label;
    QString port;
};

// A shell through the printer's adb service, in the same terminal: connected when asked and
// only then. The connection is the window's one to that service (nvm_adb_...), which its file
// transfers use too.
class AdbPage : public QWidget
{
public:
    // `extra`: one more shell beside the first page's (a tab of its own, closed by the user): the
    // connection is not this page's to end.
    explicit AdbPage(const QString &id, bool extra = false, QWidget *parent = nullptr) : QWidget(parent), id(id), extra(extra)
    {
        auto *l = new QVBoxLayout(this);
        l->setContentsMargins(0, 0, 0, 0);
        l->setSpacing(0);
        auto *row = new QHBoxLayout;
        row->setContentsMargins(6, 4, 6, 4);
        button = new QPushButton;
        label = new QLabel;
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        again = new QPushButton(tr("New shell"));
        again->setVisible(false);
        row->addWidget(button);
        row->addWidget(again);
        row->addWidget(label, 1);
        // one shell a tab: another shell at the same time is another tab, on the same connection
        auto *more = new QPushButton(tr("New shell tab"));
        more->setToolTip(tr("One more shell on the printer, in a tab of its own (the same connection)"));
        row->addWidget(more);
        connect(more, &QPushButton::clicked, this, [this] {
            if (openTab)
                openTab();
        });
        l->addLayout(row);
        terminal = new TerminalView(id, QStringLiteral("adb"));
        terminal->whyNot = [this] {
            return state == 1 ? tr("Connecting…")
                   : state == 2 && terminal->shellEnded() ? tr("The shell ended. \"New shell\" above opens another; the connection is still there.")
                   : state == 2 ? tr("Opening a shell…")
                                : tr("Not connected to the printer's adb service. \"Connect\" above opens a shell here.");
        };
        connect(again, &QPushButton::clicked, this, [this] { newShell(); });
        l->addWidget(terminal, 1);
        connect(button, &QPushButton::clicked, this, [this] { state == 2 ? disconnect() : connectNow(); });
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { look(); });
        t->start(400);
        look();
    }
    // the window is closing: what it opened goes with it
    ~AdbPage() override
    {
        if (!extra)
            nvm_adb_disconnect(id.toUtf8().constData());
    }

    TerminalView *terminal;
    std::function<void()> openTab;      // "New shell tab": the window adds the tab
    void connectNow()
    {
        if (state != 0 || asking)
            return;
        asking = true;
        look();
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_adb_connect_json(i.constData())); }, [this](const QJsonObject &) {
            asking = false;
            look();
            if (state == 2)
                terminal->setFocus();
        });
    }
    void disconnect()
    {
        nvm_adb_disconnect(id.toUtf8().constData());
        look();
    }
    // after the shell was left with "exit": another, on the connection that is still there
    void newShell()
    {
        terminal->shellAgain();
        terminal->setFocus();
        look();
    }

private:
    void look()
    {
        const QJsonObject s = take(nvm_adb_state_json(id.toUtf8().constData()));
        state = asking ? 1 : s["state"].toInt();
        const QString why = s["why"].toString();
        button->setText(state == 2 ? tr("Disconnect") : tr("Connect"));
        button->setEnabled(state != 1);
        const bool ended = state == 2 && terminal->shellEnded();
        again->setVisible(ended);
        label->setText(ended ? tr("Connected; the shell ended")
                       : state == 2 ? tr("Connected: a shell on the printer through its adb service")
                       : state == 1 ? tr("Connecting…")
                       : why.isEmpty() ? tr("Not connected") : tr("Not connected: %1").arg(why));
        if (state * 2 + ended != shown) {
            shown = state * 2 + ended;
            terminal->update();
        }
    }

    QString id;
    QPushButton *button, *again;
    QLabel *label;
    int state = 0, shown = -1;
    bool asking = false, extra = false;
};
