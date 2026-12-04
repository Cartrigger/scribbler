// The printer window's USB page (host/core usb.rs): the sticks in the printer's USB socket - an
// image file, a folder of this computer made into a FAT32 stick, a new blank one - plugged in
// and taken out while the printer runs or for its next start, and what came back into a folder
// when its stick was taken out.
//
// Nothing here waits on the window's thread, and nothing is done without a sign of it: a row is
// there the moment something is asked for, and its State says what is being done to it as the
// work goes on (the folder read, the stick made with its share done, plugged in, the printer's
// Linux seeing and mounting it; let go, pulled, checked, copied back), with a bar beside it.
#pragma once
#include "widgets.h"
#include <cstdio>
#include <memory>

// One at a time on a printer's USB socket from this program: what plugs in and pulls out
// (sticks, this computer's devices, adapters and their units) writes the same list of the
// printer's and speaks to the same emulator. Held by the work, never by the window's thread.
inline std::shared_ptr<QMutex> usbSocketTurn(const QString &printer)
{
    static QMutex guard;
    static QHash<QString, std::shared_ptr<QMutex>> all;
    QMutexLocker l(&guard);
    auto &m = all[printer];
    if (!m)
        m = std::make_shared<QMutex>();
    return m;
}

// "Allow access…" (Linux; host/core usbaccess.rs): a device of this computer that belongs to root
// given to this user through the desktop's own password dialog (polkit's pkexec: KDE's, GNOME's).
// What would be run as root is shown before anything is; the asking runs off the window's thread
// (it lasts as long as the password dialog is open); what came of it stays in this dialog.
class AllowDialog : public QDialog
{
public:
    AllowDialog(const QString &place, const QString &id, const QString &name, const QString &node, QWidget *parent, std::function<void(const QString &)> after)
        : QDialog(parent), place(place), after(std::move(after))
    {
        setWindowTitle(tr("Allow access to %1").arg(id));
        setAttribute(Qt::WA_DeleteOnClose);
        auto *l = new QVBoxLayout(this);
        // (the name is what the device says of itself: shown as text, never as markup)
        text = new QLabel(tr("<p><b>%1</b> belongs to root (%2): you may not use it, so it cannot be given to the printer.</p>"
                             "<p>An administrator can allow it - your desktop asks for the administrator's password.</p>")
                              .arg(name.toHtmlEscaped(), node.toHtmlEscaped()));
        text->setWordWrap(true);
        l->addWidget(text);
        ways = new QLabel(tr("<b>This time</b>: until the device is unplugged.<br><b>Always for this device</b>: whenever a %1 is plugged in, "
                             "for whoever is at this computer; \"Always allowed…\" on the USB page takes it away again.").arg(id.toHtmlEscaped()));
        ways->setWordWrap(true);
        l->addWidget(ways);
        runs = new QLabel(tr("Looking at what would be run…"));
        runs->setWordWrap(true);
        runs->setTextInteractionFlags(Qt::TextSelectableByMouse);
        l->addWidget(runs, 1);
        bar = new QProgressBar;
        bar->setRange(0, 0);
        bar->setTextVisible(false);
        bar->hide();
        l->addWidget(bar);
        auto *row = new QHBoxLayout;
        row->addStretch(1);
        once = new QPushButton(themed("dialog-password", QStyle::SP_DialogYesButton), tr("This time"));
        always = new QPushButton(themed("dialog-password", QStyle::SP_DialogYesButton), tr("Always for this device"));
        shut = new QPushButton(tr("Cancel"));
        for (QPushButton *b : {once, always}) {
            b->setEnabled(false);
            b->setToolTip(tr("Looking at what would be run…"));
            row->addWidget(b);
        }
        row->addWidget(shut);
        l->addLayout(row);
        connect(once, &QPushButton::clicked, this, [this] { go("once"); });
        connect(always, &QPushButton::clicked, this, [this] { go("always"); });
        connect(shut, &QPushButton::clicked, this, &QDialog::reject);
        setMinimumWidth(720);
        for (const char *m : {"once", "always"}) {
            const QByteArray a = place.toUtf8(), mode(m);
            async(this, [a, mode] { return take(nvm_usb_access_json(a.constData(), mode.constData(), 0)); },
                  [this, mode](const QJsonObject &r) { previewed(QString::fromLatin1(mode), r); });
        }
    }

    // For the selftest: "once", "always", "cancel"
    void press(const QString &which)
    {
        QPushButton *b = which == "once" ? once : which == "always" ? always : shut;
        if (b->isEnabled())
            b->click();
    }

private:
    static QString pre(const QStringList &lines)
    {
        return QStringLiteral("<pre style=\"margin-left: 12px; white-space: pre-wrap\">%1</pre>").arg(lines.join('\n').toHtmlEscaped());
    }

    static QString asks(int n)
    {
        return n == 1 ? tr("(the password is asked once)") : tr("(the password may be asked up to %1 times, once for each command)").arg(n);
    }

    void previewed(const QString &mode, const QJsonObject &r)
    {
        seen[mode] = r;
        if (seen.size() < 2)
            return;
        const QJsonObject o = seen["once"], a = seen["always"];
        if (!o["ok"].toBool() || !a["ok"].toBool()) {
            const QString why = !o["ok"].toBool() ? o["error"].toString() : a["error"].toString();
            runs->setText(tr("Not offered: %1").arg(why.toHtmlEscaped()));
            for (QPushButton *b : {once, always})
                b->setToolTip(tr("Not offered: %1").arg(why));
            return;
        }
        auto list = [](const QJsonValue &v) {
            QStringList l;
            for (const auto &x : v.toArray())
                l << x.toString();
            return l;
        };
        if (a["elevate"].isNull()) {
            // no pkexec here: what to run by hand, and nothing to press
            runs->setText(tr("There is no pkexec (polkit) on this computer, so the password cannot be asked here. As root, run:") + "<br><b>" + tr("This time") + "</b>" + pre(list(o["commands"]))
                          + "<b>" + tr("Always for this device") + "</b>" + pre(list(a["commands"])));
            for (QPushButton *b : {once, always})
                b->setToolTip(tr("There is no pkexec (polkit) on this computer: run the commands shown as root."));
            return;
        }
        QStringList alwaysRuns = list(a["run"]);
        if (a["input"].isString() && !alwaysRuns.isEmpty())
            for (const QString &line : a["input"].toString().split('\n', Qt::SkipEmptyParts))
                alwaysRuns.insert(alwaysRuns.size() - 2, QStringLiteral("    ") + tr("given the line: %1").arg(line));
        runs->setText(tr("What runs as root - each command through pkexec, for which your desktop's password dialog says "
                         "\"%1\", with the command in its details:").arg(a["dialog"].toString().toHtmlEscaped())
                      + "<br><b>" + tr("This time") + "</b> " + asks(o["asks"].toInt()) + pre(list(o["run"]))
                      + "<b>" + tr("Always for this device") + "</b> " + asks(a["asks"].toInt()) + pre(alwaysRuns));
        adjustSize();
        once->setEnabled(true);
        always->setEnabled(true);
        once->setToolTip(o["what"].toString() + "\n" + list(o["run"]).join('\n'));
        always->setToolTip(a["what"].toString() + "\n" + list(a["run"]).join('\n'));
    }

    void go(const QString &mode)
    {
        once->setEnabled(false);
        always->setEnabled(false);
        for (QPushButton *b : {once, always})
            b->setToolTip(tr("Waiting for the password dialog"));
        shut->setText(tr("Close"));
        bar->show();
        ways->hide();
        text->setText(tr("<p>Waiting for the administrator's password in your desktop's own dialog - it may be behind this window.</p>"));
        const QByteArray a = place.toUtf8(), m = mode.toLatin1();
        async(this, [a, m] { return take(nvm_usb_access_json(a.constData(), m.constData(), 1)); }, [this](const QJsonObject &r) { answered(r); });
    }

    void answered(const QJsonObject &r)
    {
        bar->hide();
        QString said;
        QStringList byHand;
        for (const auto &x : r["by_hand"].toArray())
            byHand << x.toString();
        if (!r["ok"].toBool()) {
            said = tr("Not done: %1").arg(r["error"].toString());
        } else {
            said = r["said"].toString();
            if (r["outcome"].toString() == "done" && r["access"].toBool())
                said += QStringLiteral(". ") + tr("\"Plug into the printer\" can be pressed now.");
        }
        text->setText(QStringLiteral("<p>%1</p>").arg(said.toHtmlEscaped().replace('\n', "<br>")) + (byHand.isEmpty() ? QString() : pre(byHand)));
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        runs->hide();
        adjustSize();
        if (after)
            after(said);
    }

    QString place;
    std::function<void(const QString &)> after;
    QHash<QString, QJsonObject> seen;
    QLabel *text, *ways, *runs;
    QProgressBar *bar;
    QPushButton *once, *always, *shut;
};

// "Always allowed…" (Linux): the devices "Always for this device" gave a udev rule, and Forget,
// which takes only our own lines out of the file again (through the password dialog).
class AllowedDialog : public QDialog
{
public:
    AllowedDialog(QWidget *parent, std::function<void(const QString &)> after) : QDialog(parent), after(std::move(after))
    {
        setWindowTitle(tr("Devices allowed always"));
        setAttribute(Qt::WA_DeleteOnClose);
        auto *l = new QVBoxLayout(this);
        text = new QLabel;
        text->setWordWrap(true);
        l->addWidget(text);
        list = new QListWidget;
        l->addWidget(list, 1);
        auto *row = new QHBoxLayout;
        row->addStretch(1);
        forget = new QPushButton(themed("edit-delete", QStyle::SP_TrashIcon), tr("Forget"));
        auto *shut = new QPushButton(tr("Close"));
        row->addWidget(forget);
        row->addWidget(shut);
        l->addLayout(row);
        connect(shut, &QPushButton::clicked, this, &QDialog::reject);
        connect(list, &QListWidget::currentRowChanged, this, [this] { enable(); });
        connect(forget, &QPushButton::clicked, this, [this] {
            if (!list->currentItem())
                return;
            working = true;
            enable();
            text->setText(tr("Waiting for the administrator's password in your desktop's own dialog…"));
            const QByteArray vp = list->currentItem()->text().toLatin1();
            async(this, [vp] { return take(nvm_usb_access_json(vp.constData(), "forget", 1)); }, [this](const QJsonObject &r) {
                working = false;
                QString said = r["ok"].toBool() ? r["said"].toString() : tr("Not done: %1").arg(r["error"].toString());
                for (const auto &x : r["by_hand"].toArray())
                    said += "\n  " + x.toString();
                if (this->after)
                    this->after(said);
                load(said);
            });
        });
        setMinimumWidth(480);
        load(QString());
    }

private:
    void load(const QString &said)
    {
        async(this, [] { return take(nvm_usb_access_json("", "list", 0)); }, [this, said](const QJsonObject &r) {
            list->clear();
            for (const auto &x : r["devices"].toArray())
                list->addItem(x.toString());
            const QString about = list->count() ? tr("These vendor:product numbers have a rule of ours in %1: whoever is at this computer may use such a device. "
                                                     "Forget takes our two lines for the marked one out of the file (asking for the administrator's password); "
                                                     "a device plugged in now keeps its permission until it is unplugged.").arg(r["file"].toString())
                                                : tr("No device is allowed always by scribbler (%1).").arg(r["file"].toString());
            text->setText(said.isEmpty() ? about : said + "\n\n" + about);
            enable();
        });
    }

    void enable()
    {
        forget->setEnabled(!working && list->currentItem());
        forget->setToolTip(working ? tr("Waiting for the password dialog") : list->currentItem() ? tr("Take this device's rule out of the file") : tr("Mark a device in the list to forget it"));
    }

    std::function<void(const QString &)> after;
    QLabel *text;
    QListWidget *list;
    QPushButton *forget;
    bool working = false;
};

class UsbPage : public QWidget
{
public:
    explicit UsbPage(const QString &printer, QWidget *parent = nullptr) : QWidget(parent), id(printer)
    {
        // (three lists and what was said: more than a small window holds, so the page scrolls)
        auto *whole = new QVBoxLayout(this);
        whole->setContentsMargins(0, 0, 0, 0);
        scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *inner = new QWidget;
        outer = new QVBoxLayout(inner);
        outer->setContentsMargins(8, 8, 8, 8);
        scroll->setWidget(inner);
        whole->addWidget(scroll);
        head = new QLabel;
        head->setWordWrap(true);
        outer->addWidget(head);

        auto *box = new QGroupBox(tr("USB sticks"));
        auto *bl = new QVBoxLayout(box);
        sticks = new QTreeWidget;
        sticks->setHeaderLabels({tr("Stick"), tr("Name"), tr("What it is"), tr("State")});
        sticks->setRootIsDecorated(false);
        sticks->setUniformRowHeights(true);
        sticks->setMinimumHeight(90);
        stickColumns = new Columns(sticks, 2, "usb-sticks");
        Busy::watch(sticks, {3});
        bl->addWidget(sticks, 1);
        auto *row = new QHBoxLayout;
        plugFile = new QPushButton(themed("document-open", QStyle::SP_FileIcon), tr("Plug in a file…"));
        plugFile->setToolTip(tr("A stick's image file, used as it is. Read-only: the file stays untouched, what the printer writes is forgotten when it is unplugged."));
        plugFolder = new QPushButton(themed("folder-open", QStyle::SP_DirIcon), tr("Plug in a folder…"));
        plugFolder->setToolTip(tr("The folder's files on a FAT32 stick made here (a file of 4 GiB or more cannot be on FAT32 and is left out). "
                                  "When the stick is unplugged or the printer switched off, what the printer wrote is copied back into the folder: "
                                  "new files, and changed ones where the folder's own did not change meanwhile - else the printer's is put beside it "
                                  "as \"NAME (from the printer)\". Nothing in the folder is ever deleted. Read-only: nothing is copied back."));
        blank = new QPushButton(themed("document-new", QStyle::SP_FileDialogNewFolder), tr("New blank stick…"));
        blank->setToolTip(tr("A new, empty FAT32 stick, kept in the printer's folder"));
        readOnly = new QCheckBox(tr("Read-only"));
        readOnly->setToolTip(tr("For the next stick plugged in: the file or folder is not changed by the printer"));
        unplug = new QPushButton(themed("media-eject", QStyle::SP_DialogCloseButton), tr("Unplug"));
        unplugTip = tr("The printer's Linux is asked to unmount the stick (through adb, where the printer has it), then it is taken out. A folder's stick is then copied back.");
        unplug->setToolTip(unplugTip);
        for (QPushButton *b : {plugFile, plugFolder, blank})
            b->setProperty("tip", b->toolTip());
        row->addWidget(plugFile);
        row->addWidget(plugFolder);
        row->addWidget(blank);
        row->addWidget(readOnly);
        row->addStretch(1);
        row->addWidget(unplug);
        bl->addLayout(row);
        outer->addWidget(box, 1);

        // this computer's own USB devices (host/core usbhost.rs): given to the printer for as long as it runs
        auto *pcBox = new QGroupBox(tr("This computer's USB devices"));
        auto *pl = new QVBoxLayout(pcBox);
        auto *truth = new QLabel(
#if defined(Q_OS_WIN)
            tr("A device goes to the printer only where Windows has the WinUSB driver on it (put there with Zadig, for that one device); with Windows' own driver it stays Windows'.")
#elif defined(Q_OS_MACOS)
            tr("macOS does not let go of storage, keyboards, mice and some cameras without root: those cannot be given to a printer.")
#else
            tr("A device goes to the printer only where you have permission on it; for one you have not, \"Allow access…\" asks for the administrator's password (your desktop's own dialog) and gives it.")
#endif
            + QLatin1Char(' ') + tr("While the printer has a device, this computer does not. A real device runs in real time, a slowed printer does not."));
        truth->setWordWrap(true);
        pl->addWidget(truth);
        pcs = new QTreeWidget;
        pcs->setHeaderLabels({tr("Device"), tr("Name"), tr("Where"), tr("State")});
        pcs->setRootIsDecorated(false);
        pcs->setMinimumHeight(130);
        // (the State is the long text here: why a device is not offered; the whole of it is in its tip)
        pcColumns = new Columns(pcs, 3, "usb-pc", 240);
        Busy::watch(pcs, {3});
        pl->addWidget(pcs, 1);
        auto *prow = new QHBoxLayout;
        pcPlug = new QPushButton(themed("list-add", QStyle::SP_ArrowRight), tr("Plug into the printer"));
        pcKeep = new QCheckBox(tr("Keep for every start"));
        pcKeep->setToolTip(tr("Not ticked: the device is this computer's again when the printer stops, and is not plugged in at the next start"));
        pcUnplug = new QPushButton(themed("media-eject", QStyle::SP_DialogCloseButton), tr("Give back"));
        auto *again = new QPushButton(themed("view-refresh", QStyle::SP_BrowserReload), tr("Look again"));
        // (Linux: a device that belongs to root given to this user, through the desktop's password dialog)
        pcAllow = new QPushButton(themed("dialog-password", QStyle::SP_DialogYesButton), tr("Allow access…"));
        pcAllowed = new QPushButton(tr("Always allowed…"));
        pcAllowed->setToolTip(tr("The devices \"Always for this device\" allowed, and Forget"));
        pcAllowed->hide();
#if !defined(Q_OS_LINUX)
        pcAllow->hide();
#endif
        prow->addWidget(pcPlug);
        prow->addWidget(pcAllow);
        prow->addWidget(pcKeep);
        prow->addStretch(1);
        prow->addWidget(pcAllowed);
        prow->addWidget(again);
        prow->addWidget(pcUnplug);
        pl->addLayout(prow);
        // why the marked device cannot be plugged in, and what to do about it: never a grey button without its reason
        pcWhy = new QLabel;
        pcWhy->setWordWrap(true);
        pcWhy->setTextInteractionFlags(Qt::TextSelectableByMouse);
        pcWhy->hide();
        pl->addWidget(pcWhy);
        outer->addWidget(pcBox, 2);
        connect(again, &QPushButton::clicked, this, [this] { fetchPc(); });
        connect(pcs, &QTreeWidget::itemSelectionChanged, this, [this] { enable(); });
        connect(pcPlug, &QPushButton::clicked, this, [this] {
            if (auto *it = pcs->currentItem()) {
                QJsonObject o;
                o["keep"] = pcKeep->isChecked();
                actPc("plug", "pc:" + it->data(0, Qt::UserRole).toString(), o);
            }
        });
        connect(pcAllow, &QPushButton::clicked, this, [this] { allow(); });
        connect(pcAllowed, &QPushButton::clicked, this, [this] {
            auto *d = new AllowedDialog(this, [this](const QString &said) {
                this->said->appendPlainText(said);
                fetchPc();
            });
            d->open();
        });
        connect(pcUnplug, &QPushButton::clicked, this, [this] {
            if (auto *it = pcs->currentItem())
                actPc("unplug", it->data(1, Qt::UserRole).toString(), QJsonObject());
        });

        said = new QPlainTextEdit;
        said->setReadOnly(true);
        said->setPlaceholderText(tr("What plugging in and unplugging did is said here."));
        said->setMaximumBlockCount(400);
        said->setMaximumHeight(110);
        outer->addWidget(said, 1);

        connect(plugFile, &QPushButton::clicked, this, [this] {
            const QString f = QFileDialog::getOpenFileName(this, tr("A USB stick's image"), QString(), tr("Disk images (*.img *.raw *.bin *.dd);;All files (*)"));
            if (!f.isEmpty())
                plug(f);
        });
        connect(plugFolder, &QPushButton::clicked, this, [this] {
            const QString f = QFileDialog::getExistingDirectory(this, tr("A folder to plug in as a USB stick"));
            if (!f.isEmpty())
                plug(f);
        });
        connect(blank, &QPushButton::clicked, this, [this] {
            bool ok = false;
            const QString size = QInputDialog::getItem(this, tr("New blank stick"), tr("Size of the new FAT32 stick:"), {"256M", "1G", "4G", "8G", "16G", "32G"}, 1, true, &ok);
            if (ok && !size.trimmed().isEmpty())
                act("new", size.trimmed(), QJsonObject());
        });
        connect(unplug, &QPushButton::clicked, this, [this] {
            if (auto *it = sticks->currentItem())
                act("unplug", it->data(0, Qt::UserRole).toString(), QJsonObject());
        });
        connect(sticks, &QTreeWidget::itemSelectionChanged, this, [this] { enable(); });
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { fetch(); });
        timer->start(3000);
        fetch();
        fetchPc();
    }

    void fetchSoon() { QTimer::singleShot(300, this, [this] { fetch(); fetchPc(); }); }

    // The hook for other things on the printer's USB socket (adapters and the units behind them,
    // this computer's own devices): a section of their own on this page, under the sticks and
    // above what was said. The section refreshes itself.
    void addSection(QWidget *section) { outer->insertWidget(outer->indexOf(said), section, 1); }

    // For the selftest (PrinterWindow::play): "usbplug PATH", "usbro on|off", "usbnew SIZE", "usbunplug SLOT",
    // "usbpc BUS.PORT", "usbscroll PIXELS", "usbsay"
    bool play(const QString &what, const QString &arg)
    {
        if (what == "usbplug")
            plug(arg);
        else if (what == "usbro")
            readOnly->setChecked(arg == "on");
        else if (what == "usbnew")
            act("new", arg, QJsonObject());
        else if (what == "usbunplug")
            act("unplug", arg, QJsonObject());
        else if (what == "usbpc")           // "usbpc BUS.PORT": plug that device of this computer in
            actPc("plug", "pc:" + arg, QJsonObject());
        else if (what == "usbscroll")       // the page scrolled down by so many pixels (a picture of its lower part)
            scroll->verticalScrollBar()->setValue(arg.toInt());
        else if (what == "usbwindow")       // "usbwindow WxH": the window resized (a picture of the lists when narrow)
            window()->resize(arg.section('x', 0, 0).toInt(), arg.section('x', 1, 1).toInt());
        else if (what == "usbmark")         // "usbmark BUS.PORT": that device of this computer marked in the list
            markDevice(arg);
        else if (what == "usballow") {      // "usballow BUS.PORT": marked, and "Allow access…" pressed (the dialog opens)
            markDevice(arg);
            allow();
        } else if (what == "usballowpress") // "usballowpress once|always|cancel": that button of the open dialog
            allowDialog ? allowDialog->press(arg) : void();
        else if (what == "usballowed")      // the "Always allowed…" dialog
            pcAllowed->click();
        else if (what == "usbsay")          // what the rows say now, on the standard output (the selftest reads it)
            for (int r = 0; r < sticks->topLevelItemCount(); r++) {
                auto *it = sticks->topLevelItem(r);
                printf("usb row: %s | %s | %s | %s\n", qPrintable(it->text(0)), qPrintable(it->text(1)), qPrintable(it->text(2)), qPrintable(it->text(3)));
                fflush(stdout);
            }
        else
            return false;
        return true;
    }

private:
    void markDevice(const QString &place)
    {
        for (int r = 0; r < pcs->topLevelItemCount(); r++)
            if (pcs->topLevelItem(r)->data(0, Qt::UserRole).toString() == place)
                pcs->setCurrentItem(pcs->topLevelItem(r));
    }

    // "Allow access…" for the marked device: the dialog says what would be run, and asks
    void allow()
    {
        auto *it = pcs->currentItem();
        if (!it || !it->data(2, Qt::UserRole + 1).toBool() || allowDialog)
            return;
        allowDialog = new AllowDialog("pc:" + it->data(0, Qt::UserRole).toString(), it->text(0), it->data(1, Qt::UserRole + 1).toString(), it->data(2, Qt::UserRole + 2).toString(), this,
                                      [this](const QString &said) {
                                          this->said->appendPlainText(said);
                                          fetchPc();
                                      });
        connect(allowDialog, &QObject::destroyed, this, [this] { enable(); });
        allowDialog->open();
        enable();
    }

    // Something being done to a stick: what its row says meanwhile, and whether the socket is held.
    struct Op {
        int n = 0;
        QString what;                  // plug | new | unplug
        QString slot;                  // known from the start (unplug) or told by the work
        QString name, kind;            // the row's other cells while the stick is in no list
        QString text;                  // the row's State
        int percent = -1;              // the share done; -1: no measure
        bool busy = true;              // the bar
        bool working = true;           // the work itself runs (the buttons wait for it)
        bool stays = false;            // said its last and stays until the stick is mounted or gone
    };

    // What the work tells goes from its thread to the page, if the page is still there.
    struct Relay {
        QPointer<UsbPage> page;
        int op;
    };
    static void told(const char *line, void *user)
    {
        auto *r = static_cast<Relay *>(user);
        const QJsonObject o = QJsonDocument::fromJson(QByteArray(line)).object();
        const QPointer<UsbPage> page = r->page;
        const int n = r->op;
        QMetaObject::invokeMethod(qApp, [page, n, o] {
            if (page)
                page->step(n, o);
        }, Qt::QueuedConnection);
    }

    Op *op(int n)
    {
        for (Op &o : ops)
            if (o.n == n)
                return &o;
        return nullptr;
    }
    Op *opOf(const QString &slot)
    {
        for (Op &o : ops)
            if (!slot.isEmpty() && o.slot == slot)
                return &o;
        return nullptr;
    }
    void drop(int n)
    {
        ops.removeIf([n](const Op &o) { return o.n == n; });
        rows();
    }
    bool working() const
    {
        return std::any_of(ops.begin(), ops.end(), [](const Op &o) { return o.working; });
    }

    static QString amount(double bytes)
    {
        return bytes >= 1024.0 * 1024 * 1024 ? tr("%1 GiB").arg(bytes / (1024.0 * 1024 * 1024), 0, 'f', 1) : tr("%1 MiB").arg(qMax(1.0, bytes / (1024.0 * 1024)), 0, 'f', 0);
    }

    void plug(const QString &path)
    {
        QJsonObject o;
        o["ro"] = readOnly->isChecked();
        act("plug", path, o);
    }

    // A stick plugged in, made or taken out: its row is there and says so before any work is done.
    void act(const QByteArray &what, const QString &a, const QJsonObject &options)
    {
        if (working())
            return;
        Op o;
        o.n = ++opCount;
        o.what = what;
        if (what == "unplug") {
            o.slot = a;
            for (const auto &v : last["sticks"].toArray())
                if (v.toObject()["slot"].toString() == a) {
                    o.name = v.toObject()["name"].toString();
                    o.kind = kindOf(v.toObject());
                }
            o.text = running ? tr("asking the printer to let go…") : tr("taking it out…");
        } else if (what == "new") {
            o.name = tr("(new)");
            o.kind = tr("A blank stick of %1").arg(a);
            o.text = tr("making the stick…");
        } else {
            const QFileInfo f(a);
            o.name = f.fileName();
            o.kind = f.isDir() ? tr("Folder %1").arg(a) : tr("File %1").arg(a);
            o.text = f.isDir() ? tr("reading the folder…") : tr("plugging in…");
        }
        ops << o;
        rows();
        said->appendPlainText(what == "unplug" ? tr("Unplugging %1…").arg(a) : what == "new" ? tr("A new blank stick of %1…").arg(a) : tr("Plugging in %1…").arg(a));
        QByteArray i = id.toUtf8(), pa = a.toUtf8(), oj = QJsonDocument(options).toJson(QJsonDocument::Compact);
        auto relay = std::make_shared<Relay>(Relay{this, o.n});
        auto turn = usbSocketTurn(id);
        const int n = o.n;
        async(this, [i, what, pa, oj, relay, turn] {
            QMutexLocker held(turn.get());
            return take(nvm_usb_do_steps_json(i.constData(), what.constData(), pa.constData(), oj.constData(), &UsbPage::told, relay.get()));
        }, [this, n](const QJsonObject &r) { done(n, r); });
    }

    // What the work is at (from its thread, by `told`): the row's State.
    void step(int n, const QJsonObject &e)
    {
        if (e.contains("say")) {
            said->appendPlainText(e["say"].toString());
            return;
        }
        Op *o = op(n);
        if (!o)
            return;
        if (!e["slot"].toString().isEmpty())
            o->slot = e["slot"].toString();
        const QString at = e["step"].toString();
        const double did = e["done"].toDouble(), total = e["total"].toDouble();
        o->percent = total > 0 ? int(did * 100 / total) : -1;
        if (at == "reading")
            o->text = tr("reading the folder… %n files", nullptr, e["files"].toInt());
        else if (at == "making")
            o->text = total > 0 ? tr("making the stick… %1 % of %2").arg(o->percent).arg(amount(total)) : tr("making the stick…");
        else if (at == "finishing")
            o->text = tr("writing the stick out…");
        else if (at == "plugging")
            o->text = tr("plugging in…");
        else if (at == "plugged" || at == "waiting")
            o->text = tr("waiting for the printer to see it…");
        else if (at == "remembered")
            o->text = tr("in the socket at the next start");
        else if (at == "mounting")
            o->text = tr("the printer is mounting it… (%1)").arg(e["disk"].toString());
        else if (at == "asking")
            o->text = tr("asking the printer to let go…");
        else if (at == "pulling")
            o->text = tr("pulling it out…");
        else if (at == "pulled")
            o->text = tr("pulled");
        else if (at == "checking")
            o->text = tr("pulled; checking the stick…");
        else if (at == "comparing") {
            const int written = e["written"].toInt();
            o->text = tr("looking for what the printer wrote…") + (total > 0 ? tr(" %1 % of %2").arg(o->percent).arg(amount(total)) : QString())
                      + (written ? tr(" (%n files copied back)", nullptr, written) : QString());
        }
        rows();
    }

    // The work has ended: a stick plugged into a running printer is then watched until its
    // Linux has mounted it; one taken out says what came back and goes; what failed says why.
    void done(int n, const QJsonObject &r)
    {
        Op *o = op(n);
        if (!o)
            return;
        o->working = false;
        o->percent = -1;
        const QJsonObject result = r["result"].toObject();
        if (!r["ok"].toBool()) {
            const QString why = r["error"].toString();
            said->appendPlainText(tr("Not done: %1").arg(why));
            o->busy = false;
            o->text = tr("not done: %1").arg(why.section('\n', 0, 0));
            QTimer::singleShot(20000, this, [this, n] { drop(n); });
        } else if (o->what == "unplug") {
            const QJsonObject back = result["copied_back"].toObject();
            o->busy = false;
            o->text = back.isEmpty() ? tr("taken out")
                      : back["read_only"].toBool() ? tr("taken out (read-only: nothing copied back)")
                      : back["consistent"].isBool() && !back["consistent"].toBool() ? tr("taken out - its file system is NOT consistent: nothing copied back (see below)")
                      : tr("taken out - copied back: %1 new, %2 changed").arg(back["copied"].toArray().size()).arg(back["replaced"].toArray().size())
                            + (back["conflicts"].toArray().isEmpty() ? QString() : tr(", %1 kept beside the folder's own").arg(back["conflicts"].toArray().size()));
            mounts.remove(o->slot);
            QTimer::singleShot(8000, this, [this, n] { drop(n); });
        } else {
            o->slot = result["slot"].toString();
            if (!running) {
                drop(n);
            } else {
                // plugged in: has the printer's Linux mounted it? (a K1C needs 3-4 s; said after 20 s if not)
                o->text = tr("waiting for the printer to see it…");
                QByteArray i = id.toUtf8(), slot = o->slot.toUtf8();
                auto relay = std::make_shared<Relay>(Relay{this, n});
                async(this, [i, slot, relay] { return take(nvm_usb_wait_json(i.constData(), slot.constData(), 20.0, &UsbPage::told, relay.get())); },
                      [this, n](const QJsonObject &w) { waited(n, w["end"].toObject()); });
            }
        }
        asking = false;
        rows();
        fetch();
        fetchPc();
    }

    void waited(int n, const QJsonObject &end)
    {
        Op *o = op(n);
        if (!o)
            return;
        const QString at = end["step"].toString();
        if (at == "mounted") {
            mounts[o->slot] = end;
            mountsAsked = true;
            said->appendPlainText(tr("%1: the printer has mounted it at %2 (%3 s after it was plugged in)").arg(o->slot, end["mount"].toString()).arg(end["waited"].toDouble(), 0, 'f', 1));
            drop(n);
        } else if (at == "not-mounted") {
            const QString seen = end["disk"].isString() ? tr("yes (as %1)").arg(end["disk"].toString()) : tr("no");
            o->busy = false;
            o->stays = true;
            o->text = tr("the printer has not mounted it yet - its kernel saw the stick: %1").arg(seen);
            said->appendPlainText(tr("%1: the printer has not mounted it after %2 s - its kernel saw the stick: %3. It is looked at again now and then.").arg(o->slot).arg(end["waited"].toDouble(), 0, 'f', 0).arg(seen));
            rows();
        } else {
            // not asked (no adb, or it did not answer): plugged in is all that is known
            if (!end["why"].toString().isEmpty())
                said->appendPlainText(tr("%1: plugged in; whether the printer mounted it is not known (%2)").arg(o->slot, end["why"].toString()));
            drop(n);
        }
    }

    // A device of this computer given to the printer or taken back: said on its row meanwhile.
    void actPc(const QByteArray &what, const QString &a, const QJsonObject &options)
    {
        if (pcWorking)
            return;
        pcWorking = true;
        pcKey = what == "plug" ? a.mid(3) : a;
        pcText = what == "plug" ? tr("plugging into the printer…") : tr("giving it back…");
        pcBusy = true;
        const int turnOf = ++pcCount;
        markPc();
        enable();
        said->appendPlainText(what == "unplug" ? tr("Giving back %1…").arg(a) : tr("Plugging in %1…").arg(a));
        QByteArray i = id.toUtf8(), pa = a.toUtf8(), oj = QJsonDocument(options).toJson(QJsonDocument::Compact);
        auto turn = usbSocketTurn(id);
        async(this, [i, what, pa, oj, turn] {
            QMutexLocker held(turn.get());
            return take(nvm_usb_do_json(i.constData(), what.constData(), pa.constData(), oj.constData()));
        }, [this, turnOf](const QJsonObject &r) {
            pcWorking = false;
            for (const auto &l : r["lines"].toArray())
                said->appendPlainText(l.toString());
            if (!r["ok"].toBool()) {
                said->appendPlainText(tr("Not done: %1").arg(r["error"].toString()));
                pcBusy = false;
                pcText = tr("not done: %1").arg(r["error"].toString().section('\n', 0, 0));
                markPc();
                QTimer::singleShot(20000, this, [this, turnOf] {
                    if (pcCount == turnOf && !pcWorking) {
                        pcKey.clear();
                        fetchPc();
                    }
                });
            } else {
                pcKey.clear();
            }
            enable();
            fetch();
            fetchPc();
        });
    }

    // the row of the device being worked on (by its place, or by its slot in the printer) says so
    void markPc()
    {
        for (int r = 0; r < pcs->topLevelItemCount(); r++) {
            auto *it = pcs->topLevelItem(r);
            const bool mine = !pcKey.isEmpty() && (it->data(0, Qt::UserRole).toString() == pcKey || it->data(1, Qt::UserRole).toString() == pcKey);
            if (mine) {
                it->setText(3, pcText);
                it->setToolTip(3, pcText);
            }
            Busy::set(it, 3, mine && pcBusy);
        }
        pcColumns->fit();
    }

    // This computer's devices: asked when the page is shown, after something was done, and by "Look again"
    // (not on the timer: Windows and macOS start an emulator for the answer).
    void fetchPc()
    {
        if (askingPc)
            return;
        askingPc = true;
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_usb_pc_json(i.constData())); }, [this](const QJsonObject &r) {
            askingPc = false;
            pcs->clear();
            const QString error = r["ok"].toBool() ? r["error"].toString() : r["error"].toString();
            if (!error.isEmpty())
                new QTreeWidgetItem(pcs, {QString(), QString(), QString(), error});
            for (const auto &v : r["devices"].toArray()) {
                const QJsonObject d = v.toObject();
                QStringList kinds;
                for (const auto &k : d["kinds"].toArray())
                    kinds << k.toString();
                const bool mine = d["slot"].isString();
                const bool allowable = d["allow"].toBool();
                const QString why = !d["refuse"].isNull() ? tr("not offered: %1").arg(d["refuse"].toString())
                                    : allowable ? tr("no permission on %1 - \"Allow access…\" gives it").arg(d["node"].toString())
                                    : !d["cannot"].isNull() ? tr("cannot be taken: %1").arg(d["cannot"].toString()) : QString();
                const QString state = d["plugged"].toBool() ? tr("in this printer (%1)%2").arg(d["slot"].toString(), d["keep"].toBool() ? tr(", kept") : QString())
                                      : mine ? tr("kept for the next start (%1)").arg(d["slot"].toString()) : why.isEmpty() ? tr("can be plugged in") : why;
                auto *it = new QTreeWidgetItem(pcs, {d["id"].toString(), d["name"].toString() + (kinds.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(kinds.join(", "))),
                                                     tr("bus %1 port %2, %3 Mb/s").arg(d["bus"].toInt()).arg(d["port"].toString(), d["speed"].toString()), state});
                it->setData(0, Qt::UserRole, d["at"].toString());
                it->setData(1, Qt::UserRole, d["slot"].toString());
                it->setData(2, Qt::UserRole, mine || why.isEmpty());
                it->setData(2, Qt::UserRole + 1, !mine && allowable);
                it->setData(2, Qt::UserRole + 2, d["node"].toString());
                it->setData(1, Qt::UserRole + 1, d["name"].toString());
                it->setData(3, Qt::UserRole, mine ? QString() : why);
                it->setData(3, Qt::UserRole + 1, mine || d["refuse"].isString() ? QString() : d["remedy"].toString());
                it->setToolTip(3, (mine || why.isEmpty() || d["cannot"].isNull() ? state : tr("cannot be taken: %1").arg(d["cannot"].toString()))
                                      + (d["remedy"].isNull() || mine ? QString() : QStringLiteral("\n") + tr("What to do: %1").arg(d["remedy"].toString())));
                for (int c : {0, 1, 2})
                    it->setToolTip(c, it->text(c));
                if (!mine && !why.isEmpty())
                    for (int c = 0; c < 4; c++)
                        it->setForeground(c, palette().color(QPalette::Disabled, QPalette::Text));
            }
            pcAllowed->setVisible(!r["allowed"].toArray().isEmpty());
            markPc();
            enable();
        });
    }

    void fetch()
    {
        if (asking || !window()->isVisible())
            return;
        asking = true;
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_usb_json(i.constData())); }, [this](const QJsonObject &r) {
            asking = false;
            if (!r["ok"].toBool()) {
                head->setText(r["error"].toString());
                return;
            }
            display(r);
        });
        if (running && ++rounds % 5 == 0)
            askMounts();
    }

    // Where the printer's Linux has the sticks mounted, asked through adb: at the first look,
    // when a stick came or went, and now and then.
    void askMounts()
    {
        if (askingMounts)
            return;
        askingMounts = true;
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_usb_mounts_json(i.constData())); }, [this](const QJsonObject &r) {
            askingMounts = false;
            mountsAsked = r["asked"].toBool();
            if (mountsAsked) {
                mounts.clear();
                const QJsonObject all = r["sticks"].toObject();
                for (const QString &slot : all.keys())
                    mounts[slot] = all[slot].toObject();
            }
            rows();
        });
    }

    void display(const QJsonObject &r)
    {
        hasSocket = !r["socket"].isNull();
        running = r["running"].toBool();
        head->setText(!hasSocket ? r["note"].toString()
                      : running ? tr("The printer is running: a stick plugged in now is seen by its firmware as one being put into its USB socket.")
                                : tr("The printer is off: sticks plugged in here are in its USB socket when it starts."));
        last = r;
        const QString now = QJsonDocument(r["sticks"].toArray()).toJson(QJsonDocument::Compact);
        if (!running) {
            mounts.clear();
            mountsAsked = false;
            mountsFor.clear();
        } else if (now != mountsFor || !mountsAsked) {
            if (now != mountsFor || rounds % 5 == 0)
                askMounts();
            mountsFor = now;
        }
        rows();
    }

    static QString kindOf(const QJsonObject &s)
    {
        return s["kind"].toString() == "folder" ? tr("Folder %1").arg(s["path"].toString()) : tr("File %1").arg(s["path"].toString());
    }

    // A stick's settled State: where it is, and what the printer's Linux made of it where that is known.
    QString settled(const QJsonObject &s) const
    {
        QString state;
        if (s["plugged"].isNull()) {
            state = tr("in the socket at the next start");
        } else if (!s["plugged"].toBool()) {
            state = tr("not in the printer (see the start's log)");
        } else {
            const QString slot = s["slot"].toString();
            const QJsonObject m = mounts.value(slot);
            state = m["mount"].isString() ? tr("in the printer - mounted at %1").arg(m["mount"].toString())
                    : m["disk"].isString() ? tr("in the printer - not mounted (its kernel has it as %1)").arg(m["disk"].toString())
                    : mountsAsked ? tr("in the printer - its kernel has not seen it") : tr("in the printer");
        }
        if (s["ro"].toBool())
            state += tr(", read-only");
        return state;
    }

    // The list as it is to be now: the printer's sticks, each with what is being done to it, and
    // rows for what is being plugged in and is in no list yet or was just taken out. Rows that
    // are there already are written over, so the marked row and the place stay.
    void rows()
    {
        struct Row {
            QString key, slot, name, kind, state, path;
            bool busy = false;
            int percent = -1;
        };
        QList<Row> want;
        QSet<QString> listed;
        for (const auto &v : last["sticks"].toArray()) {
            const QJsonObject s = v.toObject();
            const QString slot = s["slot"].toString();
            listed << slot;
            Row r{slot, slot, s["name"].toString(), kindOf(s), settled(s), s["path"].toString()};
            if (Op *o = opOf(slot)) {
                // (one that said the printer had not mounted it goes when the printer has, after all)
                if (o->stays && mounts.value(slot)["mount"].isString()) {
                    ops.removeIf([n = o->n](const Op &x) { return x.n == n; });
                } else {
                    r.state = o->text;
                    r.busy = o->busy;
                    r.percent = o->percent;
                }
            }
            want << r;
        }
        // (a stick that stayed unmounted and is gone from the list: nothing more to say of it)
        ops.removeIf([&](const Op &o) { return o.stays && !listed.contains(o.slot); });
        for (const Op &o : ops)
            if (!listed.contains(o.slot) || o.slot.isEmpty())
                want << Row{o.slot.isEmpty() ? QStringLiteral("op%1").arg(o.n) : o.slot, o.slot.isEmpty() ? QStringLiteral("…") : o.slot, o.name, o.kind, o.text, QString(), o.busy, o.percent};
        const QString chosen = sticks->currentItem() ? sticks->currentItem()->data(0, Qt::UserRole + 1).toString() : QString();
        bool same = sticks->topLevelItemCount() == want.size() && !want.isEmpty();
        for (int i = 0; same && i < want.size(); i++)
            same = sticks->topLevelItem(i)->data(0, Qt::UserRole + 1).toString() == want[i].key;
        if (!same) {
            sticks->clear();
            for (const Row &r : want) {
                auto *it = new QTreeWidgetItem(sticks);
                it->setData(0, Qt::UserRole + 1, r.key);
                if (r.key == chosen)
                    sticks->setCurrentItem(it);
            }
            if (want.isEmpty())
                new QTreeWidgetItem(sticks, {QString(), QString(), tr("No stick is plugged in"), QString()});
            else if (!sticks->currentItem())
                sticks->setCurrentItem(sticks->topLevelItem(sticks->topLevelItemCount() - 1));
        }
        for (int i = 0; i < want.size(); i++) {
            const Row &r = want[i];
            auto *it = sticks->topLevelItem(i);
            const QStringList cells{r.slot, r.name, r.kind, r.state};
            for (int c = 0; c < 4; c++)
                if (it->text(c) != cells[c]) {
                    it->setText(c, cells[c]);
                    it->setToolTip(c, c == 2 && !r.path.isEmpty() ? r.path : cells[c]);
                }
            // (the slot a button acts on: none while the row is of something not plugged in yet)
            it->setData(0, Qt::UserRole, listed.contains(r.slot) ? r.slot : QString());
            Busy::set(it, 3, r.busy, r.percent);
        }
        stickColumns->fit(!ops.isEmpty());
        enable();
    }

    void enable()
    {
        const bool held = working();
        for (QWidget *w : {static_cast<QWidget *>(plugFile), static_cast<QWidget *>(plugFolder), static_cast<QWidget *>(blank), static_cast<QWidget *>(readOnly)})
            w->setEnabled(hasSocket && !held);
        // (a stick that something is being done to is not taken out meanwhile; one that stayed unmounted may be)
        const QString marked = sticks->currentItem() ? sticks->currentItem()->data(0, Qt::UserRole).toString() : QString();
        Op *o = opOf(marked);
        unplug->setEnabled(!held && !marked.isEmpty() && (!o || o->stays));
        auto *pc = pcs->currentItem();
        const QString slot = pc ? pc->data(1, Qt::UserRole).toString() : QString();
        const bool device = pc && !pc->data(0, Qt::UserRole).toString().isEmpty();
        pcPlug->setEnabled(hasSocket && !pcWorking && device && slot.isEmpty() && pc->data(2, Qt::UserRole).toBool());
        pcUnplug->setEnabled(!pcWorking && !slot.isEmpty());
        // a button that cannot be pressed says why, on itself and in a line under the list
        QString why, remedy;
        if (!hasSocket)
            why = tr("This printer's board has no USB socket in the emulator.");
        else if (pcWorking)
            why = tr("A device is being plugged in or given back.");
        else if (!device)
            why = pcs->topLevelItemCount() ? tr("Mark a device in the list to plug it into the printer.") : QString();
        else if (!slot.isEmpty())
            why = tr("The marked device is this printer's already (%1): \"Give back\" returns it to this computer.").arg(slot);
        else if (pc->data(2, Qt::UserRole + 1).toBool())
            why = tr("The marked device cannot be plugged in: you have no permission on %1 (it belongs to root).").arg(pc->data(2, Qt::UserRole + 2).toString()) + QStringLiteral("\n")
                  + tr("What to do: \"Allow access…\" asks for the administrator's password (your desktop's own dialog) and gives it to you - this time, or always for this device.");
        else if (!pc->data(2, Qt::UserRole).toBool()) {
            why = tr("The marked device cannot be plugged in - %1.").arg(pc->data(3, Qt::UserRole).toString());
            remedy = pc->data(3, Qt::UserRole + 1).toString();
            if (!remedy.isEmpty())
                why += QStringLiteral("\n") + tr("What to do: %1").arg(remedy);
        }
        pcPlug->setToolTip(pcPlug->isEnabled() ? tr("Give the marked device to the printer: this computer does not have it until it is given back or the printer stops") : why);
        pcWhy->setText(pcPlug->isEnabled() ? QString() : why);
        pcWhy->setVisible(!pcPlug->isEnabled() && !why.isEmpty() && device);
        // "Allow access…": for a device that belongs to root and is not refused; says why not otherwise
        const bool allowable = pc && pc->data(2, Qt::UserRole + 1).toBool();
        pcAllow->setEnabled(allowable && !pcWorking && !allowDialog);
        pcAllow->setToolTip(pcAllow->isEnabled() ? tr("Give the marked device to you (it belongs to root) - your desktop asks for the administrator's password; what would be run is shown first")
                            : allowDialog ? tr("Its dialog is open.")
                            : pcWorking ? tr("A device is being plugged in or given back.")
                            : !device ? tr("Mark a device that says \"no permission\" to allow it.")
                            : !pc->data(1, Qt::UserRole).toString().isEmpty() || pc->data(2, Qt::UserRole).toBool() ? tr("You may use the marked device already: nothing to allow.")
                            : tr("The marked device is not offered at all (%1): allowing it would not change that.").arg(pc->data(3, Qt::UserRole).toString().remove(QStringLiteral("not offered: "))));
        pcUnplug->setToolTip(pcUnplug->isEnabled() ? tr("Take the marked device out of the printer: it is this computer's again")
                             : tr("For a device that is in this printer: mark it in the list"));
        // the sticks' buttons likewise
        const QString held1 = !hasSocket ? tr("This printer's board has no USB socket in the emulator.") : held ? tr("Waits until the stick that is being worked on is done.") : QString();
        unplug->setToolTip(unplug->isEnabled() ? unplugTip : !held1.isEmpty() ? held1 : marked.isEmpty() ? tr("Mark a stick in the list to unplug it.") : tr("The marked stick is being worked on."));
        for (QPushButton *b : {plugFile, plugFolder, blank})
            b->setToolTip(b->isEnabled() || held1.isEmpty() ? b->property("tip").toString() : held1);
    }

    QString id;
    QJsonObject last;                      // the printer's sticks as last listed
    QList<Op> ops;
    int opCount = 0, rounds = 0, pcCount = 0;
    QHash<QString, QJsonObject> mounts;    // by slot: {"disk", "mount"} as the printer's Linux has it
    QString mountsFor, pcKey, pcText, unplugTip;
    QLabel *pcWhy;
    Columns *stickColumns, *pcColumns;
    QScrollArea *scroll;
    QLabel *head;
    QTreeWidget *sticks;
    QPushButton *plugFile, *plugFolder, *blank, *unplug;
    QCheckBox *readOnly;
    QPlainTextEdit *said;
    QTimer *timer;
    QVBoxLayout *outer;
    QTreeWidget *pcs;
    QPushButton *pcPlug, *pcUnplug, *pcAllow, *pcAllowed;
    QPointer<AllowDialog> allowDialog;
    QCheckBox *pcKeep;
    bool asking = false, hasSocket = false, askingPc = false, running = false;
    bool askingMounts = false, mountsAsked = false, pcWorking = false, pcBusy = false;
};
