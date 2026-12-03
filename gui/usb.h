// The printer window's USB page (host/core usb.rs): the sticks in the printer's USB socket - an
// image file, a folder of this computer made into a FAT32 stick, a new blank one - plugged in
// and taken out while the printer runs or for its next start, and what came back into a folder
// when its stick was taken out.
#pragma once
#include "widgets.h"

class UsbPage : public QWidget
{
public:
    explicit UsbPage(const QString &printer, QWidget *parent = nullptr) : QWidget(parent), id(printer)
    {
        // (three lists and what was said: more than a small window holds, so the page scrolls)
        auto *whole = new QVBoxLayout(this);
        whole->setContentsMargins(0, 0, 0, 0);
        auto *scroll = new QScrollArea;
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
        sticks->header()->setSectionResizeMode(2, QHeaderView::Stretch);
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
        unplug->setToolTip(tr("The printer's Linux is asked to unmount the stick (through adb, where the printer has it), then it is taken out. A folder's stick is then copied back."));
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
            tr("A device goes to the printer only where you have permission on it; for one you have not, the udev rule that gives it is shown. Nothing here asks for root.")
#endif
            + QLatin1Char(' ') + tr("While the printer has a device, this computer does not. A real device runs in real time, a slowed printer does not."));
        truth->setWordWrap(true);
        pl->addWidget(truth);
        pcs = new QTreeWidget;
        pcs->setHeaderLabels({tr("Device"), tr("Name"), tr("Where"), tr("State")});
        pcs->setRootIsDecorated(false);
        pcs->header()->setStretchLastSection(true);
        pcs->setMinimumHeight(130);
        pcs->setTextElideMode(Qt::ElideRight);
        pl->addWidget(pcs, 1);
        auto *prow = new QHBoxLayout;
        pcPlug = new QPushButton(themed("list-add", QStyle::SP_ArrowRight), tr("Plug into the printer"));
        pcKeep = new QCheckBox(tr("Keep for every start"));
        pcKeep->setToolTip(tr("Not ticked: the device is this computer's again when the printer stops, and is not plugged in at the next start"));
        pcUnplug = new QPushButton(themed("media-eject", QStyle::SP_DialogCloseButton), tr("Give back"));
        auto *again = new QPushButton(themed("view-refresh", QStyle::SP_BrowserReload), tr("Look again"));
        prow->addWidget(pcPlug);
        prow->addWidget(pcKeep);
        prow->addStretch(1);
        prow->addWidget(again);
        prow->addWidget(pcUnplug);
        pl->addLayout(prow);
        outer->addWidget(pcBox, 2);
        connect(again, &QPushButton::clicked, this, [this] { fetchPc(); });
        connect(pcs, &QTreeWidget::itemSelectionChanged, this, [this] { enable(); });
        connect(pcPlug, &QPushButton::clicked, this, [this] {
            if (auto *it = pcs->currentItem()) {
                QJsonObject o;
                o["keep"] = pcKeep->isChecked();
                act("plug", "pc:" + it->data(0, Qt::UserRole).toString(), o);
            }
        });
        connect(pcUnplug, &QPushButton::clicked, this, [this] {
            if (auto *it = pcs->currentItem())
                act("unplug", it->data(1, Qt::UserRole).toString(), QJsonObject());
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

    // For the selftest (PrinterWindow::play): "usbplug PATH", "usbro on|off", "usbnew SIZE", "usbunplug SLOT"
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
            act("plug", "pc:" + arg, QJsonObject());
        else
            return false;
        return true;
    }

private:
    void plug(const QString &path)
    {
        QJsonObject o;
        o["ro"] = readOnly->isChecked();
        act("plug", path, o);
    }

    void act(const QByteArray &what, const QString &a, const QJsonObject &options)
    {
        if (busy)
            return;
        busy = true;
        enable();
        said->appendPlainText(what == "unplug" ? tr("Unplugging %1…").arg(a) : what == "new" ? tr("A new blank stick of %1…").arg(a) : tr("Plugging in %1…").arg(a));
        QByteArray i = id.toUtf8(), pa = a.toUtf8(), o = QJsonDocument(options).toJson(QJsonDocument::Compact);
        async(this, [i, what, pa, o] { return take(nvm_usb_do_json(i.constData(), what.constData(), pa.constData(), o.constData())); }, [this](const QJsonObject &r) {
            busy = false;
            for (const auto &l : r["lines"].toArray())
                said->appendPlainText(l.toString());
            if (!r["ok"].toBool())
                said->appendPlainText(tr("Not done: %1").arg(r["error"].toString()));
            asking = false;
            fetch();
            fetchPc();
        });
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
                const QString why = !d["refuse"].isNull() ? tr("not offered: %1").arg(d["refuse"].toString()) : !d["cannot"].isNull() ? tr("cannot be taken: %1").arg(d["cannot"].toString()) : QString();
                const QString state = d["plugged"].toBool() ? tr("in this printer (%1)%2").arg(d["slot"].toString(), d["keep"].toBool() ? tr(", kept") : QString())
                                      : mine ? tr("kept for the next start (%1)").arg(d["slot"].toString()) : why.isEmpty() ? tr("can be plugged in") : why;
                auto *it = new QTreeWidgetItem(pcs, {d["id"].toString(), d["name"].toString() + (kinds.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(kinds.join(", "))),
                                                     tr("bus %1 port %2, %3 Mb/s").arg(d["bus"].toInt()).arg(d["port"].toString(), d["speed"].toString()), state});
                it->setData(0, Qt::UserRole, d["at"].toString());
                it->setData(1, Qt::UserRole, d["slot"].toString());
                it->setData(2, Qt::UserRole, mine || why.isEmpty());
                it->setToolTip(3, state + (d["remedy"].isNull() ? QString() : QStringLiteral("\n") + d["remedy"].toString()));
                if (!mine && !why.isEmpty())
                    for (int c = 0; c < 4; c++)
                        it->setForeground(c, palette().color(QPalette::Disabled, QPalette::Text));
            }
            for (int c : {0, 1, 2})
                pcs->resizeColumnToContents(c);
            enable();
        });
    }

    void fetch()
    {
        if (asking || busy || !window()->isVisible())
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
    }

    void display(const QJsonObject &r)
    {
        hasSocket = !r["socket"].isNull();
        const bool running = r["running"].toBool();
        head->setText(!hasSocket ? r["note"].toString()
                      : running ? tr("The printer is running: a stick plugged in now is seen by its firmware as one being put into its USB socket.")
                                : tr("The printer is off: sticks plugged in here are in its USB socket when it starts."));
        const QString chosen = sticks->currentItem() ? sticks->currentItem()->data(0, Qt::UserRole).toString() : QString();
        const QString shownNow = QJsonDocument(r["sticks"].toArray()).toJson(QJsonDocument::Compact);
        if (shownNow != shown) {
            shown = shownNow;
            sticks->clear();
            for (const auto &v : r["sticks"].toArray()) {
                const QJsonObject s = v.toObject();
                QString state = s["plugged"].isNull() ? tr("in the socket at the next start") : s["plugged"].toBool() ? tr("in the printer") : tr("not in the printer (see the start's log)");
                if (s["ro"].toBool())
                    state += tr(", read-only");
                const QString kind = s["kind"].toString() == "folder" ? tr("Folder %1").arg(s["path"].toString()) : tr("File %1").arg(s["path"].toString());
                auto *it = new QTreeWidgetItem(sticks, {s["slot"].toString(), s["name"].toString(), kind, state});
                it->setData(0, Qt::UserRole, s["slot"].toString());
                it->setToolTip(2, s["path"].toString());
                if (s["slot"].toString() == chosen)
                    sticks->setCurrentItem(it);
            }
            if (!sticks->topLevelItemCount())
                new QTreeWidgetItem(sticks, {QString(), QString(), tr("No stick is plugged in"), QString()});
            else if (!sticks->currentItem())
                sticks->setCurrentItem(sticks->topLevelItem(0));
            for (int c : {0, 1, 3})
                sticks->resizeColumnToContents(c);
        }
        enable();
    }

    void enable()
    {
        for (QWidget *w : {static_cast<QWidget *>(plugFile), static_cast<QWidget *>(plugFolder), static_cast<QWidget *>(blank), static_cast<QWidget *>(readOnly)})
            w->setEnabled(hasSocket && !busy);
        unplug->setEnabled(!busy && sticks->currentItem() && !sticks->currentItem()->data(0, Qt::UserRole).toString().isEmpty());
        auto *pc = pcs->currentItem();
        const QString slot = pc ? pc->data(1, Qt::UserRole).toString() : QString();
        pcPlug->setEnabled(hasSocket && !busy && pc && slot.isEmpty() && pc->data(2, Qt::UserRole).toBool() && !pc->data(0, Qt::UserRole).toString().isEmpty());
        pcUnplug->setEnabled(!busy && !slot.isEmpty());
    }

    QString id, shown;
    QLabel *head;
    QTreeWidget *sticks;
    QPushButton *plugFile, *plugFolder, *blank, *unplug;
    QCheckBox *readOnly;
    QPlainTextEdit *said;
    QTimer *timer;
    QVBoxLayout *outer;
    QTreeWidget *pcs;
    QPushButton *pcPlug, *pcUnplug;
    QCheckBox *pcKeep;
    bool asking = false, busy = false, hasSocket = false, askingPc = false;
};
