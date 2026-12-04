// scribbler: emulated Creality printers. A manager window with the printers, and for each
// running printer a window of its own with its screen and what one can do to the machine.
// Everything that knows about printers is in the Rust library (host/core) behind host/ffi.
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "widgets.h"
#include "view3d.h"
#include "camera.h"
#include "terminal.h"
#include "files.h"
#include "klipperlog.h"
#include "tweaks.h"
#include "u1hands.h"
#include "usb.h"
#include "attach.h"
#include "sound.h"

static QString human(double bytes)
{
    return bytes >= 1e9 ? QStringLiteral("%1 GB").arg(bytes / 1e9, 0, 'f', 1) : QStringLiteral("%1 MB").arg(bytes / 1e6, 0, 'f', 0);
}

static QString when(double unixSeconds)
{
    return unixSeconds > 0 ? QLocale().toString(QDateTime::fromSecsSinceEpoch(qint64(unixSeconds)), QLocale::ShortFormat) : QString();
}

static void complain(QWidget *parent, const QJsonObject &r)
{
    if (!r["ok"].toBool())
        QMessageBox::warning(parent, QObject::tr("scribbler"), r["error"].toString(QObject::tr("That did not work.")));
}

static QString networkName(const QString &key)
{
    if (key == "ethernet")
        return QObject::tr("Ethernet");
    if (key == "wifi")
        return QObject::tr("Wi-Fi");
    if (key == "both")
        return QObject::tr("Ethernet and Wi-Fi");
    return QObject::tr("None");
}

// "1:PB7" with the chips' names -> "nozzle PB7"; the mainboard's own pins without a name
static QString pinName(const QJsonValue &v, const QJsonArray &chips)
{
    QString s = v.toString();
    if (s.isEmpty())
        return {};
    int chip = s.section(':', 0, 0).toInt();
    QString pin = s.section(':', 1);
    return chip == 0 ? pin : QStringLiteral("%1 %2").arg(chips.at(chip).toObject()["name"].toString(), pin);
}

// ---------------------------------------------------------------------------------------------
// A running printer's window

class PrinterWindow : public QMainWindow
{
public:
    PrinterWindow(const QString &id, std::function<void()> changed) : id(id), changed(std::move(changed))
    {
        setAttribute(Qt::WA_DeleteOnClose, false);
        screen = new ScreenView(id);
        screen->setZoom(zoom);
        auto *holder = new QWidget;
        auto *hl = new QGridLayout(holder);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->addWidget(screen);
        screenGrid = hl;        // (a knob comes under the screen where the printer has one: showKnob)
        // the middle of the window: the screen, and a terminal on each of the board's serial ports
        screenPage = holder;
        pages = new QTabWidget;
        pages->setDocumentMode(true);
        pages->addTab(holder, tr("Screen"));
        addTerminals();
        setCentralWidget(pages);
        screen->onResize = [this] { fitToScreen(); };

        // -- actions
        auto *machine = menuBar()->addMenu(tr("&Machine"));
        pauseAct = machine->addAction(themed("media-playback-pause", QStyle::SP_MediaPause), tr("&Pause"));
        pauseAct->setCheckable(true);
        pauseAct->setShortcut(QKeySequence(tr("Ctrl+P")));
        connect(pauseAct, &QAction::triggered, this, [this](bool on) {
            QByteArray i = this->id.toUtf8();
            async(this, [i, on] { return take(nvm_pause_json(i.constData(), on)); }, [this](const QJsonObject &r) { complain(this, r); poll(); });
        });
        auto *restart = machine->addAction(themed("view-refresh", QStyle::SP_BrowserReload), tr("&Restart"));
        connect(restart, &QAction::triggered, this, [this] {
            if (QMessageBox::question(this, windowTitle(), tr("Switch the printer off and on again? A print in progress is lost."), QMessageBox::Ok | QMessageBox::Cancel) != QMessageBox::Ok)
                return;
            QByteArray i = this->id.toUtf8();
            statusBar()->showMessage(tr("Restarting…"));
            async(this, [i] { take(nvm_stop_json(i.constData())); return take(nvm_start_json(i.constData())); },
                  [this](const QJsonObject &r) { statusBar()->clearMessage(); complain(this, r); poll(); });
        });
        auto *off = machine->addAction(themed("system-shutdown", QStyle::SP_MediaStop), tr("Power &off"));
        connect(off, &QAction::triggered, this, [this] { powerOff(true); });
        machine->addSeparator();
        auto *shot = machine->addAction(themed("camera-photo", QStyle::SP_DialogSaveButton), tr("Save a &screenshot…"));
        shot->setShortcut(QKeySequence(tr("Ctrl+S")));
        connect(shot, &QAction::triggered, this, [this] {
            QImage img = screen->image();
            if (img.isNull())
                return;
            QString dir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
            QString name = QStringLiteral("%1/%2 %3.png").arg(dir, title, QDateTime::currentDateTime().toString("yyyy-MM-dd HH.mm.ss"));
            QString f = QFileDialog::getSaveFileName(this, tr("Save a screenshot"), name, tr("PNG pictures (*.png)"));
            if (!f.isEmpty() && !img.save(f))
                QMessageBox::warning(this, windowTitle(), tr("Could not write %1").arg(f));
        });
        auto *copy = machine->addAction(themed("edit-copy", QStyle::SP_FileIcon), tr("&Copy the screen"));
        copy->setShortcut(QKeySequence::Copy);
        connect(copy, &QAction::triggered, this, [this] {
            if (!screen->image().isNull())
                QApplication::clipboard()->setImage(screen->image());
        });
        machine->addSeparator();
        connect(machine->addAction(tr("Close the &window")), &QAction::triggered, this, &QWidget::close);

        auto *view = menuBar()->addMenu(tr("&View"));
        auto *zooms = new QActionGroup(this);
        for (double z : {1.0, 1.5, 2.0, 3.0}) {
            auto *a = view->addAction(tr("Screen at %1 %").arg(int(z * 100)));
            a->setCheckable(true);
            a->setChecked(z == zoom);
            zooms->addAction(a);
            connect(a, &QAction::triggered, this, [this, z] { zoom = z; screen->setZoom(z); fitToScreen(); });
        }
        auto *fit = view->addAction(tr("Screen fills the window"));
        fit->setCheckable(true);
        fit->setChecked(zoom <= 0);
        zooms->addAction(fit);
        connect(fit, &QAction::triggered, this, [this] { zoom = 0; screen->setZoom(0); });
        view->addSeparator();
        auto *onTop = view->addAction(tr("Keep above other windows"));
        onTop->setCheckable(true);
        connect(onTop, &QAction::triggered, this, [this](bool on) {
            setWindowFlag(Qt::WindowStaysOnTopHint, on);
            show();
        });
        view->addSeparator();

        hands = menuBar()->addMenu(tr("At the &printer"));
        buildJobMenu();
        network = menuBar()->addMenu(tr("&Network"));

        auto *bar = addToolBar(tr("Machine"));
        bar->setObjectName("machine");
        bar->setMovable(false);
        bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        bar->addAction(pauseAct);
        bar->addAction(restart);
        bar->addAction(off);
        bar->addSeparator();
        bar->addAction(shot);

        // -- at the printer
        auto *handsDock = new QDockWidget(tr("At the printer"), this);
        handsDock->setObjectName("hands");
        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        handsPanel = new QWidget;
        handsLayout = new QVBoxLayout(handsPanel);
        scroll->setWidget(handsPanel);
        handsDock->setWidget(scroll);
        addDockWidget(Qt::RightDockWidgetArea, handsDock);
        view->addAction(handsDock->toggleViewAction());

        // -- the machine
        auto *machineDock = new QDockWidget(tr("Machine"), this);
        machineDock->setObjectName("machineview");
        auto *mw = new QWidget;
        auto *ml = new QVBoxLayout(mw);
        // the machine in 3D, or the bed from above (which needs no graphics card to speak of)
        auto *pictures = new QStackedWidget;
        solid = new Machine3D(id);
        plan = new MachineView(id);
        pictures->addWidget(solid);
        pictures->addWidget(plan);
        pictures->setMinimumSize(320, 300);
        ml->addWidget(pictures, 1);
        auto *vrow = new QHBoxLayout;
        auto *views = new QComboBox;
        views->addItems(Machine3D::viewNames());
        views->addItem(tr("Flat, from above"));
        vrow->addWidget(views);
        auto *frame = new QCheckBox(tr("Machine"));
        frame->setToolTip(tr("Show the machine around the part"));
        frame->setChecked(true);
        vrow->addWidget(frame);
        auto *byHeight = new QCheckBox(tr("Colour by height"));
        vrow->addWidget(byHeight);
        auto *seeThrough = new QCheckBox(tr("See through"));
        seeThrough->setToolTip(tr("The frame, panels, screen, spools and other parts that could hide the print as faint shadows"));
        // (SCRIBBLER_SEE_THROUGH=0|1: for the self-test's pictures, without touching the setting)
        seeThrough->setChecked(envSet("SEE_THROUGH") ? envInt("SEE_THROUGH") != 0
                                                                                : QSettings().value("printer-window/see-through", false).toBool());
        solid->setSeeThrough(seeThrough->isChecked());
        vrow->addWidget(seeThrough);
        vrow->addStretch(1);
        ml->addLayout(vrow);
        const int flat = views->count() - 1;
        views->setCurrentIndex(QSettings().value("printer-window/view", 0).toInt());
        auto pick = [this, pictures, frame, byHeight, seeThrough, flat](int i) {
            pictures->setCurrentIndex(i == flat ? 1 : 0);
            frame->setEnabled(i != flat);
            byHeight->setEnabled(i != flat);
            seeThrough->setEnabled(i != flat);
            if (i != flat)
                solid->setView(i);
            QSettings().setValue("printer-window/view", i);
        };
        connect(views, &QComboBox::activated, this, pick);
        pick(views->currentIndex());
        connect(frame, &QCheckBox::toggled, this, [this](bool on) { solid->setShowMachine(on); });
        connect(byHeight, &QCheckBox::toggled, this, [this](bool on) { solid->setColourByHeight(on); });
        connect(seeThrough, &QCheckBox::toggled, this, [this](bool on) {
            solid->setSeeThrough(on);
            if (!envSet("SEE_THROUGH"))
                QSettings().setValue("printer-window/see-through", on);
        });
        graph = new TempGraph;
        ml->addWidget(graph);
        auto *form = new QFormLayout;
        form->setVerticalSpacing(2);
        nozzle = new QLabel;
        bed = new QLabel;
        head = new QLabel;
        fed = new QLabel;
        probe = new QLabel;
        form->addRow(tr("Nozzle"), nozzle);
        form->addRow(tr("Bed"), bed);
        form->addRow(tr("Head"), head);
        form->addRow(tr("Filament laid"), fed);
        form->addRow(tr("Probe"), probe);
        probeRow = form;
        ml->addLayout(form);
        // a line to give Klipper a command on, as on a console; Up brings back the ones sent
        gcodeLine = new QLineEdit;
        gcodeLine->setPlaceholderText(tr("G-code: G28, T1, M104 S200 …"));
        gcodeLine->setToolTip(tr("A command for the printer's Klipper, sent over the printer's network when Enter is pressed"));
        gcodeLine->installEventFilter(this);
        gcodeAnswer = new QLabel;
        gcodeAnswer->setWordWrap(true);
        gcodeAnswer->setTextInteractionFlags(Qt::TextSelectableByMouse);
        form->addRow(tr("Command"), gcodeLine);
        form->addRow(QString(), gcodeAnswer);
        connect(gcodeLine, &QLineEdit::returnPressed, this, [this] {
            const QString c = gcodeLine->text().trimmed();
            if (c.isEmpty() || !gcodeLine->isEnabled())
                return;
            gcodeSent.removeAll(c);
            gcodeSent.append(c);
            gcodeAt = gcodeSent.size();
            gcodeLine->clear();
            gcodeLine->setEnabled(false);
            gcodeAnswer->setText(tr("%1 …").arg(c));
            QByteArray i = this->id.toUtf8(), g = c.toUtf8();
            async(this, [i, g] { return take(nvm_gcode_json(i.constData(), g.constData())); }, [this, c](const QJsonObject &r) {
                gcodeLine->setEnabled(true);
                gcodeLine->setFocus();
                gcodeAnswer->setText(r["ok"].toBool() ? tr("%1: done").arg(c) : tr("%1: %2").arg(c, r["error"].toString()));
                if (klipperLog)
                    klipperLog->sent(c, r);
            });
        });
        ledBox = new QWidget;
        ledLayout = new QVBoxLayout(ledBox);
        ledLayout->setContentsMargins(0, 0, 0, 0);
        ml->addWidget(ledBox);
        auto *clear = new QPushButton(tr("Clear the bed"));
        clear->setToolTip(tr("Takes the printed part off the picture"));
        connect(clear, &QPushButton::clicked, this, [this] {
            plan->clearPlastic();
            solid->clearPlastic();
        });
        ml->addWidget(clear, 0, Qt::AlignLeft);
        machineDock->setWidget(mw);
        addDockWidget(Qt::RightDockWidgetArea, machineDock);
        tabifyDockWidget(machineDock, handsDock);
        machineDock->raise();
        if (envSet("SELFTEST_HANDS"))       // the other panel in front, for its picture
            QTimer::singleShot(1200, handsDock, [handsDock] { handsDock->raise(); });
        view->addAction(machineDock->toggleViewAction());

        timeLabel = new QLabel;
        tempLabel = new QLabel;
        jobLabel = new QLabel;
        jobLabel->setOpenExternalLinks(true);      // (a printer with a web page of its own: a link to it)
        jobLabel->setTextFormat(Qt::RichText);
        statusBar()->addWidget(jobLabel);
        statusBar()->addPermanentWidget(tempLabel);
        statusBar()->addPermanentWidget(timeLabel);
        // the printer's speaker: its buzzer on this computer's sound card (sound.h)
        soundButton = new SoundButton(id, [this](const QJsonObject &settings) {
            QByteArray i = this->id.toUtf8(), v = QJsonDocument(settings).toJson(QJsonDocument::Compact);
            async(this, [i, v] { return take(nvm_set_settings_json(i.constData(), v.constData())); }, [](const QJsonObject &) {});
        });
        statusBar()->addPermanentWidget(soundButton);

        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { poll(); });
        t->start(500);
        poll();
        auto *jt = new QTimer(this);
        connect(jt, &QTimer::timeout, this, [this] {
            if (running && hasNetwork && !jobService.isEmpty() && !jobBusy && isVisible())
                lan("status", QString(), false);
        });
        jt->start(3000);
        QSettings s;
        restoreState(s.value("printer-window/state").toByteArray());
    }

    void fitToScreen()
    {
        if (isMaximized() || isFullScreen() || pages->currentWidget() != screenPage)
            return;
        if (knobPanel) {
            // a small screen with its knob under it: the window keeps its width, and is made as
            // high as the picture needs at the whole scale its width allows (up to four times),
            // with the knob under it - and the touch screen above it, as wide as the window is
            const QSize dots = screen->knobDots();
            const int k = qBound(1, (screenPage->width() - 8) / dots.width(), 4);
            const int gap = qMax(0, screenGrid->verticalSpacing());
            const int want = dots.height() * k + 8 + knobPanel->sizeHint().height() + gap
                             + (touchView ? touchView->heightForWidth(screenPage->width()) + gap : 0);
            resize(width(), height() + want - screenPage->height());
            return;
        }
        if (zoom <= 0)
            return;
        // the window as much larger or smaller as the screen is than the room it has now
        resize(size() + screen->sizeHint() - screenPage->size());
    }

    // A printer whose own small screen has a knob (the description has such a display: the SV08's
    // LCD): the knob under the picture, to turn and press.
    void showKnob(const QJsonObject &s)
    {
        if (!s["knob"].toBool())
            return;
        if (!knobPanel) {
            // the picture and the knob under it, together in the middle of the room; with the
            // SV08's HDMI touch screen as well (status "touch_screen": its endpoint), that above
            // them, as wide as the room and as high as its picture then is - one column, so the
            // window is no wider than with the LCD alone
            knobPanel = new KnobPanel(screen);
            screen->setKnob(true);
            screenGrid->removeWidget(screen);
            int row = 0;
            screenGrid->addItem(new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding), row++, 0);
            if (s["touch_screen"].isString()) {
                touchView = new ScreenView(id, nullptr, s["touch_screen"].toString());
                touchView->setFallbackSize(QSize(800, 480));
                touchView->setFitWidth(true);
                touchView->setToolTip(tr("The HDMI touch screen (KlipperScreen); the mouse is the finger"));
                touchView->onResize = [this] { fitToScreen(); };
                screenGrid->addWidget(touchView, row++, 0);
                pages->setTabToolTip(0, tr("The printer's HDMI touch screen, and its own small screen with the knob"));
            }
            screenGrid->addWidget(screen, row++, 0);
            screenGrid->addWidget(knobPanel, row++, 0);
            screenGrid->addItem(new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding), row, 0);
            screenGrid->setRowStretch(0, 1);
            screenGrid->setRowStretch(row, 1);
            QTimer::singleShot(0, this, [this] { fitToScreen(); });
        }
        knobPanel->setRunning(running && !s["paused"].toBool());
        const QJsonObject beeper = s["printer"].toObject()["beeper"].toObject();
        knobPanel->setBeeper(running && beeper["on"].toBool(), running ? beeper["beeps"].toInt() : 0);
    }

    // a finger on the screen for a moment, at x, y from 0 to 1 across it (the selftest)
    void tap(double x, double y)
    {
        QPointF at(screen->width() * x, screen->height() * y);
        QMouseEvent down(QEvent::MouseButtonPress, at, screen->mapToGlobal(at), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(screen, &down);
        QTimer::singleShot(150, screen, [this, at] {
            QMouseEvent up(QEvent::MouseButtonRelease, at, screen->mapToGlobal(at), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(screen, &up);
        });
    }

    QString id;

protected:
    // Up and Down in the command line go through the commands sent before
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (o == gcodeLine && e->type() == QEvent::KeyPress && !gcodeSent.isEmpty()) {
            const int key = static_cast<QKeyEvent *>(e)->key();
            if (key == Qt::Key_Up || key == Qt::Key_Down) {
                gcodeAt = qBound(0, gcodeAt + (key == Qt::Key_Up ? -1 : 1), int(gcodeSent.size()));
                gcodeLine->setText(gcodeAt < gcodeSent.size() ? gcodeSent[gcodeAt] : QString());
                return true;
            }
        }
        return QMainWindow::eventFilter(o, e);
    }

    void closeEvent(QCloseEvent *e) override
    {
        QSettings().setValue("printer-window/state", saveState());
        if (!running || quiet) {
            releasePorts();
            e->accept();
            return;
        }
        QMessageBox box(QMessageBox::Question, windowTitle(), tr("Close this window? The printer is still running."), QMessageBox::NoButton, this);
        box.setInformativeText(tr("It can go on running without its window; open the window again from the launcher's list."));
        auto *keep = box.addButton(tr("Close, keep it running"), QMessageBox::AcceptRole);
        auto *off = box.addButton(tr("Power off and close"), QMessageBox::DestructiveRole);
        box.addButton(QMessageBox::Cancel);
        box.setDefaultButton(keep);
        box.exec();
        if (box.clickedButton() == off)
            powerOff(false);
        else if (box.clickedButton() != keep)
            return e->ignore();
        releasePorts();
        e->accept();
    }
    // The window goes (it is hidden, kept for its next opening): the console and the shell are let
    // go of, so that scribbler console and scripts can have them. Nothing takes them again until asked.
    void releasePorts()
    {
        for (auto *p : std::as_const(serialPages))
            p->detach();
    }

public:
    bool quiet = false;      // close without asking (the selftest)
    void lookFrom(int view) { solid->setView(view); }       // for a picture; the chooser and what it remembers stay
    QImage viewPicture() { return solid->grabFramebuffer(); }  // the 3D view alone, for a picture
    void lookAt(const QVector3D &p, float d, float az, float el) { solid->setCamera(p, d, az, el); }
    void viewSize(int w, int h) { solid->setMinimumSize(w, h); }    // (for a larger picture of it)

    // The pages in the middle: "screen", and the board's serial ports the library names
    // ("console"; "shell" on a printer made with it). Each printer's window comes back on the
    // page it was left on.
    void addTerminals()
    {
        const QJsonArray have = take(nvm_terminals_json(id.toUtf8().constData()))["terminals"].toArray();
        for (const auto &v : have) {
            const QString port = v.toObject()["id"].toString();
            if (port == "adb") {
                // a shell through the printer's adb service: connected when asked, not by itself
                adbPage = new AdbPage(id);
                adbPage->openTab = [this] { addShellTab(); };
                terminals << adbPage->terminal;
                pages->addTab(adbPage, tr("adb"));
                continue;
            }
            auto *t = new SerialPage(id, port);
            serialPages << t;
            terminals << t->terminal;
            pages->addTab(t, port == "console" ? tr("Console") : port == "shell" ? tr("Shell") : v.toObject()["name"].toString());
        }
        if (adbPage) {
            // the printer's files beside this computer's, over the same connection as the adb page's shell
            filesPage = new FilesPage(id);
            pages->addTab(filesPage, tr("Files"));
            pages->setTabToolTip(pages->count() - 1, tr("Copy files between this computer and the printer through its adb service: connected when asked"));
        }
        // Klipper's console: what it says and is told, through Moonraker
        klipperLog = new KlipperLog(id);
        pages->addTab(klipperLog, tr("Klipper"));
        pages->setTabToolTip(pages->count() - 1, tr("Klipper's messages and the commands it was given, as a web interface's console shows them (through Moonraker, while the printer runs on a network)"));
        // the tweaks engine: saved per-printer settings we apply (fast heating, SimpleAF's heat soak, ...)
        tweaksPage = new TweaksPage(id);
        pages->addTab(tweaksPage, tr("Tweaks"));
        pages->setTabToolTip(pages->count() - 1, tr("Settings that speed the printer up or change how it is emulated, saved with the printer: each with its state, read from the printer"));
        // USB sticks in the printer's socket: an image file, a folder of this computer, a blank one
        usbPage = new UsbPage(id);
        attachSection = new AttachSection(id);     // adapters and units, under the sticks
        usbPage->addSection(attachSection);
        pages->addTab(usbPage, tr("USB"));
        pages->setTabToolTip(pages->count() - 1, tr("Plug a USB stick into the printer - an image file, a folder of this computer, a new blank stick - while it runs or for its next start"));
        pages->setTabToolTip(0, tr("The printer's touch screen"));
        for (int i = 0; i < terminals.size(); i++)
            pages->setTabToolTip(i + 1, terminals[i]->port() == "adb" ? tr("A shell through the printer's adb service (the printer was made with it): connected when asked")
                                        : terminals[i]->port() == "console" ? tr("The board's serial console: what Linux says as it starts, and its login prompt. Attached only when asked; until then its log.")
                                                                           : tr("A root shell of our own on the board's spare serial port (the printer was made with it). Attached only when asked; until then its log."));
        showPage(QSettings().value("printer-window/page/" + id).toString());
        connect(pages, &QTabWidget::currentChanged, this, [this](int i) {
            QSettings().setValue("printer-window/page/" + id, i >= 1 && i <= terminals.size() ? terminals[i - 1]->port()
                                 : filesPage && pages->widget(i) == filesPage ? QStringLiteral("files")
                                 : pages->widget(i) == klipperLog ? QStringLiteral("klipper")
                                 : pages->widget(i) == tweaksPage ? QStringLiteral("tweaks") : QStringLiteral("screen"));
            if (i >= 1 && i <= terminals.size())
                terminals[i - 1]->setFocus();
        });
    }
    // One more shell through the adb service, in a tab of its own ("adb 2", "adb 3", ...) that can be
    // closed: its own stream on the connection the adb page keeps. A terminal has one shell.
    void addShellTab()
    {
        auto *p = new AdbPage(id, true);
        p->openTab = [this] { addShellTab(); };
        const int i = pages->addTab(p, tr("adb %1").arg(++shellTabs + 1));
        pages->setTabToolTip(i, tr("One more shell through the printer's adb service"));
        auto *x = new QToolButton;
        x->setAutoRaise(true);
        x->setIcon(style()->standardIcon(QStyle::SP_TitleBarCloseButton));
        x->setIconSize(QSize(12, 12));
        x->setToolTip(tr("Close this shell"));
        pages->tabBar()->setTabButton(i, QTabBar::RightSide, x);
        connect(x, &QToolButton::clicked, this, [this, p] {
            pages->removeTab(pages->indexOf(p));
            p->deleteLater();
        });
        pages->setCurrentIndex(i);
        p->terminal->setFocus();
    }
    void showPage(const QString &page)
    {
        for (int i = 0; i < terminals.size(); i++)
            if (terminals[i]->port() == page) {
                pages->setCurrentIndex(i + 1);
                terminals[i]->setFocus();
                return;
            }
        if (page == "screen")
            pages->setCurrentIndex(0);
        if (page == "files" && filesPage)
            pages->setCurrentWidget(filesPage);
        if (page == "klipper" && klipperLog)
            pages->setCurrentWidget(klipperLog);
        if (page == "tweaks" && tweaksPage) {
            pages->setCurrentWidget(tweaksPage);
            tweaksPage->fetchSoon();
        }
        if (page == "usb" && usbPage) {
            pages->setCurrentWidget(usbPage);
            usbPage->fetchSoon();
        }
    }
    // For the selftest: "sound" click|volume N|say (the speaker button); on the terminal in front: "type" TEXT (with \r for Enter, \e Escape, \cX Ctrl+X),
    // "size" (tell the far end the window's size), "scroll" LINES, "page" NAME, "grab" FILE.png; "attach" /
    // "detach" (the Console's or Shell's buttons), "closewindow" / "showwindow" (the window closed and opened again).
    void play(const QString &what, QString arg)
    {
        auto *t = pages->currentIndex() >= 1 ? terminals.value(pages->currentIndex() - 1) : nullptr;
        if (auto *shell = dynamic_cast<AdbPage *>(pages->currentWidget()))     // (also a shell tab added later)
            t = shell->terminal;
        if (what == "page") {
            showPage(arg);
        } else if (what == "sound") {
            // the speaker button: "sound click", "sound volume N", "sound say" (what it is at, on the standard output)
            soundButton->play(arg);
        } else if (tweaksPage && tweaksPage->play(what, arg)) {
            // (the Tweaks page's own words: tweak ID VALUE, prepare ID, restart, advanced on|off)
        } else if (attachSection && attachSection->play(what, arg)) {
        } else if (usbPage && usbPage->play(what, arg)) {
            // (the USB page's own words: usbplug PATH, usbro on|off, usbnew SIZE, usbunplug SLOT)
        } else if (filesPage && filesPage->play(what, arg)) {
            // (the Files page's own words: remote, local, select, upload, download, drop, fill, press, ...)
        } else if ((what == "attach" || what == "detach") && pages->currentIndex() >= 1) {
            // the serial page in front: Attach / Detach
            if (auto *sp = dynamic_cast<SerialPage *>(pages->currentWidget()))
                what == "attach" ? sp->attach() : sp->detach();
        } else if (what == "closewindow") {
            close();
        } else if (what == "showwindow") {
            show();
        } else if (adbPage && what == "connect") {
            adbPage->connectNow();
        } else if (adbPage && what == "disconnect") {
            adbPage->disconnect();
        } else if (adbPage && what == "newtab") {
            addShellTab();
        } else if (adbPage && what == "newshell") {
            adbPage->newShell();
        } else if (what == "knob" && knobPanel) {
            // the knob, by the window's own ways in: "right" / "left" / "press" (its three buttons), "click"
            // (a click on the dial), "wheel N" (the wheel over the dial, N notches up), "drag DEGREES" (the dial
            // dragged round), "key Right|Left|Up|Down|Enter" (the keyboard with the screen in focus),
            // "lcdwheel N" and "lcdclick" (the wheel and a click on the LCD's picture)
            const QString how = arg.section(' ', 0, 0), n = arg.section(' ', 1, 1);
            auto *dial = knobPanel->dial;
            const QPointF mid(dial->width() / 2.0, dial->height() / 2.0);
            auto mouse = [](QWidget *w, QEvent::Type t, QPointF at, Qt::MouseButtons held) {
                QMouseEvent e(t, at, w->mapToGlobal(at), Qt::LeftButton, held, Qt::NoModifier);
                QApplication::sendEvent(w, &e);
            };
            auto wheel = [](QWidget *w, int notches) {
                QPointF at(w->width() / 2.0, w->height() / 2.0);
                QWheelEvent e(at, w->mapToGlobal(at), QPoint(), QPoint(0, notches * 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(w, &e);
            };
            if (how == "right")
                knobPanel->right->click();
            else if (how == "left")
                knobPanel->left->click();
            else if (how == "press" || how == "click") {        // a click in the knob's middle
                mouse(dial, QEvent::MouseButtonPress, mid, Qt::LeftButton);
                mouse(dial, QEvent::MouseButtonRelease, mid, Qt::NoButton);
            } else if (how == "wheel")
                wheel(dial, n.toInt());
            else if (how == "lcdwheel")
                wheel(screen, n.toInt());
            else if (how == "lcdclick")
                tap(0.5, 0.5);
            else if (how == "drag") {
                const double r = dial->width() * 0.3;
                auto at = [&](double deg) { return mid + QPointF(qSin(qDegreesToRadians(deg)), -qCos(qDegreesToRadians(deg))) * r; };
                mouse(dial, QEvent::MouseButtonPress, at(0), Qt::LeftButton);
                for (int k = 1; k <= 8; k++)
                    mouse(dial, QEvent::MouseMove, at(n.toDouble() * k / 8), Qt::LeftButton);
                mouse(dial, QEvent::MouseButtonRelease, at(n.toDouble()), Qt::NoButton);
            } else if (how == "key") {
                const int key = n == "Right" ? Qt::Key_Right : n == "Left" ? Qt::Key_Left : n == "Up" ? Qt::Key_Up : n == "Down" ? Qt::Key_Down : Qt::Key_Return;
                // (to whoever has the keyboard, as a key pressed would go: the screen after a click on it
                // or with the mouse over it)
                // (this window's own focus: it holds also while another program's window is the active one)
                QPointer<QWidget> to = focusWidget();
                if (to) {
                    QKeyEvent down(QEvent::KeyPress, key, Qt::NoModifier);
                    QApplication::sendEvent(to, &down);
                    QTimer::singleShot(150, this, [to, key] {
                        QKeyEvent up(QEvent::KeyRelease, key, Qt::NoModifier);
                        if (to)
                            QApplication::sendEvent(to, &up);
                    });
                }
            } else if (how == "hover") {        // "hover lcd|dial|out": the mouse comes over one of them, or leaves both
                const QPointF at(4, 4);
                QEnterEvent in(at, at, at);
                QEvent out(QEvent::Leave);
                if (n == "lcd")
                    QApplication::sendEvent(screen, &in);
                else if (n == "dial")
                    QApplication::sendEvent(knobPanel, &in);
                else {
                    QApplication::sendEvent(screen, &out);
                    QApplication::sendEvent(knobPanel, &out);
                }
            } else if (how == "shot") {         // "shot FILE": the small screen's own picture
                screen->image().save(n);
            } else if (how == "who") {          // who has the keyboard now, on stderr
                QWidget *f = focusWidget();
                fprintf(stderr, "keys go to: %s%s\n", f ? f->metaObject()->className() : "nobody", f == screen ? " (the screen)" : "");
            }
        } else if (what == "touch") {
            // the touch screen, by the window's own mouse events (the SV08's HDMI screen: above the LCD
            // with screen=both, else the printer's screen): "tap X Y", "drag X1 Y1 X2 Y2 [MS]" (X, Y from 0
            // to 1 across its picture), "shot FILE" (its own picture)
            ScreenView *v = touchView ? touchView : screen;
            const QStringList n = arg.split(' ', Qt::SkipEmptyParts);
            QPointer<ScreenView> to = v;
            auto mouse = [to](QEvent::Type t, QPointF at, Qt::MouseButtons held) {
                if (!to)
                    return;
                QMouseEvent e(t, at, to->mapToGlobal(at), t == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, held, Qt::NoModifier);
                QApplication::sendEvent(to, &e);
            };
            if (n.value(0) == "tap" && n.size() >= 3) {
                const QPointF at = v->pictureAt(n[1].toDouble(), n[2].toDouble());
                mouse(QEvent::MouseButtonPress, at, Qt::LeftButton);
                QTimer::singleShot(150, v, [mouse, at] { mouse(QEvent::MouseButtonRelease, at, Qt::NoButton); });
            } else if (n.value(0) == "drag" && n.size() >= 5) {
                const QPointF a = v->pictureAt(n[1].toDouble(), n[2].toDouble()), b = v->pictureAt(n[3].toDouble(), n[4].toDouble());
                const int ms = n.value(5, "600").toInt(), steps = 12;
                mouse(QEvent::MouseButtonPress, a, Qt::LeftButton);
                for (int k = 1; k <= steps; k++)
                    QTimer::singleShot(ms * k / steps, v, [mouse, a, b, k] { mouse(QEvent::MouseMove, a + (b - a) * k / steps, Qt::LeftButton); });
                QTimer::singleShot(ms + 100, v, [mouse, b] { mouse(QEvent::MouseButtonRelease, b, Qt::NoButton); });
            } else if (n.value(0) == "shot" && n.size() >= 2) {
                v->image().save(n[1]);
            }
        } else if (what == "grab") {
            grab().save(arg);
        } else if (t && what == "type") {
            arg.replace("\\r", "\r").replace("\\e", QString(QChar(0x1b)));
            for (int at = arg.indexOf("\\c"); at >= 0 && at + 2 < arg.size(); at = arg.indexOf("\\c", at + 1))
                arg.replace(at, 3, QChar(arg[at + 2].unicode() & 0x1f));
            t->type(arg);
        } else if (t && what == "size") {
            t->tellSize();
        } else if (t && what == "scroll") {
            t->scrollBy(arg.toInt());
        }
    }

    void powerOff(bool ask)
    {
        if (ask && QMessageBox::question(this, windowTitle(), tr("Pull the plug? A print in progress is lost, as on a real printer."), QMessageBox::Ok | QMessageBox::Cancel) != QMessageBox::Ok)
            return;
        QByteArray i = id.toUtf8();
        auto done = changed;
        // not tied to this window: it may be closing
        async(qApp, [i] { return take(nvm_stop_json(i.constData())); }, [done](const QJsonObject &) { if (done) done(); });
    }

private:
    void poll()
    {
        if (busy)
            return;
        busy = true;
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_status_json(i.constData())); }, [this](const QJsonObject &s) {
            busy = false;
            if (s["ok"].toBool())
                display(s);
        });
    }

    // The job: asked of the printer over its network, as Creality Print would.
    void buildJobMenu()
    {
        job = menuBar()->addMenu(tr("&Job"));
        connect(job->addAction(themed("document-open", QStyle::SP_DialogOpenButton), tr("&Print a G-code file…")), &QAction::triggered, this, [this] {
            QSettings s;
            QString f = QFileDialog::getOpenFileName(this, tr("Print a G-code file"), s.value("gcode-dir").toString(), tr("G-code (*.gcode *.g);;All files (*)"));
            if (f.isEmpty())
                return;
            s.setValue("gcode-dir", QFileInfo(f).absolutePath());
            statusBar()->showMessage(tr("Sending %1 to the printer…").arg(QFileInfo(f).fileName()));
            lan("send", f, true);
        });
        job->addSeparator();
        connect(job->addAction(tr("P&ause the print")), &QAction::triggered, this, [this] { lan("pause", QString(), true); });
        connect(job->addAction(tr("&Resume the print")), &QAction::triggered, this, [this] { lan("resume", QString(), true); });
        connect(job->addAction(tr("&Stop the print")), &QAction::triggered, this, [this] {
            if (QMessageBox::question(this, windowTitle(), tr("Stop the print? It cannot be taken up again."), QMessageBox::Ok | QMessageBox::Cancel) == QMessageBox::Ok)
                lan("stop", QString(), true);
        });
        job->addSeparator();
        connect(job->addAction(tr("Heat the &nozzle…")), &QAction::triggered, this, [this] {
            bool ok = false;
            int v = QInputDialog::getInt(this, windowTitle(), tr("Nozzle temperature in °C (0: off)"), 200, 0, 300, 5, &ok);
            if (ok)
                lan("nozzle", QString::number(v), true);
        });
        connect(job->addAction(tr("Heat the &bed…")), &QAction::triggered, this, [this] {
            bool ok = false;
            int v = QInputDialog::getInt(this, windowTitle(), tr("Bed temperature in °C (0: off)"), 60, 0, 120, 5, &ok);
            if (ok)
                lan("bed", QString::number(v), true);
        });
        connect(job->addAction(tr("Run a &G-code command…")), &QAction::triggered, this, [this] {
            bool ok = false;
            QString c = QInputDialog::getText(this, windowTitle(), tr("G-code command, as typed into a console (G28, M106 S255, BED_MESH_CALIBRATE …)"), QLineEdit::Normal, lastGcode, &ok).trimmed();
            if (ok && !c.isEmpty()) {
                lastGcode = c;
                lan("gcode", c, true);
            }
        });
        job->addSeparator();
        jobNote = job->addAction(QString());
        jobNote->setEnabled(false);
    }

    // the job line while no job service answers on the printer's network
    QString waitingWords() const
    {
        return netPort ? tr("Waiting for Moonraker (port %1) or Creality's service (port %2) to answer").arg(netPort + 3).arg(netPort + 1)
                       : tr("Waiting for the printer's network");
    }

    void lan(const QString &action, const QString &arg, bool loud)
    {
        jobBusy = true;
        QByteArray i = id.toUtf8(), a = action.toUtf8(), g = arg.toUtf8();
        async(this, [i, a, g] { return take(nvm_lan_json(i.constData(), a.constData(), g.constData())); }, [this, loud](const QJsonObject &r) {
            jobBusy = false;
            if (u1Hands)        // (what the firmware waits for a hand to do, where it says so)
                u1Hands->asked(r["asks"].toObject());
            if (loud)
                statusBar()->clearMessage();
            if (!r["ok"].toBool()) {
                if (loud)
                    complain(this, r);
                else
                    jobLabel->setText(waitingWords());
                return;
            }
            const QJsonObject j = r["job"].toObject();
            QString st = j["state"].toString();
            static const QHash<QString, QString> names = {{"idle", tr("No job")}, {"printing", tr("Printing")}, {"finished", tr("Finished")},
                                                          {"failed", tr("Failed")}, {"stopped", tr("Stopped")}, {"paused", tr("Paused")}};
            QString text = names.value(st, tr("Job unknown"));
            if (st != "idle" && !j["file"].toString().isEmpty()) {
                text += tr(" %1, %2 %").arg(j["file"].toString()).arg(j["progress"].toDouble(), 0, 'f', 0);
                if (j["layers"].toDouble() > 0)
                    text += tr(", layer %1 of %2").arg(j["layer"].toDouble(), 0, 'f', 0).arg(j["layers"].toDouble(), 0, 'f', 0);
                if (st == "printing" && j["seconds_left"].toDouble() > 0)
                    text += tr(", %1 min left").arg(j["seconds_left"].toDouble() / 60, 0, 'f', 0);
            }
            if (!j["message"].toString().isEmpty() && st == "failed")
                text += tr("  (%1)").arg(j["message"].toString());
            else if (j["error"].toInt())
                text += tr("  (error %1)").arg(j["error"].toInt());
            // which service it came through, quietly after it
            const QString via = r["via"].toString() == "moonraker" ? tr("via Moonraker") : r["via"].toString() == "creality" ? tr("via Creality's service") : QString();
            jobLabel->setText(via.isEmpty() ? text.toHtmlEscaped()
                                            : QStringLiteral("%1&nbsp;&nbsp;<span style=\"color:%2\">%3</span>")
                                                  .arg(text.toHtmlEscaped(), palette().color(QPalette::PlaceholderText).name(), via.toHtmlEscaped()));
            if (loud && r.contains("answers")) {
                QStringList lines;
                for (const auto &v : r["answers"].toArray())
                    lines << (v.isString() ? v.toString() : QString::fromUtf8(QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact)));
                statusBar()->showMessage(lines.isEmpty() ? tr("Sent.") : lines.join("  "), 8000);
            }
        });
    }

    // one thing that can be done by hand, in the menu and in the panel
    QAction *hand(const QString &label, const QString &wordsOn, const QString &wordsOff)
    {
        auto *a = hands->addAction(label);
        a->setCheckable(true);
        auto *box = new QCheckBox(label);
        handsLayout->addWidget(box);
        connect(box, &QCheckBox::clicked, a, &QAction::trigger);
        connect(a, &QAction::toggled, box, &QCheckBox::setChecked);
        connect(a, &QAction::triggered, this, [this, wordsOn, wordsOff](bool on) { control(on ? wordsOn : wordsOff); });
        return a;
    }

    void control(const QString &words)
    {
        if (words.startsWith("cfs") && words.size() > 5 && words[5] == '=') {
            // which slots were run empty rather than taken out: the box itself only knows "no spool"
            const int slot = (words[3].digitValue() - 1) * 4 + (words[4].toLatin1() - 'a');
            if (words.endsWith("=empty"))
                emptied.insert(slot);
            else if (words.endsWith("=in") || words.endsWith("=out"))
                emptied.remove(slot);
        }
        QByteArray i = id.toUtf8(), w = words.toUtf8();
        async(this, [i, w] { return take(nvm_control_json(i.constData(), w.constData())); }, [this](const QJsonObject &r) {
            if (!r["ok"].toBool())
                statusBar()->showMessage(r["error"].toString(), 5000);
            poll();
        });
    }

    void heading(const QString &text)
    {
        hands->addSection(text);
        auto *l = new QLabel(text);
        QFont f = l->font();
        f.setBold(true);
        l->setFont(f);
        l->setContentsMargins(0, handsLayout->count() ? 8 : 0, 0, 0);
        handsLayout->addWidget(l);
    }

    QSlider *bedSlider(QGridLayout *g, int row, const QString &label, const QString &word)
    {
        auto *s = new QSlider(Qt::Horizontal);
        s->setRange(-20, 20);
        s->setPageStep(2);
        auto *value = new QLabel(tr("0 mm"));
        value->setMinimumWidth(value->fontMetrics().horizontalAdvance("-0.00 mm"));
        g->addWidget(new QLabel(label), row, 0);
        g->addWidget(s, row, 1);
        g->addWidget(value, row, 2);
        connect(s, &QSlider::valueChanged, this, [this, value, word](int v) {
            value->setText(tr("%1 mm").arg(v / 20.0, 0, 'f', 2));
            if (!settingBed)
                control(QStringLiteral("%1=%2").arg(word).arg(v / 20.0));
        });
        return s;
    }

    // builds the panel for this printer's parts (once, when the machine is first seen)
    void buildHands(const QJsonObject &p)
    {
        const QJsonArray filament = p["filament"].toArray(), fans = p["fans"].toArray();
        if (p["docks"].isObject()) {    // tool heads that each have a dock (the Snapmaker U1): u1hands.h
            heading(tr("Tool heads and build plate"));
            u1Hands = new U1Hands(int(p["docks"].toObject()["at"].toArray().size()), [this](const QString &words) { control(words); }, hands);
            handsLayout->addWidget(u1Hands);
        }
        for (qsizetype i = 0; i < filament.size(); i++) {
            if (i == 0)
                heading(tr("Filament"));
            QString n = filament.size() > 1 ? tr("Filament at switch %1 taken out").arg(i + 1) : tr("Filament taken out");
            filamentActs << hand(n, QStringLiteral("filament%1=out").arg(i), QStringLiteral("filament%1=in").arg(i));
        }
        buildBoxes();
        buildUnit();
        for (qsizetype i = 0; i < fans.size(); i++) {
            if (i == 0)
                heading(tr("Fans"));
            QString n = i == 0 ? tr("Heat break fan held still") : i == 1 ? tr("Mainboard fan held still") : tr("Fan %1 held still").arg(i + 1);
            fanActs << hand(n, QStringLiteral("fan%1=blocked").arg(i), QStringLiteral("fan%1=ok").arg(i));
        }
        heading(tr("Thermistors"));
        sensorActs << hand(tr("Nozzle thermistor unplugged"), "hotend_sensor=open", "hotend_sensor=ok");
        sensorActs << hand(tr("Bed thermistor unplugged"), "bed_sensor=open", "bed_sensor=ok");
        heading(tr("Heaters"));
        heaterActs << hand(tr("Nozzle heater broken"), "hotend_heater=dead", "hotend_heater=ok");
        heaterActs << hand(tr("Bed heater broken"), "bed_heater=dead", "bed_heater=ok");

        heading(tr("Bed"));
        auto *g = new QGridLayout;
        tiltX = bedSlider(g, 0, tr("Higher at the right"), "bed_tilt_x");
        tiltY = bedSlider(g, 1, tr("Higher at the back"), "bed_tilt_y");
        bow = bedSlider(g, 2, tr("Higher in the middle"), "bed_bow");
        handsLayout->addLayout(g);
        auto *flat = new QPushButton(tr("Flat again"));
        handsLayout->addWidget(flat, 0, Qt::AlignLeft);
        auto flatten = [this] { control("bed_tilt_x=0 bed_tilt_y=0 bed_bow=0"); };
        connect(flat, &QPushButton::clicked, this, flatten);
        connect(hands->addAction(tr("Bed flat again")), &QAction::triggered, this, flatten);
        auto *note = new QLabel(tr("What one could do to a real printer. The firmware finds out the way it would: by its sensors."));
        note->setWordWrap(true);
        note->setEnabled(false);
        note->setContentsMargins(0, 10, 0, 0);
        handsLayout->addWidget(note);
        handsLayout->addStretch(1);
        built = true;
    }

    // The filament boxes (CFS) of a printer fitted with them: for each slot, what one can do to its spool.
    void buildBoxes()
    {
        const QJsonArray list = boxes["boxes"].toArray();
        for (qsizetype b = 0; b < list.size(); b++) {
            heading(list.size() > 1 ? tr("Filament box %1").arg(b + 1) : tr("Filament box"));
            auto *g = new QGridLayout;
            const QString columns[] = {tr("Slot"), tr("Taken out"), tr("Run empty"), tr("Stuck")};
            for (int c = 0; c < 4; c++)
                g->addWidget(new QLabel(columns[c]), 0, c);
            auto check = [this](const QString &on, const QString &off) {
                auto *box = new QCheckBox;
                connect(box, &QCheckBox::clicked, this, [this, on, off](bool yes) { control(yes ? on : off); });
                boxChecks << box;
                return box;
            };
            for (int k = 0; k < 4; k++) {
                const QString slot = QStringLiteral("cfs%1%2").arg(b + 1).arg(QChar('a' + k));
                g->addWidget(new QLabel(QString(QChar('A' + k))), k + 1, 0);
                g->addWidget(check(slot + "=out", slot + "=in"), k + 1, 1);
                g->addWidget(check(slot + "=empty", slot + "=in"), k + 1, 2);
                g->addWidget(check(slot + "=jam", slot + "=ok"), k + 1, 3);
            }
            g->setColumnStretch(4, 1);
            handsLayout->addLayout(g);
            auto *cable = check(QStringLiteral("cfs%1=off").arg(b + 1), QStringLiteral("cfs%1=on").arg(b + 1));
            cable->setText(tr("Its cable pulled"));
            handsLayout->addWidget(cable);
        }
    }

    // ... and what the boxes say of themselves, into those boxes
    void syncBoxes()
    {
        const QJsonArray list = boxes["boxes"].toArray();
        for (qsizetype b = 0; b < list.size() && (b + 1) * 13 <= boxChecks.size(); b++) {
            const QJsonObject box = list[b].toObject();
            const QJsonArray spools = box["slots"].toArray();
            for (int k = 0; k < 4 && k < spools.size(); k++) {
                const QJsonObject slot = spools[k].toObject();
                const bool spool = slot["spool"].toBool(), empty = !spool && slot["left"].toInt() == 0 && emptied.contains(b * 4 + k);
                boxChecks[b * 13 + k * 3]->setChecked(!spool && !empty);
                boxChecks[b * 13 + k * 3 + 1]->setChecked(empty);
                boxChecks[b * 13 + k * 3 + 2]->setChecked(slot["jam"].toBool());
            }
            boxChecks[b * 13 + 12]->setChecked(!box["connected"].toBool());
        }
    }

    // The filament feed unit (CFS nano) of a printer that has one: for each inlet, what one can do to its filament.
    void buildUnit()
    {
        if (unit.isEmpty())
            return;
        heading(tr("Filament feed unit"));
        auto *g = new QGridLayout;
        const QString columns[] = {tr("Inlet"), tr("Pulled out"), tr("Run empty"), tr("Stuck"), tr("Tag not read")};
        const bool reader = !tags.isEmpty();    // the board that reads the spools' tags
        for (int c = 0; c < (reader ? 5 : 4); c++)
            g->addWidget(new QLabel(columns[c]), 0, c);
        auto check = [this](const QString &on, const QString &off) {
            auto *box = new QCheckBox;
            connect(box, &QCheckBox::clicked, this, [this, on, off](bool yes) {
                if (on.startsWith("nano_") && (on.endsWith("=empty") || on.endsWith("=out"))) {
                    const int inlet = on[5].toLatin1() - 'a';
                    if (yes && on.endsWith("=empty"))
                        unitEmptied.insert(inlet);
                    else
                        unitEmptied.remove(inlet);
                }
                control(yes ? on : off);
            });
            unitChecks << box;
            return box;
        };
        for (int k = 0; k < 4; k++) {
            const QString inlet = QStringLiteral("nano_%1").arg(QChar('a' + k));
            g->addWidget(new QLabel(QString(QChar('A' + k))), k + 1, 0);
            g->addWidget(check(inlet + "=out", inlet + "=in"), k + 1, 1);
            g->addWidget(check(inlet + "=empty", inlet + "=in"), k + 1, 2);
            g->addWidget(check(inlet + "=jam", inlet + "=ok"), k + 1, 3);
        }
        for (int k = 0; k < 4 && reader; k++) {
            // a spool without a tag (or turned so that it is not read) in place of the one the settings give
            const QString spool = QStringLiteral("tag_%1").arg(QChar('a' + k));
            auto *box = new QCheckBox;
            connect(box, &QCheckBox::clicked, this, [this, spool](bool yes) { control(spool + (yes ? "=off" : "=on")); });
            tagChecks << box;
            g->addWidget(box, k + 1, 4);
        }
        g->setColumnStretch(5, 1);
        handsLayout->addLayout(g);
        auto *cable = check(QStringLiteral("nano=off"), QStringLiteral("nano=on"));
        cable->setText(tr("Its cable pulled"));
        handsLayout->addWidget(cable);
    }

    void syncUnit()
    {
        const QJsonArray inlets = unit["slots"].toArray();
        if (unitChecks.size() < 13)
            return;
        for (int k = 0; k < 4 && k < inlets.size(); k++) {
            const QJsonObject inlet = inlets[k].toObject();
            const bool spool = inlet["spool"].toBool(), empty = !spool && unitEmptied.contains(k);
            unitChecks[k * 3]->setChecked(!spool && !empty);
            unitChecks[k * 3 + 1]->setChecked(empty);
            unitChecks[k * 3 + 2]->setChecked(inlet["jam"].toBool());
        }
        unitChecks[12]->setChecked(!unit["connected"].toBool());
        const QJsonArray spools = tags["tags"].toArray();
        for (int k = 0; k < tagChecks.size() && k < spools.size(); k++) {
            const QJsonObject spool = spools[k].toObject();
            tagChecks[k]->setChecked(!spool["read"].toBool());
            tagChecks[k]->setEnabled(!spool["tag"].toString().isEmpty());   // nothing to put back where the settings give no tag
        }
    }

    void display(const QJsonObject &s)
    {
        title = s["name"].toString();
        running = s["running"].toBool();
        for (auto *t : terminals)
            t->setRunning(running);
        // heard while it runs and its window is there (shown or minimized; not after "close, keep it running")
        soundButton->follow(s["settings"].toObject(), running && !isHidden());
        const QJsonObject p = s["printer"].toObject();
        const bool paused = s["paused"].toBool();
        setWindowTitle(tr("%1 (%2)%3").arg(title, s["model_name"].toString(), !running ? tr(" - off") : paused ? tr(" - paused") : QString()));
        pauseAct->setEnabled(running);
        pauseAct->setChecked(paused);
        screen->setInteractive(running && !paused);
        showKnob(s);
        screen->setNote(s["screen_note"].toString());   // (a screen not emulated yet says so)
        const QJsonArray b = s["bed"].toArray();
        if (!sized && b.size() == 3) {
            plan->setBed(b[0].toDouble(), b[1].toDouble(), b[2].toDouble());
            solid->setBed(b[0].toDouble(), b[1].toDouble(), b[2].toDouble());
            solid->setKind(s["kinematics"].toString() == "corexy");
            solid->setLook(s["model"].toString());      // its look in the 3D view (gui/looks.json)
            sized = true;
        }
        solid->setFitted(s["settings"].toObject());     // a filament box or feed unit, drawn where it goes

        // the network: where the printer's own servers are on this computer
        QString net = s["settings"].toObject()["network"].toString("none");
        int port = s["net_port"].toInt();
        netPort = port;
        webUi = s["web_ui"].toString();         // (Mainsail on the SV08, by its model)
        // what really answers on its network while it runs (the core asks every so often: services)
        const QJsonObject svc = s["services"].toObject();
        jobService = running ? svc["job"].toString() : QString();
        const QJsonArray found = running ? svc["pages"].toArray() : QJsonArray();
        const int adb = s["settings"].toObject()["adb"].toBool() ? s["adb_port"].toInt() : 0;
        QString sig = net + QString::number(port) + (running ? "1" : "0") + QString::number(adb) + jobService + svc["web"].toString()
                      + QString::number(svc["moonraker_port"].toInt()) + QString::number(svc["creality_port"].toInt())
                      + QString::fromUtf8(QJsonDocument(found).toJson(QJsonDocument::Compact));
        if (sig != networkSig) {
            networkSig = sig;
            network->clear();
            if (net == "none" || !port) {
                network->addAction(tr("This printer has no network (Settings in the launcher)"))->setEnabled(false);
            } else {
                network->addAction(tr("Connected by %1").arg(networkName(net)))->setEnabled(false);
                if ((net == "wifi" || net == "both") && webUi.isEmpty() && jobService.isEmpty())   // the emulated chip finds one network; joining it is the printer's business
                    network->addAction(tr("Join the network \"scribbler-open\" (or \"scribbler\", password scribbler) on the printer's own screen first"))->setEnabled(false);
                network->addSeparator();
                auto openAt = [this](const QString &label, int at) {
                    const QUrl url(QStringLiteral("http://127.0.0.1:%1/").arg(at));
                    connect(network->addAction(label), &QAction::triggered, this, [url] { QDesktopServices::openUrl(url); });
                };
                static const QHash<QString, QString> names = {{"mainsail", tr("Mainsail")}, {"fluidd", tr("Fluidd")}, {"creality", tr("Creality's web page")}};
                // its web pages as found: the one it is used by first (Mainsail, else Fluidd, else Creality's;
                // Fluidd before Mainsail by the launcher's Preferences)
                const int first = svc["web_port"].toInt();
                for (const auto &v : found) {
                    const QJsonObject pg = v.toObject();
                    if (pg["port"].toInt() != first)
                        continue;
                    const QString name = names.value(pg["kind"].toString());
                    openAt(name.isEmpty() ? tr("Open the printer's web page")
                           : pg["kind"] == "creality" ? tr("Open the printer's web page (Creality's)")
                                                      : tr("Open %1, the printer's web page").arg(name), first);
                }
                QSet<QString> listed = {svc["web"].toString()};     // (Fluidd on both its 80 and 4408: once)
                for (const auto &v : found) {
                    const QJsonObject pg = v.toObject();
                    if (pg["port"].toInt() == first || listed.contains(pg["kind"].toString()))
                        continue;
                    listed.insert(pg["kind"].toString());
                    const QString name = names.value(pg["kind"].toString(), tr("another web page"));
                    openAt(tr("Open %1 (also on it, its port %2)").arg(name).arg(pg["guest_port"].toInt()), pg["port"].toInt());
                }
                if (svc["moonraker_port"].toInt())
                    openAt(tr("Open Moonraker, the API that jobs go through"), svc["moonraker_port"].toInt());
                if (svc["creality_port"].toInt())
                    network->addAction(tr("Creality Print reaches it at 127.0.0.1, port %1").arg(svc["creality_port"].toInt()))->setEnabled(false);
                if (!running)
                    network->addAction(tr("Its web page and services are looked for while it runs (at 127.0.0.1, ports from %1)").arg(port))->setEnabled(false);
                else if (found.isEmpty() && jobService.isEmpty())
                    network->addAction(tr("Nothing answers on its network yet: looking for Mainsail, Fluidd, Moonraker and Creality's services"))->setEnabled(false);
            }
            if (adb) {
                // for development: the adb daemon that was put on this printer when it was made
                network->addSeparator();
                network->addAction(tr("adb connect 127.0.0.1:%1 (development)").arg(adb))->setEnabled(false);
            }
        }

        hasNetwork = net != "none" && port;
        if (klipperLog)
            klipperLog->setActive(running && hasNetwork);
        for (QAction *a : job->actions())
            if (a != jobNote)
                a->setEnabled(running && hasNetwork && !jobService.isEmpty());
        jobNote->setText(!hasNetwork ? tr("Needs a network: choose one in the launcher's Settings")
                         : jobService == "moonraker" ? tr("Sent through Moonraker, as Mainsail and Fluidd do")
                         : jobService == "creality" ? tr("Sent through Creality's service, as Creality Print does")
                         : running ? tr("Waiting for Moonraker or Creality's service on the printer's network")
                                   : tr("Sent over the printer's network while it runs"));
        if (!running || !hasNetwork)
            jobLabel->clear();
        else if (jobService.isEmpty()) {
            // nothing to ask jobs of yet: its web page where one was found (or is known by its model), else what it waits for
            const QString web = svc["web"].toString();
            const QString name = web == "mainsail" ? QStringLiteral("Mainsail") : web == "fluidd" ? QStringLiteral("Fluidd") : webUi;
            const int at = svc["web_port"].toInt() ? svc["web_port"].toInt() : port;
            QString text = waitingWords().toHtmlEscaped();
            if (!name.isEmpty()) {
                const QString url = QStringLiteral("http://127.0.0.1:%1/").arg(at);
                text += tr("&nbsp;&nbsp;-&nbsp;&nbsp;%1: <a href=\"%2\">%2</a>").arg(name.toHtmlEscaped(), url);
            }
            jobLabel->setText(text);
        }
        handsPanel->setEnabled(running && !p.isEmpty());
        hands->setEnabled(running && !p.isEmpty());
        if (!running || p.isEmpty()) {
            nozzle->setText("-");
            bed->setText("-");
            head->setText("-");
            fed->setText("-");
            tempLabel->clear();
            timeLabel->setText(running ? tr("starting") : tr("off"));
            return;
        }
        boxes = s["cfs"].toObject();
        unit = s["feed_unit"].toObject();
        tags = s["tags"].toObject();
        if (!built)
            buildHands(p);
        syncBoxes();
        syncUnit();
        if (u1Hands)
            u1Hands->sync(p);
        {
            // the checkboxes follow the actions' toggled(); block only the triggering
            auto sync = [](const QList<QAction *> &acts, const QJsonArray &v, bool invert) {
                for (qsizetype i = 0; i < acts.size() && i < v.size(); i++) {
                    bool on = v[i].isObject() ? v[i].toObject()["blocked"].toBool() : v[i].toBool() != invert;
                    if (acts[i]->isChecked() != on)
                        acts[i]->setChecked(on);      // setChecked() emits toggled, not triggered
                }
            };
            sync(filamentActs, p["filament"].toArray(), true);
            sync(fanActs, p["fans"].toArray(), false);
            sync(sensorActs, p["sensors_open"].toArray(), false);
            sync(heaterActs, p["heaters_dead"].toArray(), false);
        }
        const QJsonObject shape = p["bed_shape"].toObject();
        settingBed = true;
        const QPair<QSlider *, const char *> sliders[] = {{tiltX, "tilt_x"}, {tiltY, "tilt_y"}, {bow, "bow"}};
        for (const auto &sl : sliders)
            if (sl.first && !sl.first->isSliderDown())
                sl.first->setValue(qRound(shape[sl.second].toDouble() * 20));
        settingBed = false;

        {   // a gantry on four Z motors: its corners' heights, for the picture of the machine
            QVector<double> corners;
            for (const auto &v : p["gantry"].toArray())
                corners.append(v.toDouble());
            if (corners.size() == 4)
                solid->setGantry(corners);
        }
        {   // a nozzle changer's rack and hot ends, for the picture of the machine
            const QJsonObject ch = p["changer"].toObject();
            QVector<double> px;
            QVector<int> at;
            for (const auto &v : ch["place_x"].toArray())
                px.append(v.toDouble());
            for (const auto &v : ch["at"].toArray())
                at.append(v.toInt());
            solid->setChanger(ch["place_y"].toDouble(), px, at, ch["clamp_open"].toBool());
        }
        if (p["docks"].isObject()) {    // tool heads that each have a dock (the Snapmaker U1): where each head is
            const QJsonObject d = p["docks"].toObject();
            QVector<double> px;
            QVector<int> at;
            for (const auto &v : d["x"].toArray())
                px.append(v.toDouble());
            for (const auto &v : d["at"].toArray())
                at.append(v.toString() == "carriage" ? 1 : v.toString() == "out" ? 2 : 0);
            solid->setDocks(d["y"].toDouble(), px, at, d["tool"].toInt(-1));
            solid->setPlate(d["plate"].toBool(true));       // (taken off by hand: the bare bed)
        }
        {   // a nozzle changer's hot ends: each one's filament colour, from the spools' tags (the K3's tag board)
            QVector<qint64> rgb;
            for (const auto &v : tags["tags"].toArray()) {
                const QString t = v.toObject()["tag"].toString();
                bool ok = false;
                const qint64 c = t.size() == 40 && v.toObject()["read"].toBool(true) ? t.mid(18, 6).toLongLong(&ok, 16) : -1;
                rgb.append(ok ? c : -1);
            }
            solid->setHotendColours(rgb);
        }
        if (p["selector"].isObject())       // a filament selector on the tool head (the SPARKX i8): its disc in the 3D view
            solid->setSelector(p["selector"].toObject()["angle"].toDouble());

        const QJsonArray heating = p["heating"].toArray();
        auto temp = [&](double v, int i) { return tr("%1 °C%2").arg(v, 0, 'f', 1).arg(heating[i].toInt() ? tr("  (heating)") : QString()); };
        nozzle->setText(temp(p["hotend"].toDouble(), 0));
        bed->setText(temp(p["bed"].toDouble(), 1));
        head->setText(tr("X %1   Y %2   Z %3").arg(p["x"].toDouble(), 0, 'f', 1).arg(p["y"].toDouble(), 0, 'f', 1).arg(p["z"].toDouble(), 0, 'f', 2));
        fed->setText(tr("%1 mm").arg(plan->filamentUsed(), 0, 'f', 0));
        QString pr;
        if (p.contains("touch")) {
            const QJsonObject t = p["touch"].toObject();
            pr = (t["out"].toBool() ? tr("pin out") : tr("pin in")) + (t["pushed"].toBool() ? tr(", touching") : QString());
        } else if (p.contains("probe")) {
            pr = p["probe"].toBool() ? tr("closed") : tr("open");
        }
        probe->setText(pr.isEmpty() ? tr("in the bed or nozzle") : pr);
        if (!paused)
            graph->add(p["hotend"].toDouble(), p["bed"].toDouble());
        tempLabel->setText(tr("Nozzle %1 °C   Bed %2 °C").arg(p["hotend"].toDouble(), 0, 'f', 0).arg(p["bed"].toDouble(), 0, 'f', 0));
        double slow = p["slow"].toDouble(1);
        QString why = p["slow_for"].toString();
        timeLabel->setText(paused ? tr("paused") : slow > 1.01 ? tr("time %1x slower%2").arg(slow, 0, 'f', 1).arg(why.isEmpty() ? QString() : tr(" (%1)").arg(why)) : tr("real time"));
        timeLabel->setToolTip(slowDownTip(paused || slow <= 1.01 ? QString() : why));

        // strips of lights: red, green, blue for each
        const QJsonArray leds = p["leds"].toArray();
        while (strips.size() < leds.size()) {
            auto *st = new LedStrip;
            ledLayout->addWidget(st);
            strips << st;
        }
        const QJsonArray named = s["led_strips"].toArray();     // (the description's names and colour orders)
        for (qsizetype i = 0; i < leds.size(); i++) {
            const QJsonArray v = leds[i].toArray();
            const QJsonObject n = named.at(i).toObject();
            // as sent to the strip: in its colour order (GRB unless the configuration says otherwise)
            const QString order = n["order"].toString("GRB").toUpper().left(3);
            const int r = qMax(0, order.indexOf('R')), g = order.indexOf('G') < 0 ? 1 : order.indexOf('G'), b = order.indexOf('B') < 0 ? 2 : order.indexOf('B');
            QVector<QColor> c;
            for (qsizetype k = 0; k + 2 < v.size(); k += 3)
                c << QColor(v[k + r].toInt(), v[k + g].toInt(), v[k + b].toInt());
            strips[i]->set(c);
            if (n.contains("name"))
                strips[i]->setName(n["name"].toString());
            strips[i]->setVisible(!c.isEmpty());
        }
        // ... and the strip on the board's own LED controller (the SPARKX i7's twenty): "rrggbb" a light
        const QJsonArray own = s["leds"].toObject()["rgb"].toArray();
        if (!own.isEmpty() && !boardStrip) {
            boardStrip = new LedStrip;
            boardStrip->setToolTip(tr("The printer's light strip, as its board drives it"));
            ledLayout->addWidget(boardStrip);
        }
        if (boardStrip) {
            QVector<QColor> c;
            // a light's value is its power; on a screen it is shown as bright as it looks (a dim light is not black)
            auto look = [](int v) { return int(255 * std::pow(v / 255.0, 0.45) + 0.5); };
            for (const auto &v : own) {
                const QColor q("#" + v.toString());
                c << QColor(look(q.red()), look(q.green()), look(q.blue()));
            }
            boardStrip->set(c);
            boardStrip->setVisible(!c.isEmpty());
        }
    }

    std::function<void()> changed;
    ScreenView *screen;
    QWidget *screenPage = nullptr;      // the middle of the window: the screen's page, and the terminals'
    QTabWidget *pages = nullptr;
    KlipperLog *klipperLog = nullptr;
    TweaksPage *tweaksPage = nullptr;
    U1Hands *u1Hands = nullptr;         // a printer with docks: its heads, plate and mains by hand
    UsbPage *usbPage = nullptr;
    AttachSection *attachSection = nullptr;
    QList<TerminalView *> terminals;
    QList<SerialPage *> serialPages;    // the console's and the shell's, attached only when asked
    AdbPage *adbPage = nullptr;
    FilesPage *filesPage = nullptr;
    int shellTabs = 0;
    MachineView *plan;
    Machine3D *solid;
    TempGraph *graph;
    QMenu *hands, *network, *job;
    QAction *jobNote;
    QLabel *jobLabel;
    QString lastGcode;
    QLineEdit *gcodeLine = nullptr;
    QLabel *gcodeAnswer = nullptr;
    QStringList gcodeSent;
    int gcodeAt = 0;
    bool jobBusy = false, hasNetwork = false;
    QString webUi;                      // the printer's own web page, by name ("Mainsail"), where it has one
    QString jobService;                 // what jobs are asked of, as found on its network: "moonraker", "creality", or none yet
    int netPort = 0;                    // the printer's net_port (its 80; +1: 9999, +2: 4408, +3: 7125)
    QWidget *handsPanel, *ledBox;
    QVBoxLayout *handsLayout, *ledLayout;
    QFormLayout *probeRow;
    QAction *pauseAct;
    QList<QAction *> filamentActs, fanActs, sensorActs, heaterActs;
    QList<LedStrip *> strips;
    LedStrip *boardStrip = nullptr;
    QSlider *tiltX = nullptr, *tiltY = nullptr, *bow = nullptr;
    QLabel *nozzle, *bed, *head, *fed, *probe, *timeLabel, *tempLabel;
    SoundButton *soundButton = nullptr;

    // The reasons the chips' simulator gives for slowing time (printer_boards.c, status
    // "slow_for", joined by ", "), each explained for a tooltip on the status bar's time.
    static QString slowDownTip(const QString &why)
    {
        static const QList<QPair<QString, const char *>> explained = {
            {"keeping chips in sync", QT_TRANSLATE_NOOP("Tip", "keeping chips in sync: during homing and probing the printer's chips must answer each other within a deadline, so the emulator slows time until they do")},
            {"your computer is busy", QT_TRANSLATE_NOOP("Tip", "your computer is busy: one of the printer's chips fell behind the clock, so time is slowed for all of them until it has caught up")},
            {"printer's computer busy", QT_TRANSLATE_NOOP("Tip", "printer's computer busy: the processors of the printer's own computer are working flat out, so time is slowed to give its programs (Klipper) the time they would have on the real board")},
            {"co-processor behind", QT_TRANSLATE_NOOP("Tip", "co-processor behind: the printer's controller core inside its main chip fell behind the clock, so time is slowed until it has caught up")},
            {"measuring vibrations", QT_TRANSLATE_NOOP("Tip", "measuring vibrations: while the accelerometer measures resonances, time runs slower by the amount set for this printer (setting busy_slow)")},
            {"probing", QT_TRANSLATE_NOOP("Tip", "probing: while the nozzle comes down on a probe that another chip reads, time runs slower by the amount set for this printer (setting probe_slow)")},
        };
        QStringList lines;
        for (const QString &w : why.split(", ", Qt::SkipEmptyParts)) {
            QString line = w;
            for (const auto &e : explained)
                if (e.first == w)
                    line = QCoreApplication::translate("Tip", e.second);
            lines << line;
        }
        return lines.isEmpty() ? QString() : QObject::tr("Time in the emulator runs slower than real time because:\n") + lines.join("\n");
    }
    QString title, networkSig;
    QGridLayout *screenGrid = nullptr;
    KnobPanel *knobPanel = nullptr;
    ScreenView *touchView = nullptr;    // the SV08's HDMI touch screen above its knob LCD (screen=both)
    double zoom = 0;    // the screen fills the window unless a scale is chosen in View
    bool busy = false, built = false, running = false, sized = false, settingBed = false;
    QJsonObject boxes;                  // the printer's filament boxes, as its status has them
    QList<QCheckBox *> boxChecks;       // 13 for each box: its four slots' three, and its cable
    QSet<int> emptied;                  // slots whose spool was run empty here (and not taken out)
    QJsonObject unit;                   // the printer's filament feed unit (CFS nano), as its status has it
    QList<QCheckBox *> unitChecks;      // 13: its four inlets' three, and its cable
    QSet<int> unitEmptied;
    QJsonObject tags;                   // ... and the board that reads its spools' tags
    QList<QCheckBox *> tagChecks;       // 4: a spool's tag is not read
};

// ---------------------------------------------------------------------------------------------
// Making a printer

// The preset dials a new printer starts with: the last used, kept in the launcher's Preferences
static QString newPrinterPreset(const QString &dial)
{
    return QSettings().value("preferences/new-printer-" + dial, dial == "print" ? "accurate" : "mixed").toString();
}

// Developer access (our adb service and a root shell) for a new printer: off unless chosen, the
// last choice kept in the launcher's Preferences
static bool newPrinterDeveloper()
{
    return QSettings().value("preferences/new-printer-developer", false).toBool();
}

class NewPrinterDialog : public QDialog
{
public:
    explicit NewPrinterDialog(QWidget *parent) : QDialog(parent)
    {
        setWindowTitle(tr("New printer"));
        auto *l = new QVBoxLayout(this);
        l->setSizeConstraint(QLayout::SetMinimumSize);      // (the presets' Advanced rows make it taller)
        auto *top = new QHBoxLayout;
        models = new QListWidget;
        models->setMinimumWidth(190);
        models->setMaximumWidth(230);
        auto *left = new QVBoxLayout;
        left->addWidget(models, 1);
        // only what has been seen to work, unless asked: untested printers, and those the
        // emulator cannot run yet (shown with the reason, and not to be made)
        untested = new QCheckBox(tr("Show untested printers"));
        untested->setToolTip(tr("Also the printers that have never been run in emulation, and those that cannot be yet"));
        untested->setChecked(QSettings().value("new-printer/untested", false).toBool());
        left->addWidget(untested);
        top->addLayout(left);
        about = new QLabel;
        about->setWordWrap(true);
        about->setAlignment(Qt::AlignTop | Qt::AlignLeft);
        about->setMinimumWidth(360);
        about->setTextFormat(Qt::RichText);
        top->addWidget(about, 1);
        l->addLayout(top);
        auto *form = new QFormLayout;
        name = new QLineEdit;
        name->setMaxLength(60);
        form->addRow(tr("Name"), name);
        source = new QComboBox;
        source->addItem(tr("New, from the firmware (as it leaves the factory)"), QString());
        form->addRow(tr("Storage"), source);
        // a printer with several firmware lines: which; and the boot loader of a new image,
        // on boards that have a choice (the Ingenic ones)
        lines = new QComboBox;
        lines->setToolTip(tr("Creality keeps more than one firmware line for some printers; each is made and runs differently here"));
        form->addRow(tr("Firmware"), lines);
        loader = new QComboBox;
        loader->setToolTip(tr("What starts the firmware. Creality's own comes from a factory package of the board's family, with the partition table; nocryboot is the nocry project's open replacement, fetched from its releases"));
        form->addRow(tr("Boot loader"), loader);
        l->addLayout(form);
        // the two dials (print experience, hardware) and, with Advanced, each setting they set
        dials = new PresetDials;
        l->addWidget(dials);
        // developer access: our adb service and a root shell, put into the new printer's storage
        // (`create`'s adb=on shell=on; the daemon comes with this program). Only now, when it is made.
        developer = new QCheckBox(tr("Developer access (adb and a root shell)"));
        developer->setToolTip(tr("Puts an adb service without password (nocry-adbd) and a root shell on a spare serial port into the new printer: "
                                 "the adb and Shell pages of its window, \"scribbler adb\", and \"adb connect 127.0.0.1:PORT\" from this computer. "
                                 "Recipes and golden printers need it. It can only be chosen now, when the printer is made."));
        wantDeveloper = newPrinterDeveloper();
        l->addWidget(developer);
        developerNote = new QLabel;
        developerNote->setWordWrap(true);
        developerNote->setIndent(22);
        developerNote->hide();
        l->addWidget(developerNote);
        connect(developer, &QCheckBox::clicked, this, [this](bool on) { wantDeveloper = on; });
        log = new QPlainTextEdit;
        log->setReadOnly(true);
        log->setMaximumBlockCount(500);
        log->setFixedHeight(120);
        log->hide();
        l->addWidget(log);
        bar = new QProgressBar;
        bar->setRange(0, 0);
        bar->hide();
        l->addWidget(bar);
        buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
        make = buttons->addButton(tr("Make it"), QDialogButtonBox::AcceptRole);
        l->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(make, &QPushButton::clicked, this, [this] { go(); });
        connect(models, &QListWidget::currentRowChanged, this, [this](int row) { pick(row); });
        connect(name, &QLineEdit::textEdited, this, [this] { named = true; });
        connect(lines, &QComboBox::activated, this, [this](int i) {
            const int row = models->currentRow();
            if (row < 0 || row >= groups.size() || i < 0 || i >= groups.at(row).size())
                return;
            list.replace(row, groups.at(row).at(i));
            pick(row);
        });
        connect(source, &QComboBox::activated, this, [this] { pick(models->currentRow()); });

        const QJsonObject r = take(nvm_models_json());
        all = r["models"].toArray();
        firmwareDir = r["firmware_dir"].toString();
        for (const auto &v : r["images"].toArray())
            source->addItem(tr("A copy of %1").arg(QFileInfo(v.toString()).fileName()), v.toString());
        connect(untested, &QCheckBox::toggled, this, [this](bool on) {
            QSettings().setValue("new-printer/untested", on);
            fill();
        });
        fill();
    }

    QString made;       // the new printer's id
    // For the selftest: "model ID", "name TEXT", "make", and the dials' words (PresetDials::play)
    void play(const QString &what, const QString &arg)
    {
        if (what == "model") {
            for (int i = 0; i < groups.size(); i++)
                for (const auto &v : groups.at(i))
                    if (v.toObject()["id"].toString() == arg) {
                        list.replace(i, v);
                        models->setCurrentRow(i);
                        pick(i);
                    }
        } else if (what == "boot") {
            if (loader->findData(arg) >= 0)
                loader->setCurrentIndex(loader->findData(arg));
        } else if (what == "name") {
            name->setText(arg);
            named = true;
        } else if (what == "developer") {
            wantDeveloper = arg == "on";
            pick(models->currentRow());
        } else if (what == "make") {
            go();
        } else {
            dials->play(what, arg);
        }
    }

private:
    // the models to choose from: those seen to work, or all of them
    void fill()
    {
        const QString was = models->currentRow() >= 0 && models->currentRow() < list.size() ? list.at(models->currentRow()).toObject()["id"].toString() : QString();
        QSignalBlocker b(models);
        models->clear();
        list = QJsonArray();
        groups.clear();
        int at = 0;
        const auto shown = [this](const QJsonObject &m) { return m["state"].toString() == "works" || untested->isChecked(); };
        for (const auto &v : all) {
            const QJsonObject head = v.toObject();
            if (head.contains("line_of"))
                continue;       // (a firmware line of another printer: in that one's row)
            // the printer's firmware lines that are shown, its own first; the one seen to work is offered
            QJsonArray members;
            for (const auto &o : all) {
                const QJsonObject m = o.toObject();
                if ((m["id"] == head["id"] || m["line_of"] == head["id"]) && shown(m))
                    members.append(m);
            }
            if (members.isEmpty())
                continue;
            QJsonObject m = members.at(0).toObject();
            for (const auto &o : members)
                if (o.toObject()["id"].toString() == was)
                    m = o.toObject();
            bool works = false;
            for (const auto &o : members)
                works = works || o.toObject()["state"].toString() == "works";
            if (m["state"].toString() != "works" && works && m["id"].toString() != was)
                for (const auto &o : members)
                    if (o.toObject()["state"].toString() == "works") {
                        m = o.toObject();
                        break;
                    }
            auto *it = new QListWidgetItem(head["name"].toString());
            if (!head["can_make"].toBool(true)) {
                it->setText(tr("%1 (not yet)").arg(head["name"].toString()));
                it->setForeground(palette().brush(QPalette::Disabled, QPalette::Text));
            } else if (!works) {
                it->setText(tr("%1 (untested)").arg(head["name"].toString()));
            }
            if (m["id"].toString() == was)
                at = list.size();
            models->addItem(it);
            list.append(m);
            groups.append(members);
        }
        b.unblock();
        models->setCurrentRow(at);
        pick(at);
    }

    void pick(int row)
    {
        if (row < 0 || row >= list.size()) {
            about->clear();
            make->setEnabled(false);
            lines->clear();
            loader->clear();
            return;
        }
        const QJsonObject m = list.at(row).toObject();
        const bool fresh = source->currentData().toString().isEmpty();     // (not a copy of an image)
        // its firmware lines (one: nothing to choose)
        lines->clear();
        for (const auto &v : groups.at(row)) {
            const QJsonObject o = v.toObject();
            const QString what = o["line"].toString().isEmpty() ? tr("Creality's") : o["line"].toString();
            lines->addItem(o["state"].toString() == "works" ? what : tr("%1 - untested").arg(what), o["id"].toString());
        }
        lines->setCurrentIndex(qMax(0, lines->findData(m["id"].toString())));
        lines->setEnabled(lines->count() > 1 && fresh);
        // its boot loaders, the usual one first (none: the firmware brings its own)
        const QString hadLoader = loader->currentData().toString();
        loader->clear();
        for (const auto &v : m["boot_loaders"].toArray())
            loader->addItem(v.toString() == "factory" ? tr("Creality's (from a factory package of the board's family)")
                            : v.toString() == "nocryboot" ? tr("nocryboot (open, from the nocry project)") : v.toString(), v.toString());
        if (loader->count() == 0)
            loader->addItem(tr("Comes with the firmware"), QString());
        else if (!fresh)
            loader->setItemText(0, tr("As in the image"));
        loader->setCurrentIndex(fresh ? qMax(0, loader->findData(hadLoader)) : 0);
        loader->setEnabled(loader->count() > 1 && fresh);
        const QJsonArray b = m["bed"].toArray();
        const bool can = m["can_make"].toBool(true);
        QString text = tr("<h3>%1 %2</h3><p>%3</p>").arg(m["maker"].toString(), m["name"].toString(), m["about"].toString().toHtmlEscaped());
        if (b.size() == 3)
            text += tr("<p>Bed %1 x %2 mm, %3 mm high.</p>").arg(b[0].toInt()).arg(b[1].toInt()).arg(b[2].toInt());
        if (!can) {
            text += tr("<p><b>Cannot be emulated yet.</b> %1</p>").arg(m["why"].toString().toHtmlEscaped());
        } else {
            if (!m["proven"].toString().isEmpty())
                text += tr("<p><b>Tried so far:</b> %1</p>").arg(m["proven"].toString().toHtmlEscaped());
            text += "<p>" + (m["firmware_at_hand"].toBool() ? tr("Its firmware is at hand.")
                             : m["can_fetch"].toBool() ? tr("Its firmware will be fetched from Creality (about 150 MB).")
                             : tr("<b>Its firmware is missing.</b> Put the file into %1").arg(firmwareDir.toHtmlEscaped())) + "</p>";
        }
        about->setText(text);
        if (!named)
            name->setText(tr("My %1").arg(m["name"].toString()));
        make->setEnabled(can && (m["firmware_at_hand"].toBool() || m["can_fetch"].toBool()));
        name->setEnabled(can);
        source->setEnabled(can);
        lines->setEnabled(lines->isEnabled() && can);
        loader->setEnabled(loader->isEnabled() && can);
        if (m["id"].toString() != dialsModel) {
            dialsModel = m["id"].toString();
            dials->setModel(dialsModel, newPrinterPreset("print"), newPrinterPreset("hardware"));
        }
        dials->setEnabled(can);
        // developer access: what this model can have of it (greyed with the reason where it
        // cannot), and what it changes about this printer besides
        const QJsonObject dev = m["developer"].toObject();
        const bool devCan = can && dev["can"].toBool() && (fresh || dev["copy"].toBool());
        developer->setEnabled(devCan);
        developer->setChecked(devCan && wantDeveloper);
        // (adb's shell is a root shell on every board; one without the daemon gets the serial shell alone)
        developer->setText(devCan && !dev["adb"].toBool() ? tr("Developer access (a root shell)") : tr("Developer access (adb and a root shell)"));
        const QString devNote = !can ? QString()
                                : !dev["can"].toBool() ? dev["why"].toString()
                                : !devCan ? tr("Goes into a new printer's storage only, not into a copy of an existing image.")
                                : dev["note"].toString();
        developerNote->setText(devNote);
        developerNote->setEnabled(devCan);
        developerNote->setVisible(!devNote.isEmpty());
    }

    static void line(const char *text, void *user)
    {
        auto *self = static_cast<NewPrinterDialog *>(user);
        QString t = QString::fromUtf8(text);
        QMetaObject::invokeMethod(self->log, [self, t] { self->log->appendPlainText(t); }, Qt::QueuedConnection);
    }

    void go()
    {
        if (models->currentRow() < 0 || models->currentRow() >= list.size())
            return;
        if (name->text().trimmed().isEmpty())
            return name->setFocus();
        untested->setEnabled(false);
        QByteArray n = name->text().toUtf8(), m = list.at(models->currentRow()).toObject()["id"].toString().toUtf8(), s = source->currentData().toString().toUtf8();
        // what is chosen now: the boot loader, where there is a choice
        QJsonObject chosen;
        if (loader->isEnabled() && !loader->currentData().toString().isEmpty())
            chosen["boot"] = loader->currentData().toString();
        // developer access: the adb daemon that comes with this program, and the shell, as the board has them
        if (developer->isEnabled()) {
            const QJsonObject dev = list.at(models->currentRow()).toObject()["developer"].toObject();
            if (developer->isChecked() && dev["adb"].toBool())
                chosen["adb"] = "on";
            if (developer->isChecked() && dev["shell"].toBool())
                chosen["shell"] = "on";
            QSettings().setValue("preferences/new-printer-developer", developer->isChecked());     // (the next new printer's)
        }
        developer->setEnabled(false);
        const QByteArray o = QJsonDocument(chosen).toJson(QJsonDocument::Compact);
        make->setEnabled(false);
        models->setEnabled(false);
        name->setEnabled(false);
        source->setEnabled(false);
        lines->setEnabled(false);
        loader->setEnabled(false);
        dials->setEnabled(false);
        const QByteArray choice = QJsonDocument(dials->choice()).toJson(QJsonDocument::Compact);
        // the dials used: the next new printer's (Preferences)
        if (dials->printPreset() != "custom")
            QSettings().setValue("preferences/new-printer-print", dials->printPreset());
        if (dials->hardwarePreset() != "custom")
            QSettings().setValue("preferences/new-printer-hardware", dials->hardwarePreset());
        buttons->button(QDialogButtonBox::Cancel)->setEnabled(false);
        log->show();
        bar->show();
        working = true;
        async(this, [this, n, m, s, o, choice] {
                  QJsonObject r = take(nvm_create_with_json(n.constData(), m.constData(), s.constData(), o.constData(), &NewPrinterDialog::line, this));
                  if (r["ok"].toBool()) {
                      // the dials' settings onto it (a unit whose program is not at hand: a note)
                      const QJsonObject c = take(nvm_tweaks_choose_json(r["id"].toString().toUtf8().constData(), choice.constData()));
                      r["notes"] = c["ok"].toBool() ? c["notes"] : QJsonArray{c["error"]};
                  }
                  return r;
              },
              [this](const QJsonObject &r) {
                  working = false;
                  bar->hide();
                  buttons->button(QDialogButtonBox::Cancel)->setEnabled(true);
                  if (r["ok"].toBool()) {
                      made = r["id"].toString();
                      QStringList notes;
                      for (const auto &v : r["notes"].toArray())
                          notes << v.toString();
                      if (!notes.isEmpty())
                          QMessageBox::information(this, windowTitle(), tr("The printer was made; some of the presets' settings could not be set:\n%1").arg(notes.join("\n")));
                      accept();
                  } else {
                      log->appendPlainText(tr("Failed: %1").arg(r["error"].toString()));
                      untested->setEnabled(true);
                      models->setEnabled(true);
                      pick(models->currentRow());      // (the choices, as the model has them)
                      dials->setEnabled(true);
                  }
              });
    }

    void reject() override
    {
        if (!working)       // the work cannot be stopped half-way; it ends by itself
            QDialog::reject();
    }

    QListWidget *models;
    QLabel *about;
    QLineEdit *name;
    QComboBox *source, *lines, *loader;
    QPlainTextEdit *log;
    QProgressBar *bar;
    QDialogButtonBox *buttons;
    QPushButton *make;
    QCheckBox *untested, *developer;
    QLabel *developerNote;
    bool wantDeveloper = false;     // as chosen (a model that cannot have it shows it off)
    PresetDials *dials;
    QString dialsModel;
    QJsonArray all, list;       // every model; those shown: for each row, the firmware line that is chosen
    QList<QJsonArray> groups;   // for each row, the printer's firmware lines that are shown
    QString firmwareDir;
    bool named = false, working = false;
};

// Asks for a mod's parameters; the values, or an empty object when cancelled.
static bool askModValues(QWidget *parent, const QJsonObject &mod, const QJsonObject &all, QJsonObject *values)
{
    QDialog d(parent);
    d.setWindowTitle(mod["name"].toString());
    auto *l = new QVBoxLayout(&d);
    auto *text = new QLabel(mod["summary"].toString());
    text->setWordWrap(true);
    text->setMinimumWidth(420);
    l->addWidget(text);
    auto *form = new QFormLayout;
    QList<std::function<void()>> collect;
    for (const auto &v : mod["params"].toArray()) {
        const QJsonObject p = v.toObject();
        const QString key = p["key"].toString(), kind = p["kind"].toString();
        const QJsonValue had = mod["values"].toObject()[key];
        if (kind == "pin") {
            auto *c = new QComboBox;
            const QJsonArray pins = all[p["analogue"].toBool() ? "free_analogue_pins" : "free_pins"].toArray();
            if (had.isString())
                c->addItem(had.toString());
            for (const auto &pin : pins)
                if (pin.toString() != had.toString())
                    c->addItem(pin.toString());
            form->addRow(p["label"].toString(), c);
            collect << [=] { (*values)[key] = c->currentText(); };
        } else if (kind == "int") {
            auto *s = new QSpinBox;
            s->setRange(p["min"].toInt(0), p["max"].toInt(1000));
            s->setValue(had.isUndefined() ? p["default"].toInt() : had.toInt());
            form->addRow(p["label"].toString(), s);
            collect << [=] { (*values)[key] = s->value(); };
        } else {
            auto *c = new QComboBox;
            for (const auto &ch : p["choices"].toArray())
                c->addItem(ch.toString());
            c->setCurrentText(had.isString() ? had.toString() : p["default"].toString());
            form->addRow(p["label"].toString(), c);
            collect << [=] { (*values)[key] = c->currentText(); };
        }
    }
    l->addLayout(form);
    if (!mod["simulated"].toString().isEmpty()) {
        auto *sim = new QLabel(QObject::tr("On the simulated printer: %1").arg(mod["simulated"].toString()));
        sim->setWordWrap(true);
        sim->setEnabled(false);
        l->addWidget(sim);
    }
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Cancel);
    bb->addButton(mod["installed"].toBool() ? QObject::tr("Change") : QObject::tr("Fit it"), QDialogButtonBox::AcceptRole);
    QObject::connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    QObject::connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    l->addWidget(bb);
    if (d.exec() != QDialog::Accepted)
        return false;
    for (const auto &f : collect)
        f();
    return true;
}

// ---------------------------------------------------------------------------------------------
// The launcher's preferences: launcher-wide, kept in its settings (QSettings, "preferences/...")

// Which web interface is "the printer's web page" when a printer has more than one: "mainsail"
// (the default) or "fluidd" first; told to the core, which picks the page (services::web_order).
static QString webUiFirst()
{
    const QString v = QSettings().value("preferences/web-ui-first", "mainsail").toString();
    return v == "fluidd" ? v : QStringLiteral("mainsail");
}

static void applyWebUiFirst()
{
    take(nvm_set_web_ui_json(webUiFirst().toUtf8().constData()));
}

// A small dialog of sections, each a form of settings; a change takes effect at once (the open
// printer windows follow at their next look at the printer) and is kept.
class PreferencesDialog : public QDialog
{
public:
    explicit PreferencesDialog(QWidget *parent) : QDialog(parent)
    {
        setWindowTitle(tr("Preferences"));
        auto *l = new QVBoxLayout(this);

        auto *web = section(l, tr("Printers' web pages"));
        auto *first = new QComboBox;
        first->addItem(tr("Mainsail first, then Fluidd"), "mainsail");
        first->addItem(tr("Fluidd first, then Mainsail"), "fluidd");
        first->setCurrentIndex(qMax(0, first->findData(webUiFirst())));
        web->addRow(tr("Preferred web interface:"), first);
        auto *note = new QLabel(tr("When a printer has both (SimpleAF puts Fluidd and Mainsail on it), this one is the printer's web page: "
                                   "first in its window's Network menu and the link beside its job. The other stays listed."));
        note->setWordWrap(true);
        note->setEnabled(false);
        web->addRow(note);
        connect(first, &QComboBox::currentIndexChanged, this, [first] {
            QSettings().setValue("preferences/web-ui-first", first->currentData().toString());
            applyWebUiFirst();
        });

        // the presets a new printer starts with (the create dialog's dials; the last used)
        auto *fresh = section(l, tr("New printers"));
        const QJsonObject k1c = take(nvm_tweaks_model_json("k1c", "{}"));
        for (const QString dial : {QStringLiteral("print"), QStringLiteral("hardware")}) {
            auto *c = new QComboBox;
            const QJsonObject ps = k1c["presets"].toObject()[dial].toObject();
            for (const auto &k : k1c["presets"].toObject()[dial + "_order"].toArray())
                c->addItem(ps[k.toString()].toObject()["label"].toString(), k.toString());
            c->setCurrentIndex(qMax(0, c->findData(newPrinterPreset(dial))));
            c->setObjectName("preset-" + dial);
            fresh->addRow(dial == "print" ? tr("Print experience:") : tr("Hardware:"), c);
            connect(c, &QComboBox::currentIndexChanged, this, [c, dial] { QSettings().setValue("preferences/new-printer-" + dial, c->currentData().toString()); });
        }
        auto *fdev = new QCheckBox(tr("Developer access (adb and a root shell)"));
        fdev->setObjectName("new-printer-developer");
        fdev->setToolTip(tr("New printers get an adb service without password and a root shell on a spare serial port, where the model can have them"));
        fdev->setChecked(newPrinterDeveloper());
        fresh->addRow(fdev);
        connect(fdev, &QCheckBox::toggled, this, [](bool on) { QSettings().setValue("preferences/new-printer-developer", on); });
        auto *fnote = new QLabel(tr("The dials the create dialog starts with; it keeps the last ones used. Each printer's own settings stay editable in its window's Tweaks tab. %1")
                                     .arg(k1c["chips_note"].toString()));
        fnote->setWordWrap(true);
        fnote->setEnabled(false);
        fresh->addRow(fnote);

        // the serial ports in a printer's window: attached when asked, or when their tab is opened
        auto *ports = section(l, tr("Printer windows"));
        auto *autoAttach = new QCheckBox(tr("Attach the Console and Shell tabs when they are opened"));
        autoAttach->setObjectName("terminal-attach-on-open");
        autoAttach->setChecked(QSettings().value("preferences/terminal-attach-on-open", false).toBool());
        ports->addRow(autoAttach);
        auto *pnote = new QLabel(tr("A board's serial port serves one program at a time. Off, a tab shows the port's log and takes the port only "
                                    "when you press Attach, so that scribbler console and scripts can have it. Either way a port is let go of "
                                    "with Detach and when the printer's window closes."));
        pnote->setWordWrap(true);
        pnote->setEnabled(false);
        ports->addRow(pnote);
        connect(autoAttach, &QCheckBox::toggled, this, [](bool on) { QSettings().setValue("preferences/terminal-attach-on-open", on); });

        // the printers' buzzers on this computer's sound card (sound.h): the default of every printer's speaker button
        auto *sounds = section(l, tr("Printer sounds"));
        auto *soundOn = new QCheckBox(tr("Play the printers' beeps on this computer"));
        soundOn->setObjectName("printer-sounds");
        soundOn->setChecked(soundDefaultOn());
        sounds->addRow(soundOn);
        auto *soundVolume = new QSlider(Qt::Horizontal);
        soundVolume->setObjectName("printer-sounds-volume");
        soundVolume->setRange(0, 100);
        soundVolume->setValue(soundDefaultVolume());
        sounds->addRow(tr("Volume"), soundVolume);
        auto *snote = new QLabel(tr("A printer's buzzer is heard while its window is open. The speaker button at the bottom of a printer's window "
                                    "switches that printer alone, and keeps its own volume; printers without a choice of their own follow this."));
        snote->setWordWrap(true);
        snote->setEnabled(false);
        sounds->addRow(snote);
        connect(soundOn, &QCheckBox::toggled, this, [](bool on) { QSettings().setValue("preferences/printer-sounds", on); });
        connect(soundVolume, &QSlider::valueChanged, this, [](int v) { QSettings().setValue("preferences/printer-sounds-volume", v); });

        l->addStretch(1);
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Close);
        connect(bb, &QDialogButtonBox::rejected, this, &QDialog::accept);
        l->addWidget(bb);
        setMinimumWidth(480);
    }

private:
    // a titled section of the dialog, its settings in a form
    static QFormLayout *section(QVBoxLayout *l, const QString &title)
    {
        auto *box = new QGroupBox(title);
        auto *form = new QFormLayout(box);
        l->addWidget(box);
        return form;
    }
};

// ---------------------------------------------------------------------------------------------
// The manager

class Manager : public QMainWindow
{
public:
    Manager()
    {
        setWindowTitle(tr("scribbler"));
        resize(1040, 680);

        newAct = new QAction(themed("list-add", QStyle::SP_FileDialogNewFolder), tr("&New…"), this);
        newAct->setShortcut(QKeySequence::New);
        newAct->setToolTip(tr("Make a printer"));
        startAct = new QAction(themed("media-playback-start", QStyle::SP_MediaPlay), tr("&Start"), this);
        showAct = new QAction(themed("video-display", QStyle::SP_ComputerIcon), tr("S&how"), this);
        showAct->setToolTip(tr("Open the running printer's window"));
        offAct = new QAction(themed("system-shutdown", QStyle::SP_MediaStop), tr("Power &off"), this);
        removeAct = new QAction(themed("edit-delete", QStyle::SP_TrashIcon), tr("&Remove…"), this);
        connect(newAct, &QAction::triggered, this, [this] { newPrinter(); });
        connect(startAct, &QAction::triggered, this, [this] { start(); });
        connect(showAct, &QAction::triggered, this, [this] { openWindow(current); });
        connect(offAct, &QAction::triggered, this, [this] {
            if (current.isEmpty() || QMessageBox::question(this, windowTitle(), tr("Pull the plug of \"%1\"? A print in progress is lost, as on a real printer.").arg(currentName), QMessageBox::Ok | QMessageBox::Cancel) != QMessageBox::Ok)
                return;
            QByteArray i = current.toUtf8();
            async(this, [i] { return take(nvm_stop_json(i.constData())); }, [this](const QJsonObject &r) { complain(this, r); refreshList(); });
        });
        connect(removeAct, &QAction::triggered, this, [this] { removePrinter(); });

        auto *file = menuBar()->addMenu(tr("&File"));
        file->addAction(newAct);
        connect(file->addAction(tr("Open the folder with the printers")), &QAction::triggered, this, [this] { QDesktopServices::openUrl(QUrl::fromLocalFile(work + "/machines")); });
        file->addSeparator();
        auto *prefs = file->addAction(themed("preferences-system", QStyle::SP_FileDialogDetailedView), tr("&Preferences…"));
        prefs->setShortcut(QKeySequence::Preferences);
        prefs->setMenuRole(QAction::PreferencesRole);      // (macOS: in the application menu)
        connect(prefs, &QAction::triggered, this, [this] {
            PreferencesDialog d(this);
            d.exec();
        });
        file->addSeparator();
        auto *quit = file->addAction(tr("&Quit"));
        quit->setShortcut(QKeySequence::Quit);
        quit->setMenuRole(QAction::QuitRole);
        connect(quit, &QAction::triggered, this, &QWidget::close);
        auto *pm = menuBar()->addMenu(tr("&Printer"));
        pm->addActions({startAct, showAct, offAct});
        pm->addSeparator();
        pm->addAction(removeAct);
        auto *help = menuBar()->addMenu(tr("&Help"));
        auto *aboutAct = help->addAction(tr("&About scribbler"));
        aboutAct->setMenuRole(QAction::AboutRole);
        connect(aboutAct, &QAction::triggered, this, [this] {
            QMessageBox::about(this, tr("About scribbler"),
                               tr("<h3>scribbler %1</h3><p>Emulated Creality printers: the board with its screen and Klipper, the printer's microcontrollers running Creality's own firmware, and a simulated machine for them to move.</p>"
                                  "<p>The emulators are QEMU with this project's machines. Printers are kept in<br>%2</p>"
                                  "<p>Named after Tom Stanton's description of a 3D printer scribbling one layer and moving up; called nocry-vm until December 2026.</p>"
                                  "<p>GPL-2.0-or-later. Not affiliated with Creality.</p>")
                                   .arg(QApplication::applicationVersion(), work.toHtmlEscaped()));
        });
        // how exact this computer's waits are and what the emulators make of them, measured from here (timing.h)
        connect(help->addAction(tr("Measure this computer's &timing…")), &QAction::triggered, this, [this] {
            auto *d = new TimingDialog(this);
            d->setAttribute(Qt::WA_DeleteOnClose);
            d->show();
        });

        auto *bar = addToolBar(tr("Printers"));
        bar->setObjectName("main");
        bar->setMovable(false);
        bar->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
        bar->setIconSize(QSize(28, 28));
        bar->addActions({newAct, startAct, showAct, offAct});
        bar->addSeparator();
        bar->addAction(removeAct);

        auto *split = new QSplitter;
        list = new QListWidget;
        list->setIconSize(QSize(14, 14));
        list->setMinimumWidth(200);
        list->setUniformItemSizes(true);
        split->addWidget(list);
        stack = new QStackedWidget;
        auto *empty = new QLabel(tr("<h2>No printers yet</h2><p>Make one from a firmware: it starts as the printer left the factory,<br>and can then be changed the way people change real ones.</p>"));
        empty->setAlignment(Qt::AlignCenter);
        auto *emptyPage = new QWidget;
        auto *el = new QVBoxLayout(emptyPage);
        el->addStretch(2);
        el->addWidget(empty);
        auto *nb = new QPushButton(tr("New printer…"));
        connect(nb, &QPushButton::clicked, newAct, &QAction::trigger);
        el->addWidget(nb, 0, Qt::AlignHCenter);
        el->addStretch(3);
        stack->addWidget(emptyPage);
        tabs = new QTabWidget;
        tabs->setDocumentMode(true);
        stack->addWidget(tabs);
        split->addWidget(stack);
        split->setStretchFactor(1, 1);
        split->setSizes({240, 800});
        setCentralWidget(split);

        buildOverview();
        buildHardware();
        buildMods();
        buildFiles();
        buildLogs();
        buildSettings();

        connect(list, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *it) { select(it ? it->data(Qt::UserRole).toString() : QString()); });
        connect(list, &QListWidget::itemDoubleClicked, this, [this] {
            if (runningNow)
                openWindow(current);
            else
                start();
        });
        connect(tabs, &QTabWidget::currentChanged, this, [this] { loadTab(); });

        work = take(nvm_about_json())["work"].toString();
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] { refreshList(); refreshStatus(); });
        t->start(1500);
        refreshList();
        select(QString());
        restoreGeometry(QSettings().value("manager/geometry").toByteArray());
    }

    void selectId(const QString &id) { wanted = id; refreshList(); }
    void showTab(int i) { tabs->setCurrentIndex(i); }
    void startSelected() { start(); }
    void powerOffSelected() { offAct->trigger(); }      // (the tests' hook)
    PrinterWindow *windowOf(const QString &id) { return windows.value(id); }

    PrinterWindow *openWindow(const QString &id)
    {
        if (id.isEmpty())
            return nullptr;
        PrinterWindow *w = windows.value(id);
        if (!w) {
            w = new PrinterWindow(id, [this] { refreshList(); });
            windows.insert(id, w);
        }
        w->show();
        w->raise();
        w->activateWindow();
        return w;
    }

protected:
    void closeEvent(QCloseEvent *e) override
    {
        QSettings().setValue("manager/geometry", saveGeometry());
        if (runningCount > 0 && !quiet) {
            QMessageBox box(QMessageBox::Question, windowTitle(), runningCount == 1 ? tr("Close the launcher? 1 printer is still running.") : tr("Close the launcher? %1 printers are still running.").arg(runningCount), QMessageBox::NoButton, this);
            box.setInformativeText(tr("Printers can go on running without the launcher; they are in the list again the next time it is opened."));
            auto *keep = box.addButton(tr("Close, keep them running"), QMessageBox::AcceptRole);
            auto *off = box.addButton(tr("Power all off and close"), QMessageBox::DestructiveRole);
            box.addButton(QMessageBox::Cancel);
            box.setDefaultButton(keep);
            box.exec();
            if (box.clickedButton() == off) {
                for (int i = 0; i < list->count(); i++)
                    take(nvm_stop_json(list->item(i)->data(Qt::UserRole).toString().toUtf8().constData()));
            } else if (box.clickedButton() != keep) {
                return e->ignore();
            }
        }
        for (PrinterWindow *w : std::as_const(windows)) {
            w->quiet = true;
            w->close();
        }
        e->accept();
        QApplication::quit();
    }

public:
    bool quiet = false;

private:
    static QIcon dot(bool on)
    {
        QPixmap pm(28, 28);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(on ? QPen(QColor(40, 140, 80), 2) : QPen(QColor(140, 140, 145), 2));
        p.setBrush(on ? QColor(70, 190, 110) : Qt::transparent);
        p.drawEllipse(QRectF(5, 5, 18, 18));
        return QIcon(pm);
    }

    void refreshList()
    {
        if (listBusy)
            return;
        listBusy = true;
        async(this, [] { return take(nvm_machines_json()); }, [this](const QJsonObject &r) {
            listBusy = false;
            const QJsonArray ms = r["machines"].toArray();
            QString keep = wanted.isEmpty() ? current : wanted;
            wanted.clear();
            QSignalBlocker block(list);
            // the same printers in the same order: only their state may have changed
            bool same = list->count() == ms.size();
            for (int i = 0; same && i < ms.size(); i++)
                same = list->item(i)->data(Qt::UserRole).toString() == ms[i].toObject()["id"].toString();
            if (!same)
                list->clear();
            runningCount = 0;
            int row = -1;
            for (int i = 0; i < ms.size(); i++) {
                const QJsonObject m = ms[i].toObject();
                bool on = m["running"].toBool();
                runningCount += on;
                QString text = tr("%1\n%2, %3").arg(m["name"].toString(), m["model_name"].toString(), on ? tr("running") : tr("off"));
                QListWidgetItem *it = same ? list->item(i) : new QListWidgetItem(list);
                if (it->text() != text)
                    it->setText(text);
                if (it->data(Qt::UserRole + 1).toBool() != on || !same)
                    it->setIcon(dot(on));
                it->setData(Qt::UserRole, m["id"].toString());
                it->setData(Qt::UserRole + 1, on);
                if (m["id"].toString() == keep)
                    row = i;
            }
            if (row < 0 && ms.size())
                row = 0;
            list->setCurrentRow(row);
            block.unblock();
            QString id = row >= 0 ? list->item(row)->data(Qt::UserRole).toString() : QString();
            if (id != current)
                select(id);
            else if (row >= 0)
                setRunning(list->item(row)->data(Qt::UserRole + 1).toBool());
        });
    }

    void setRunning(bool on)
    {
        bool had = runningNow;
        runningNow = on;
        bool some = !current.isEmpty();
        startAct->setEnabled(some && !on && !starting);
        showAct->setEnabled(some && on);
        offAct->setEnabled(some && on);
        removeAct->setEnabled(some && !on);
        if (had != on) {
            refreshStatus();
            loadTab();
        }
    }

    void select(const QString &id)
    {
        current = id;
        stack->setCurrentIndex(id.isEmpty() ? 0 : 1);
        delete preview;
        preview = nullptr;
        if (!id.isEmpty()) {
            preview = new ScreenView(id);
            preview->setZoom(0);
            preview->setInteractive(false);
            preview->setCursor(Qt::ArrowCursor);
            previewHolder->addWidget(preview);
        }
        status = QJsonObject();
        loaded.clear();
        QListWidgetItem *it = list->currentItem();
        runningNow = !it || !it->data(Qt::UserRole + 1).toBool();     // force setRunning to see a change
        setRunning(it && it->data(Qt::UserRole + 1).toBool());
    }

    void refreshStatus()
    {
        if (current.isEmpty() || statusBusy)
            return;
        statusBusy = true;
        QByteArray i = current.toUtf8();
        QString asked = current;
        async(this, [i] { return take(nvm_status_json(i.constData())); }, [this, asked](const QJsonObject &s) {
            statusBusy = false;
            if (asked == current && s["ok"].toBool()) {
                status = s;
                showOverview();
            }
        });
    }

    // ---- Overview

    void buildOverview()
    {
        auto *page = new QWidget;
        auto *l = new QHBoxLayout(page);
        auto *left = new QVBoxLayout;
        ovTitle = new QLabel;
        ovTitle->setTextFormat(Qt::RichText);
        ovTitle->setWordWrap(true);
        left->addWidget(ovTitle);
        auto *g1 = new QGroupBox(tr("General"));
        ovGeneral = new QFormLayout(g1);
        left->addWidget(g1);
        auto *g2 = new QGroupBox(tr("Now"));
        ovNow = new QFormLayout(g2);
        left->addWidget(g2);
        auto *g3 = new QGroupBox(tr("Fitted since the factory"));
        auto *g3l = new QVBoxLayout(g3);
        ovMods = new QLabel;
        ovMods->setWordWrap(true);
        g3l->addWidget(ovMods);
        left->addWidget(g3);
        left->addStretch(1);
        l->addLayout(left, 3);
        auto *right = new QGroupBox(tr("Screen"));
        previewHolder = new QVBoxLayout(right);
        right->setMinimumWidth(260);
        l->addWidget(right, 2);
        for (const QString &k : {tr("Model"), tr("Firmware"), tr("Made"), tr("Storage"), tr("Network")}) {
            auto *v = new QLabel;
            v->setTextInteractionFlags(Qt::TextSelectableByMouse);
            v->setWordWrap(true);
            ovGeneral->addRow(k, v);
            ovValues << v;
        }
        for (const QString &k : {tr("State"), tr("Nozzle"), tr("Bed"), tr("Head")}) {
            auto *v = new QLabel;
            ovNow->addRow(k, v);
            ovValues << v;
        }
        tabs->addTab(page, tr("Overview"));
    }

    void showOverview()
    {
        const QJsonObject s = status;
        currentName = s["name"].toString();
        const QJsonObject set = s["settings"].toObject(), p = s["printer"].toObject();
        ovTitle->setText(tr("<h2>%1</h2><p>%2</p>").arg(s["name"].toString().toHtmlEscaped(), s["about"].toString().toHtmlEscaped()));
        QString model = s["model_name"].toString();
        if (s["state"].toString() != "works")
            model += tr(" (untested in emulation)");
        ovValues[0]->setText(model);
        ovValues[1]->setText(s["boot_loader"].toString() == "nocryboot" ? tr("%1, started by nocryboot").arg(s["firmware"].toString()) : s["firmware"].toString());
        ovValues[2]->setText(when(s["created"].toDouble()));
        ovValues[3]->setText(tr("8 GB eMMC, %1 in use on this computer").arg(human(s["disk_bytes"].toDouble())));
        QString net = set["network"].toString("none");
        // with both: the one the printer's ports on this computer lead to now
        const QString netShown = net == "both" && !s["net_via"].toString().isEmpty() ? tr("%1, now through %2").arg(networkName(net), networkName(s["net_via"].toString())) : networkName(net);
        ovValues[4]->setText(net == "none" ? tr("None") : s["net_port"].toInt() ? tr("%1; its web page is at http://127.0.0.1:%2/ while it runs").arg(netShown).arg(s["net_port"].toInt()) : networkName(net));
        bool on = s["running"].toBool();
        ovValues[5]->setText(!on ? tr("Off") : s["paused"].toBool() ? tr("Paused") : tr("Running since %1").arg(when(s["started"].toDouble())));
        ovValues[6]->setText(on && !p.isEmpty() ? tr("%1 °C").arg(p["hotend"].toDouble(), 0, 'f', 1) : "-");
        ovValues[7]->setText(on && !p.isEmpty() ? tr("%1 °C").arg(p["bed"].toDouble(), 0, 'f', 1) : "-");
        ovValues[8]->setText(on && !p.isEmpty() ? tr("X %1   Y %2   Z %3").arg(p["x"].toDouble(), 0, 'f', 1).arg(p["y"].toDouble(), 0, 'f', 1).arg(p["z"].toDouble(), 0, 'f', 2) : "-");
        const QStringList mods = s["mods"].toObject().keys();
        ovMods->setText(mods.isEmpty() ? tr("Nothing: this is the printer as it left the factory.") : mods.join(", "));
        if (preview) {
            const QJsonArray sc = s["screen"].toArray();
            preview->setFallbackSize(QSize(sc[0].toInt(480), sc[1].toInt(272)));
        }
    }

    // ---- Hardware

    void buildHardware()
    {
        hw = new QTreeWidget;
        hw->setHeaderLabels({tr("Part"), tr("Where"), tr("What")});
        hw->setRootIsDecorated(true);
        hw->setAlternatingRowColors(true);
        hw->setSelectionMode(QAbstractItemView::NoSelection);
        hw->header()->setStretchLastSection(true);
        tabs->addTab(hw, tr("Hardware"));
    }

    void showHardware(const QJsonObject &r)
    {
        hw->clear();
        const QJsonObject d = r["description"].toObject();
        const QJsonArray chips = r["chips"].toArray();
        auto group = [this](const QString &name) {
            auto *g = new QTreeWidgetItem(hw, {name});
            QFont f = g->font(0);
            f.setBold(true);
            g->setFont(0, f);
            g->setFirstColumnSpanned(true);
            return g;
        };
        auto pin = [&](const QJsonValue &v) { return pinName(v, chips); };
        auto *g = group(tr("Chips"));
        const QJsonObject board = status["board"].toObject();
        new QTreeWidgetItem(g, {tr("Board"), board["name"].toString(tr("Mainboard")), tr("%1, runs the firmware's Linux with Klipper").arg(board["soc"].toString(tr("its processor")))});
        for (const auto &v : chips) {
            const QJsonObject c = v.toObject();
            new QTreeWidgetItem(g, {tr("Microcontroller \"%1\"").arg(c["name"].toString()), c["serial"].toString(), tr("%1, firmware %2").arg(c["chip"].toString().toUpper(), c["firmware"].toString())});
        }
        g = group(tr("Motors"));
        const QJsonArray axes = d["axes"].toArray();
        const QStringList names = {tr("X"), tr("Y"), tr("Z"), tr("Extruder")};
        for (qsizetype i = 0; i < axes.size(); i++) {
            const QJsonObject a = axes[i].toObject();
            QString stop = !a["stop"].isNull() ? tr("end switch on %1").arg(pin(a["stop"])) : i < 2 && d["sensorless"].toBool() ? tr("homes against the frame") : i == 2 ? tr("homes with the probe") : QString();
            new QTreeWidgetItem(g, {names.value(i), tr("step %1, direction %2").arg(pin(a["step"]), pin(a["dir"])),
                                    tr("%1 steps per mm%2").arg(a["steps_per_mm"].toDouble(), 0, 'f', 2).arg(stop.isEmpty() ? QString() : ", " + stop)});
        }
        new QTreeWidgetItem(g, {tr("Kinematics"), QString(), d["corexy"].toBool() ? tr("CoreXY: two motors move the head together") : tr("Cartesian: one motor for each axis")});
        g = group(tr("Heat"));
        const QPair<QString, const char *> heaters[] = {{tr("Nozzle heater"), "hotend"}, {tr("Bed heater"), "bed"}};
        for (const auto &h : heaters) {
            const QJsonObject o = d[h.second].toObject();
            if (!o.isEmpty())
                new QTreeWidgetItem(g, {h.first, pin(o["pin"]), tr("with a thermistor on analogue input %1").arg(o["adc_channel"].toInt())});
        }
        if (d.contains("chamber"))
            new QTreeWidgetItem(g, {tr("Chamber thermistor"), tr("analogue input %1").arg(d["chamber"].toObject()["channel"].toInt())});
        for (const auto &v : d["thermistors"].toArray())
            new QTreeWidgetItem(g, {tr("Thermistor \"%1\"").arg(v.toObject()["name"].toString()), tr("analogue input %1").arg(v.toObject()["channel"].toInt()), tr("feels the room")});
        g = group(tr("Probes and sensors"));
        if (d.contains("touch"))
            new QTreeWidgetItem(g, {tr("CR-Touch"), pin(d["touch"].toObject()["signal"]), tr("servo probe, controlled on %1").arg(pin(d["touch"].toObject()["control"]))});
        if (d.contains("probe"))
            new QTreeWidgetItem(g, {tr("Switch probe"), pin(d["probe"].toObject()["pin"]), tr("closes %1 mm over the bed").arg(d["probe"].toObject()["z"].toDouble())});
        const QJsonArray gauges = d["gauges"].toArray();
        for (qsizetype i = 0; i < gauges.size(); i++) {
            const QJsonObject o = gauges[i].toObject();
            if (o.contains("clock"))
                new QTreeWidgetItem(g, {gauges.size() > 1 ? tr("Load cell %1").arg(i + 1) : tr("Load cell"), pin(o["data"]), tr("HX711 amplifier; feels the nozzle press on the bed")});
            else
                new QTreeWidgetItem(g, {tr("Pressure sensor"), tr("analogue input %1").arg(o["adc_channel"].toInt()), tr("feels the nozzle press on the bed")});
        }
        if (d.contains("accel"))
            new QTreeWidgetItem(g, {tr("Accelerometer"), pin(d["accel"].toObject()["cs"]), tr("ADXL345 on the tool head, for input shaping")});
        const QJsonObject low = d["held_low"].toObject();
        for (const QString &k : low.keys())
            new QTreeWidgetItem(g, {tr("Filament switch"), pin(low[k]), tr("closed while filament is in it")});
        g = group(tr("Fans and lights"));
        const QJsonArray fans = d["fans"].toArray();
        for (qsizetype i = 0; i < fans.size(); i++)
            new QTreeWidgetItem(g, {i == 0 ? tr("Heat break fan") : tr("Mainboard fan"), pin(fans[i].toObject()["tach"]), tr("speed signal; switched by %1").arg(pin(fans[i].toObject()["drive0"]))});
        for (const auto &v : d["leds"].toArray())
            new QTreeWidgetItem(g, {tr("Lights \"%1\"").arg(v.toObject()["name"].toString()), pin(v.toObject()["pin"]), tr("%1 WS2812").arg(v.toObject()["count"].toInt())});
        if (!g->childCount())
            new QTreeWidgetItem(g, {tr("None the firmware watches")});
        g = group(tr("Guessed, because no file says"));
        for (const auto &v : d["guesses"].toArray()) {
            auto *it = new QTreeWidgetItem(g, {v.toString()});
            it->setFirstColumnSpanned(true);
        }
        hw->expandAll();
        hw->resizeColumnToContents(0);
        hw->resizeColumnToContents(1);
    }

    // ---- Mods

    void buildMods()
    {
        auto *page = new QWidget;
        auto *l = new QVBoxLayout(page);
        auto *lead = new QLabel(tr("A mod is a part on a free pin and the lines in printer.cfg that tell Klipper about it, as on a real printer. Without mods this is the printer as it left the factory."));
        lead->setWordWrap(true);
        l->addWidget(lead);
        auto *split = new QSplitter;
        modTree = new QTreeWidget;
        modTree->setHeaderLabels({tr("Part"), tr("State")});
        modTree->setRootIsDecorated(false);
        modTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        split->addWidget(modTree);
        auto *side = new QWidget;
        auto *sl = new QVBoxLayout(side);
        modText = new QLabel;
        modText->setWordWrap(true);
        modText->setAlignment(Qt::AlignTop);
        modText->setTextFormat(Qt::RichText);
        sl->addWidget(modText, 1);
        auto *row = new QHBoxLayout;
        modFit = new QPushButton(tr("Fit it…"));
        modRemove = new QPushButton(tr("Take it off"));
        row->addWidget(modFit);
        row->addWidget(modRemove);
        row->addStretch(1);
        sl->addLayout(row);
        split->addWidget(side);
        split->setSizes({380, 420});
        l->addWidget(split, 1);
        modNote = new QLabel;
        modNote->setWordWrap(true);
        l->addWidget(modNote);
        connect(modTree, &QTreeWidget::currentItemChanged, this, [this] { showMod(); });
        connect(modFit, &QPushButton::clicked, this, [this] { setMod(true); });
        connect(modRemove, &QPushButton::clicked, this, [this] { setMod(false); });
        tabs->addTab(page, tr("Mods"));
    }

    void showMods(const QJsonObject &r)
    {
        modsData = r;
        QString keep = modTree->currentItem() ? modTree->currentItem()->data(0, Qt::UserRole).toString() : QString();
        modTree->clear();
        QHash<QString, QTreeWidgetItem *> groups;
        QTreeWidgetItem *sel = nullptr;
        for (const auto &v : r["mods"].toArray()) {
            const QJsonObject m = v.toObject();
            QTreeWidgetItem *&g = groups[m["group"].toString()];
            if (!g) {
                g = new QTreeWidgetItem(modTree, {m["group"].toString()});
                QFont f = g->font(0);
                f.setBold(true);
                g->setFont(0, f);
                g->setFlags(Qt::ItemIsEnabled);
                g->setFirstColumnSpanned(true);
            }
            auto *it = new QTreeWidgetItem(g, {m["name"].toString(), m["installed"].toBool() ? tr("Fitted") : m["available"].toBool() ? QString() : tr("Not yet")});
            it->setData(0, Qt::UserRole, m["id"].toString());
            if (!m["available"].toBool())
                it->setForeground(0, palette().placeholderText());
            if (m["id"].toString() == keep || (!sel && keep.isEmpty()))
                sel = it;
        }
        modTree->expandAll();
        modTree->setCurrentItem(sel);
        modNote->setText(runningNow ? tr("The printer is running: what is fitted or taken off now is there after the next start.")
                         : !r["config_own"].toBool() && !status["mods"].toObject().isEmpty() ? tr("This printer has not been started yet, so it has no configuration of its own to put mods into: they take effect from its second start.") : QString());
        showMod();
    }

    QJsonObject currentMod() const
    {
        QString id = modTree->currentItem() ? modTree->currentItem()->data(0, Qt::UserRole).toString() : QString();
        for (const auto &v : modsData["mods"].toArray())
            if (v.toObject()["id"].toString() == id && !id.isEmpty())
                return v.toObject();
        return {};
    }

    void showMod()
    {
        const QJsonObject m = currentMod();
        modFit->setEnabled(m["available"].toBool());
        modFit->setText(m["installed"].toBool() ? tr("Change…") : tr("Fit it…"));
        modRemove->setEnabled(m["installed"].toBool());
        if (m.isEmpty())
            return modText->clear();
        QString t = tr("<h3>%1</h3><p>%2</p>").arg(m["name"].toString().toHtmlEscaped(), m["summary"].toString().toHtmlEscaped());
        if (!m["simulated"].toString().isEmpty())
            t += tr("<p><b>On the simulated printer:</b> %1</p>").arg(m["simulated"].toString().toHtmlEscaped());
        if (!m["available"].toBool())
            t += tr("<p><b>Not yet:</b> %1</p>").arg(m["why_not"].toString().toHtmlEscaped());
        if (m["installed"].toBool()) {
            QStringList v;
            const QJsonObject vals = m["values"].toObject();
            for (const QString &k : vals.keys())
                v << QStringLiteral("%1: %2").arg(k, vals[k].toVariant().toString());
            t += tr("<p><b>Fitted</b> (%1)</p>").arg(v.join(", ").toHtmlEscaped());
        }
        modText->setText(t);
    }

    void setMod(bool install)
    {
        const QJsonObject m = currentMod();
        if (m.isEmpty())
            return;
        QJsonObject values;
        if (install && !askModValues(this, m, modsData, &values))
            return;
        QByteArray i = current.toUtf8(), mod = m["id"].toString().toUtf8(), v = QJsonDocument(values).toJson(QJsonDocument::Compact);
        async(this, [i, mod, install, v] { return take(nvm_set_mod_json(i.constData(), mod.constData(), install, v.constData())); }, [this](const QJsonObject &r) {
            complain(this, r);
            loaded.remove("mods");
            loaded.remove("hardware");
            refreshStatus();
            loadTab();
        });
    }

    // ---- Files

    void buildFiles()
    {
        auto *page = new QWidget;
        auto *l = new QVBoxLayout(page);
        filesLead = new QLabel;
        filesLead->setWordWrap(true);
        l->addWidget(filesLead);
        files = new QTreeWidget;
        files->setHeaderLabels({tr("G-code file"), tr("Size")});
        files->setRootIsDecorated(false);
        files->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        l->addWidget(files, 1);
        addFile = new QPushButton(tr("Put a G-code file on it…"));
        l->addWidget(addFile, 0, Qt::AlignLeft);
        connect(addFile, &QPushButton::clicked, this, [this] {
            QString f = QFileDialog::getOpenFileName(this, tr("Put a G-code file on the printer"), QString(), tr("G-code (*.gcode *.g);;All files (*)"));
            if (f.isEmpty())
                return;
            QByteArray i = current.toUtf8(), p = f.toUtf8();
            addFile->setEnabled(false);
            async(this, [i, p] { return take(nvm_upload_json(i.constData(), p.constData())); }, [this](const QJsonObject &r) {
                complain(this, r);
                loaded.remove("files");
                loadTab();
            });
        });
        tabs->addTab(page, tr("Files"));
    }

    // ---- Logs

    void buildLogs()
    {
        auto *page = new QWidget;
        auto *l = new QVBoxLayout(page);
        auto *row = new QHBoxLayout;
        logWhich = new QComboBox;
        logWhich->setSizeAdjustPolicy(QComboBox::AdjustToContents);
        row->addWidget(logWhich);
        logFollow = new QCheckBox(tr("Follow"));
        logFollow->setChecked(true);
        row->addWidget(logFollow);
        auto *again = new QPushButton(tr("Read again"));
        row->addWidget(again);
        logHint = new QLabel;
        logHint->setEnabled(false);
        row->addWidget(logHint, 1);
        l->addLayout(row);
        logText = new QPlainTextEdit;
        logText->setReadOnly(true);
        logText->setLineWrapMode(QPlainTextEdit::NoWrap);
        logText->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        l->addWidget(logText, 1);
        connect(logWhich, &QComboBox::currentIndexChanged, this, [this] { readLog(); });
        connect(again, &QPushButton::clicked, this, [this] { readLog(); });
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this] {
            if (tabs->currentWidget() == logText->parentWidget() && logFollow->isChecked() && runningNow && isVisible())
                readLog();
        });
        t->start(2500);
        tabs->addTab(page, tr("Logs"));
    }

    void readLog()
    {
        QString which = logWhich->currentData().toString();
        if (which.isEmpty() || current.isEmpty() || logBusy)
            return;
        logBusy = true;
        logHint->setText(which == "klippy" ? tr("Read from the printer's storage: while it runs, the last lines may be missing.") : QString());
        QByteArray i = current.toUtf8(), w = which.toUtf8();
        QString asked = current + "/" + which;
        async(this, [i, w] { return take(nvm_log_json(i.constData(), w.constData(), 400)); }, [this, asked](const QJsonObject &r) {
            logBusy = false;
            if (asked != current + "/" + logWhich->currentData().toString())
                return readLog();
            QString t = r["text"].toString();
            if (t == logText->toPlainText())
                return;
            QScrollBar *sb = logText->verticalScrollBar();
            bool atEnd = sb->value() >= sb->maximum() - 4;
            int at = sb->value();
            logText->setPlainText(t);
            sb->setValue(atEnd || logFollow->isChecked() ? sb->maximum() : at);
        });
    }

    // ---- Settings

    void buildSettings()
    {
        auto *page = new QWidget;
        auto *outer = new QVBoxLayout(page);
        auto *form = new QFormLayout;
        setName = new QLineEdit;
        setName->setMaxLength(60);
        form->addRow(tr("Name"), setName);
        setNet = new QComboBox;
        form->addRow(tr("Network"), setNet);
        setNetHint = new QLabel;
        setNetHint->setWordWrap(true);
        setNetHint->setEnabled(false);
        form->addRow(QString(), setNetHint);
        auto spin = [&](const QString &label, double max, const QString &tip) {
            auto *s = new QDoubleSpinBox;
            s->setRange(0, max);
            s->setSingleStep(0.5);
            s->setDecimals(1);
            s->setSpecialValueText(tr("as usual"));       // lag: 20 times; the others: not slowed
            s->setSuffix(tr(" times"));
            s->setToolTip(tip);
            form->addRow(label, s);
            return s;
        };
        setBusy = spin(tr("Slower while the accelerometer measures"), 10, tr("Time already slows by itself while the board is too busy to keep up. This is a floor for a computer too slow even for that: if input shaping still ends with \"Move queue overflow\", time passes at least this many times slower while the accelerometer measures. Off unless set."));
        setProbe = spin(tr("Slower while a probe on another chip probes"), 10, tr("Time already slows by itself as Klipper's deadlines between two chips come near. This is a floor for a computer too slow even for that: if homing or probing still ends in \"Communication timeout during homing\", try 3 times. Off unless set."));
        setLag = spin(tr("At most this much slower on a busy computer"), 50, tr("Time slows for the whole printer, as far as it takes, when a chip's emulator falls behind, the board's processors are too busy, or one of Klipper's deadlines comes near; Klipper sees no clock bend. Usual: at most 20 times; 1: never."));
        setSlow = spin(tr("Everything slower, always"), 10, tr("Usual: not at all (time slows by itself where needed). A floor for a computer too slow even for that."));
        outer->addLayout(form);
        auto *row = new QHBoxLayout;
        auto *save = new QPushButton(tr("Save"));
        row->addWidget(save);
        setSaved = new QLabel(tr("In force from the printer's next start."));
        setSaved->setEnabled(false);
        row->addWidget(setSaved, 1);
        outer->addLayout(row);
        outer->addStretch(1);
        connect(save, &QPushButton::clicked, this, [this] {
            QJsonObject o{{"name", setName->text()}, {"network", setNet->currentData().toString()}};
            const QPair<const char *, QDoubleSpinBox *> spins[] = {{"busy_slow", setBusy}, {"probe_slow", setProbe}, {"lag_slow", setLag}, {"slow", setSlow}};
            for (const auto &s : spins)
                o[s.first] = s.second->value() > 0 ? QJsonValue(s.second->value()) : QJsonValue();
            QByteArray i = current.toUtf8(), v = QJsonDocument(o).toJson(QJsonDocument::Compact);
            async(this, [i, v] { return take(nvm_set_settings_json(i.constData(), v.constData())); }, [this](const QJsonObject &r) {
                complain(this, r);
                if (r["ok"].toBool())
                    setSaved->setText(tr("Saved. In force from the printer's next start."));
                refreshList();
                refreshStatus();
            });
        });
        connect(setNet, &QComboBox::currentIndexChanged, this, [this] {
            QString n = setNet->currentData().toString();
            setNetHint->setText(n == "ethernet" ? tr("A cable into the emulator's own little network: the printer gets an address by itself, and its web page and Creality's LAN protocol are reachable on this computer.")
                                : n == "both" ? tr("A cable and the Wi-Fi chip at once, as on a real K1 Max: two networks of the emulator's own. The printer's web page and Creality's LAN protocol on this computer follow whichever of the two is in use (Ethernet first; Wi-Fi once Ethernet goes and Wi-Fi is joined, from the printer's own screen).")
                                : n == "wifi" ? tr("The emulated Wi-Fi chip. The printer finds the networks \"scribbler\" (password \"scribbler\") and \"scribbler-open\" to join from its own screen.")
                                : tr("Nothing plugged in."));
        });
        tabs->addTab(page, tr("Settings"));
    }

    void showSettings()
    {
        const QJsonObject set = status["settings"].toObject();
        setName->setText(status["name"].toString());
        QSignalBlocker b(setNet);
        setNet->clear();
        for (const auto &v : status["networks"].toArray())
            setNet->addItem(networkName(v.toString()), v.toString());
        int at = setNet->findData(set["network"].toString("none"));
        setNet->setCurrentIndex(qMax(0, at));
        b.unblock();
        emit setNet->currentIndexChanged(setNet->currentIndex());
        setBusy->setValue(set["busy_slow"].toDouble());
        setProbe->setValue(set["probe_slow"].toDouble());
        setLag->setValue(set["lag_slow"].toDouble());
        setSlow->setValue(set["slow"].toDouble());
        setSaved->setText(tr("In force from the printer's next start."));
    }

    // what the tab in front shows is read when it comes to the front, once for a printer and state
    void loadTab()
    {
        if (current.isEmpty())
            return;
        QByteArray i = current.toUtf8();
        QString asked = current;
        QWidget *w = tabs->currentWidget();
        auto fresh = [this, asked](const QString &what) {
            if (loaded.contains(what))
                return false;
            loaded.insert(what);
            return true;
        };
        if (w == hw && fresh("hardware")) {
            async(this, [i] { return take(nvm_hardware_json(i.constData())); }, [this, asked](const QJsonObject &r) { if (asked == current) showHardware(r); });
        } else if (w == modTree->parentWidget()->parentWidget() && fresh("mods")) {
            async(this, [i] { return take(nvm_mods_json(i.constData())); }, [this, asked](const QJsonObject &r) { if (asked == current) showMods(r); });
        } else if (w == files->parentWidget() && fresh("files")) {
            filesLead->setText(runningNow ? tr("The printer is running: files can be put on its own storage here only while it is off. A USB stick can be plugged in while it runs: the USB page of the printer's window.") : tr("Files put here are on the printer's own storage when it starts, as if copied from a USB stick."));
            addFile->setEnabled(!runningNow);
            async(this, [i] { return take(nvm_files_json(i.constData())); }, [this, asked](const QJsonObject &r) {
                if (asked != current)
                    return;
                files->clear();
                for (const auto &v : r["files"].toArray())
                    new QTreeWidgetItem(files, {v.toObject()["name"].toString(), human(v.toObject()["bytes"].toDouble())});
                if (!files->topLevelItemCount())
                    new QTreeWidgetItem(files, {tr("No files on it")});
            });
        } else if (w == logText->parentWidget() && fresh("logs")) {
            async(this, [i] { return take(nvm_logs_json(i.constData())); }, [this, asked](const QJsonObject &r) {
                if (asked != current)
                    return;
                QString keep = logWhich->currentData().toString();
                QSignalBlocker b(logWhich);
                logWhich->clear();
                for (const auto &v : r["logs"].toArray())
                    logWhich->addItem(v.toObject()["name"].toString(), v.toObject()["id"].toString());
                logWhich->setCurrentIndex(qMax(0, logWhich->findData(keep)));
                b.unblock();
                logText->clear();
                readLog();
            });
        } else if (w == setName->parentWidget() && fresh("settings")) {
            if (status.isEmpty()) {
                loaded.remove("settings");
                QTimer::singleShot(300, this, [this] { loadTab(); });
            } else {
                showSettings();
            }
        }
    }

    // ---- actions

    void newPrinter()
    {
        NewPrinterDialog d(this);
        if (d.exec() == QDialog::Accepted) {
            wanted = d.made;
            refreshList();
        }
    }

    void start()
    {
        if (current.isEmpty() || starting)
            return;
        starting = true;
        startAct->setEnabled(false);
        statusBar()->showMessage(tr("Starting \"%1\"…").arg(currentName));
        QByteArray i = current.toUtf8();
        QString id = current;
        async(this, [i] { return take(nvm_start_json(i.constData())); }, [this, id](const QJsonObject &r) {
            starting = false;
            statusBar()->clearMessage();
            complain(this, r);
            refreshList();
            if (!r["ok"].toBool())
                return;
            PrinterWindow *w = openWindow(id);
            if (!r["note"].toString().isEmpty())
                QMessageBox::information(w, tr("scribbler"), r["note"].toString());
        });
    }

    void removePrinter()
    {
        if (current.isEmpty())
            return;
        QMessageBox box(QMessageBox::Warning, windowTitle(), tr("Remove \"%1\"?").arg(currentName), QMessageBox::Cancel, this);
        box.setInformativeText(tr("The printer is deleted with its storage and everything on it. This cannot be undone."));
        auto *yes = box.addButton(tr("Remove"), QMessageBox::DestructiveRole);
        box.exec();
        if (box.clickedButton() != yes)
            return;
        if (PrinterWindow *w = windows.take(current)) {
            w->quiet = true;
            w->close();
            w->deleteLater();
        }
        QByteArray i = current.toUtf8();
        async(this, [i] { return take(nvm_delete_json(i.constData())); }, [this](const QJsonObject &r) { complain(this, r); refreshList(); });
    }

    QAction *newAct, *startAct, *showAct, *offAct, *removeAct;
    QListWidget *list;
    QStackedWidget *stack;
    QTabWidget *tabs;
    QHash<QString, PrinterWindow *> windows;
    QString work, current, currentName, wanted;
    QJsonObject status, modsData;
    QSet<QString> loaded;
    int runningCount = 0;
    bool runningNow = false, starting = false, listBusy = false, statusBusy = false, logBusy = false;

    QLabel *ovTitle, *ovMods;
    QFormLayout *ovGeneral, *ovNow;
    QList<QLabel *> ovValues;
    QVBoxLayout *previewHolder;
    ScreenView *preview = nullptr;
    QTreeWidget *hw, *modTree, *files;
    QLabel *modText, *modNote, *filesLead, *logHint, *setNetHint, *setSaved;
    QPushButton *modFit, *modRemove, *addFile;
    QComboBox *logWhich, *setNet;
    QCheckBox *logFollow;
    QPlainTextEdit *logText;
    QLineEdit *setName;
    QDoubleSpinBox *setBusy, *setProbe, *setLag, *setSlow;
};

// ---------------------------------------------------------------------------------------------

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--camera"))     // a virtual webcam's pictures, headless (camera.h)
        return cameraMain(argc, argv);
    Machine3D::setDefaultFormat();
    QApplication app(argc, argv);
    QApplication::setApplicationName("scribbler");
    QApplication::setOrganizationName("scribbler");
    QApplication::setApplicationVersion(QStringLiteral(SCRIBBLER_VERSION));
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/scribbler.png")));
    QApplication::setDesktopFileName(QStringLiteral("scribbler"));
    QApplication::setQuitOnLastWindowClosed(false);
    applyWebUiFirst();      // the launcher's preference, for the core's choice of a printer's web page
    // --timing FILE: only the timing measurement, as this program starts it, written to FILE (timing.h); beside any open launcher
    if (app.arguments().value(1) == "--timing" && app.arguments().size() >= 3) {
        TimingDialog d(nullptr, QFileInfo(app.arguments()[2]).absoluteFilePath());
        return d.exec();
    }
    // One launcher for a place of printers.  A second start (a shortcut clicked again, or
    // "--show ID" / "--start ID" from a script) hands its request to the one that is open and
    // ends: each launcher opens windows of its own on the same printers, and with several the
    // desk fills with doubles.  The request is a line in a file beside the lock; the open
    // launcher watches the directory.  Not for the picture-taking modes (--selftest...).
    const QStringList args0 = app.arguments();
    const QString work = take(nvm_about_json())["work"].toString();
    const QString requestFile = work + "/launcher-request";
    // The place may not be there yet (the first start of a package): the lock below is a file
    // in it, and a lock that cannot be made must not read as "another launcher is open".
    if (!work.isEmpty())
        QDir().mkpath(work);
    QLockFile only(work + "/launcher.lock");
    only.setStaleLockTime(0);
    // "--view ID": only that printer's window, beside whatever launcher is open - a second
    // look at a running printer, nothing more; it ends when the window is closed.
    const bool viewer = args0.value(1) == "--view" && args0.size() >= 3;
    // Which build this is, for a second launcher to tell the open one apart from itself: the
    // open one writes it beside the lock ("launcher.info": its process and this).
    const QString build = QStringLiteral(SCRIBBLER_VERSION " (built " __DATE__ " " __TIME__ ")");
    const QString infoFile = work + "/launcher.info";
    while (!work.isEmpty() && !viewer && !args0.value(1).startsWith("--selftest") && !only.tryLock(0)) {
        if (only.error() != QLockFile::LockFailedError) {
            // no other launcher: the lock file itself could not be made (the folder is missing
            // or cannot be written)
            const QString why = QObject::tr("The folder for the printers cannot be written: %1").arg(QDir::toNativeSeparators(work));
            fprintf(stderr, "scribbler: %s\n", qPrintable(why));
            if (args0.size() <= 1) {
                QMessageBox box(QMessageBox::Critical, QObject::tr("scribbler"), why);
                box.setInformativeText(QObject::tr("Make it, or give write access to it, and start the launcher again. Another folder can be named in the environment variable SCRIBBLER_WORK."));
                if (envSet("DIALOG_GRAB"))
                    QTimer::singleShot(1000, &box, [&box] {
                        box.grab().save(envValue("DIALOG_GRAB"));
                        box.reject();
                    });
                box.exec();
            }
            return 4;
        }
        qint64 pid = 0;
        QString host, program;
        only.getLockInfo(&pid, &host, &program);
        QFile info(infoFile);
        const QJsonObject open = info.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(info.readAll()).object() : QJsonObject();
        const bool known = open["pid"].toDouble() == double(pid);
        const bool same = known && open["build"].toString() == build;
        const QString other = known ? open["build"].toString() : QObject::tr("an older build, which does not say which");
        // the request: a line in a file the open launcher takes away when it has read it
        bool taken = false;
        QFile f(requestFile);
        if (f.open(QIODevice::WriteOnly | QIODevice::Append)) {
            f.write((args0.mid(1, 2).join(' ') + "\n").toUtf8());
            f.close();
            QElapsedTimer waited;
            waited.start();
            while (!(taken = !QFile::exists(requestFile)) && waited.elapsed() < 4000)
                QThread::msleep(100);
        }
        const bool script = args0.size() > 1;       // --show / --start: from a script, which gets words and a status, no dialog
        if (taken && (same || script)) {
            if (!same)
                fprintf(stderr, "scribbler: handed to the launcher that is open (process %lld), which is another build: %s\n", (long long)pid, qPrintable(other));
            return 0;
        }
        if (!taken)
            QFile::remove(requestFile);
        if (script) {
            fprintf(stderr, "scribbler: a launcher is open for these printers (process %lld) and does not answer; nothing was done\n", (long long)pid);
            return 3;
        }
        QMessageBox box(QMessageBox::Information, QObject::tr("scribbler"), QString());
        QPushButton *again = nullptr;
        if (taken) {
            box.setText(QObject::tr("Another launcher is already open for these printers (process %1). It was asked to show its window.").arg(pid));
            box.setInformativeText(QObject::tr("It is another build than this one:\n  open: %1\n  this: %2\nTo use this one, close that launcher first - its printers can go on running - and start this again.").arg(other, build));
            again = box.addButton(QObject::tr("Bring it to the front again"), QMessageBox::ActionRole);
        } else {
            box.setIcon(QMessageBox::Warning);
            box.setText(QObject::tr("A launcher is already open for these printers (process %1), but it does not answer.").arg(pid));
            box.setInformativeText(QObject::tr("Its window may be hidden, or it hangs (%1). If it does not come back, end that process and start the launcher again. %2").arg(other,
                known ? QObject::tr("Printers it started are switched off when it is ended that way (not when it is closed with \"keep them running\").")
                      : QObject::tr("Printers started by a launcher that old go on running when it is ended; the new launcher lists them.")));
            again = box.addButton(QObject::tr("Try again"), QMessageBox::ActionRole);
        }
        box.addButton(QMessageBox::Close);
        if (envSet("DIALOG_GRAB"))      // (for a picture of it: taken after a second, then closed)
            QTimer::singleShot(1000, &box, [&box] {
                box.grab().save(envValue("DIALOG_GRAB"));
                box.reject();
            });
        box.exec();
        if (box.clickedButton() != again)
            return taken ? 0 : 3;
    }
    if (only.isLocked()) {
        QFile info(infoFile);
        if (info.open(QIODevice::WriteOnly | QIODevice::Truncate))
            info.write(QJsonDocument(QJsonObject{{"pid", double(QCoreApplication::applicationPid())}, {"build", build}}).toJson(QJsonDocument::Compact));
    }
    // However this program ends in an orderly way, the printers it started run on (only a crash or
    // a kill switches them off: see nvm_start_json); the place is free for the next launcher at
    // once; and should something hold the end up (a window waiting for a printer that hangs),
    // the process is gone a few seconds later all the same.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [&] {
        nvm_keep_running();
        if (only.isLocked()) {
            QFile::remove(infoFile);
            only.unlock();
        }
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(4));
            std::_Exit(0);
        }).detach();
    });

    Manager m;
    if (viewer) {
        m.quiet = true;
        QApplication::setQuitOnLastWindowClosed(true);
        m.openWindow(args0[2]);
    } else {
        m.show();
    }

    auto request = [&m](const QString &what, const QString &id) {
        if ((what == "--show" || what == "--start") && !id.isEmpty()) {
            m.selectId(id);
            if (what == "--start")
                QTimer::singleShot(900, [&m] { m.startSelected(); });
            else
                QTimer::singleShot(900, [&m, id] { m.openWindow(id); });
        } else {
            m.showNormal();
            m.raise();
            m.activateWindow();
        }
    };
    // Requests are taken by the launcher that has the lock, and by one only: the file is moved to
    // a name of this process's own before it is read (should two launchers ever watch one place -
    // a lock set aside by hand - each request is done once), and a launcher that finds another's
    // name in the lock leaves requests alone. The directory is watched, and looked at every second
    // besides: a watch can miss what happens on some file systems.
    QFileSystemWatcher asked;
    QTimer askedToo;
    if (only.isLocked()) {
        QFile::remove(requestFile);
        asked.addPath(work);
        auto takeRequests = [&] {
            if (!QFile::exists(requestFile))
                return;
            qint64 pid = 0;
            QString host, program;
            QLockFile now(work + "/launcher.lock");
            if (now.getLockInfo(&pid, &host, &program) && pid != QCoreApplication::applicationPid())
                return;     // (the place is another launcher's now)
            const QString mine = requestFile + "." + QString::number(QCoreApplication::applicationPid());
            QFile::remove(mine);
            if (!QFile::rename(requestFile, mine))
                return;
            QFile f(mine);
            if (!f.open(QIODevice::ReadOnly))
                return;
            const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
            f.close();
            QFile::remove(mine);
            for (const QString &l : lines)
                request(l.section(' ', 0, 0), l.section(' ', 1));
            if (lines.isEmpty())
                request(QString(), QString());
        };
        QObject::connect(&asked, &QFileSystemWatcher::directoryChanged, &m, takeRequests);
        QObject::connect(&askedToo, &QTimer::timeout, &m, takeRequests);
        askedToo.start(1000);
    }

    // For tests of the launcher itself: SCRIBBLER_MANAGER_PLAY="SECONDS WHAT ARG|...": select ID, start,
    // off (the marked printer's Power off), show ID, grab FILE.png, press BUTTON (of the question in front)
    for (const QString &step : envValue("MANAGER_PLAY").split('|', Qt::SkipEmptyParts))
        QTimer::singleShot(int(step.section(' ', 0, 0).toDouble() * 1000), &m, [&m, step] {
            const QString what = step.section(' ', 1, 1), arg = step.section(' ', 2);
            if (what == "select")
                m.selectId(arg);
            else if (what == "start")
                m.startSelected();
            else if (what == "off")
                m.powerOffSelected();
            else if (what == "show")
                m.openWindow(arg);
            else if (what == "grab")
                m.grab().save(arg);
            else if (what == "press") {     // the question in front: its button of that name
                if (QWidget *d = QApplication::activeModalWidget())
                    for (QAbstractButton *b : d->findChildren<QAbstractButton *>())
                        if (QString(b->text()).remove('&') == arg) {
                            b->click();
                            break;
                        }
            }
        });
    // SCRIBBLER_CLOSE_AFTER="SECONDS BUTTON" closes the launcher's window after
    // that time and presses the button of that name in the question that follows.
    if (envSet("CLOSE_AFTER")) {
        const QString plan = envValue("CLOSE_AFTER");
        const int ms = int(plan.section(' ', 0, 0).toDouble() * 1000);
        QTimer::singleShot(ms + 1200, [plan] {
            if (QWidget *d = QApplication::activeModalWidget())
                for (QAbstractButton *b : d->findChildren<QAbstractButton *>())
                    if (QString(b->text()).remove('&') == plan.section(' ', 1)) {
                        b->click();
                        break;
                    }
        });
        QTimer::singleShot(ms, [&m] { m.close(); });
    }

    // --show PRINTER: with that printer's window open (a printer started from the command line
    // has no window of its own);  --start PRINTER: switch it on first, as the Start button does
    // --selftest OUT.png [PRINTER [TAB]]: the manager's picture
    // --selftest-window PRINTER OUT.png [SECONDS [X Y]]: a printer's window (the printer is not started)
    const QStringList args = app.arguments();
    if ((args.value(1) == "--show" || args.value(1) == "--start") && args.size() >= 3) {
        request(args[1], args[2]);
    } else if (args.value(1) == "--selftest" && args.size() >= 3) {
        m.quiet = true;
        if (args.size() >= 4)
            m.selectId(args[3]);
        QTimer::singleShot(900, [&] { m.showTab(args.value(4).toInt()); });
        QTimer::singleShot(3500, [&] { QApplication::exit(m.grab().save(args[2]) ? 0 : 1); });
    } else if (args.value(1) == "--selftest-new" && args.size() >= 3) {      // the dialog for a new printer
        auto *d = new NewPrinterDialog(&m);
        d->show();
        // SCRIBBLER_NEW_PLAY="SECONDS WHAT ARG|...": model ID (a firmware line's too), boot LOADER, name TEXT, developer on|off, dial print|hardware NAME, advanced on|off,
        // set KEY VALUE, make; grab FILE.png (the dialog), prefs FILE.png (the Preferences dialog's picture);
        // with it, the program ends after SECONDS (the 4th argument, else 1.5)
        for (const QString &step : envValue("NEW_PLAY").split('|', Qt::SkipEmptyParts))
            QTimer::singleShot(int(step.section(' ', 0, 0).toDouble() * 1000), d, [d, step] {
                const QString what = step.section(' ', 1, 1), arg = step.section(' ', 2);
                if (what == "grab")
                    d->grab().save(arg);
                else if (what == "prefs") {
                    PreferencesDialog p(d);
                    p.show();
                    p.adjustSize();
                    QApplication::processEvents();
                    p.grab().save(arg);
                } else
                    d->play(what, arg);
            });
        QTimer::singleShot(int(args.value(3, "1.5").toDouble() * 1000), [&, d] { QApplication::exit(d->grab().save(args[2]) ? 0 : 1); });
    } else if (args.value(1) == "--selftest-window" && args.size() >= 4) {
        m.quiet = true;
        PrinterWindow *w = m.openWindow(args[2]);
        w->quiet = true;
        if (envSet("VIEW"))    // the machine's picture from that view (0 corner, 1 front, 2 top)
            QTimer::singleShot(1500, [w] { w->lookFrom(envInt("VIEW")); });
        // SCRIBBLER_CAMERA="X Y Z DISTANCE AZIMUTH ELEVATION": the 3D view from there (a point on the bed, mm; radians)
        if (envSet("CAMERA"))
            QTimer::singleShot(1700, [w] {
                const QStringList c = envValue("CAMERA").split(' ', Qt::SkipEmptyParts);
                if (c.size() == 6)
                    w->lookAt(QVector3D(c[0].toFloat(), c[1].toFloat(), c[2].toFloat()), c[3].toFloat(), c[4].toFloat(), c[5].toFloat());
            });
        // SCRIBBLER_PAGE=console|shell: with that page in front. SCRIBBLER_TERM_PLAY="SECONDS WHAT ARG|...":
        // things done to its terminal at those moments (`PrinterWindow::play`: type, size, scroll, page, grab)
        if (envSet("PAGE"))
            QTimer::singleShot(200, [w] { w->showPage(envValue("PAGE")); });
        for (const QString &step : envValue("TERM_PLAY").split('|', Qt::SkipEmptyParts))
            QTimer::singleShot(int(step.section(' ', 0, 0).toDouble() * 1000), [w, step] { w->play(step.section(' ', 1, 1), step.section(' ', 2)); });
        if (args.size() >= 7)       // ... X Y: with a touch there, a second and a half after the start
            QTimer::singleShot(1500, [&, w] { w->tap(args[5].toDouble(), args[6].toDouble()); });
        // SCRIBBLER_WINDOW=WxH: the window that size; SCRIBBLER_GRAB=view: the picture of the 3D view alone
        const QStringList size = envValue("WINDOW").split('x');
        if (size.size() == 2)
            w->resize(size[0].toInt(), size[1].toInt());
        // SCRIBBLER_VIEW_SIZE=WxH: the 3D view at least that large (its panel is narrow otherwise)
        const QStringList viewSize = envValue("VIEW_SIZE").split('x');
        if (viewSize.size() == 2)
            w->viewSize(viewSize[0].toInt(), viewSize[1].toInt());
        QTimer::singleShot(int(args.value(4, "4").toDouble() * 1000), [&, w] {
            const bool view = envValue("GRAB") == "view";
            QApplication::exit((view ? w->viewPicture().save(args[3]) : w->grab().save(args[3])) ? 0 : 1);
        });
    }
    const int status = app.exec();
    nvm_keep_running();
    return status;
}
