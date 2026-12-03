// The USB page's second part (host/core attach.rs): adapters a user plugs into the printer's USB
// socket (USB to RS-485 ...), the bus each gives and the filament units on it - on any printer -
// with what the printer's Linux made of each adapter (the device to open). A unit's own controls
// (slots, spools, faults) are where the built-in boxes' are: "At the printer".
//
// As the sticks above it (usb.h): the work is never on the window's thread, a row is there the
// moment something is asked for and says what is being done, and an adapter plugged into a
// running printer says "waiting for the printer to see it…" until its Linux has made a device.
#pragma once
#include "widgets.h"
#include "usb.h"

class AttachSection : public QGroupBox
{
public:
    explicit AttachSection(const QString &printer, QWidget *parent = nullptr) : QGroupBox(tr("Adapters and units"), parent), id(printer)
    {
        auto *bl = new QVBoxLayout(this);
        head = new QLabel;
        head->setWordWrap(true);
        bl->addWidget(head);
        tree = new QTreeWidget;
        tree->setHeaderLabels({tr("Name"), tr("What it is"), tr("The printer sees"), tr("State")});
        tree->setUniformRowHeights(true);
        columns = new Columns(tree, 1, "usb-attach");
        Busy::watch(tree, {2, 3});
        bl->addWidget(tree, 1);
        auto *row = new QHBoxLayout;
        addAdapter = new QPushButton(themed("list-add", QStyle::SP_FileDialogNewFolder), tr("Add adapter…"));
        addAdapter->setToolTip(tr("Plug an adapter into the printer's USB socket: the printer gets the hardware, the program on it that speaks to the bus is yours"));
        addUnit = new QPushButton(themed("list-add", QStyle::SP_FileDialogNewFolder), tr("Plug in a unit…"));
        addUnit->setToolTip(tr("A filament unit on the chosen adapter's bus"));
        remove = new QPushButton(themed("list-remove", QStyle::SP_DialogCloseButton), tr("Remove"));
        remove->setToolTip(tr("Take the chosen adapter (with its units) or unit away"));
        row->addWidget(addAdapter);
        row->addWidget(addUnit);
        row->addStretch(1);
        row->addWidget(remove);
        bl->addLayout(row);
        said = new QLabel;
        said->setWordWrap(true);
        said->setTextInteractionFlags(Qt::TextSelectableByMouse);
        bl->addWidget(said);

        connect(addAdapter, &QPushButton::clicked, this, [this] { askAdapter(); });
        connect(addUnit, &QPushButton::clicked, this, [this] { askUnit(); });
        connect(remove, &QPushButton::clicked, this, [this] {
            if (auto *it = tree->currentItem())
                act("detach", it->data(0, Qt::UserRole).toString());
        });
        connect(tree, &QTreeWidget::itemSelectionChanged, this, [this] { enable(); });
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { fetch(false); });
        timer->start(3000);
        QTimer::singleShot(200, this, [this] { fetch(true); });
    }

    // For the selftest (PrinterWindow::play): "attach usb-rs485 chip=ch340", "attach cfs to=rs485a", "detach NAME"
    bool play(const QString &what, const QString &arg)
    {
        if (what == "attach")
            act(arg.section(' ', 0, 0).toUtf8(), arg.section(' ', 1));
        else if (what == "detach")
            act("detach", arg);
        else
            return false;
        return true;
    }

private:
    void askAdapter()
    {
        const QJsonObject adapters = catalogue["adapters"].toObject(), chips = catalogue["chips"].toObject();
        const QJsonArray has = kernel["drivers"].toArray();
        const bool unknown = kernel["unknown"].toBool();
        QDialog d(this);
        d.setWindowTitle(tr("Add adapter"));
        auto *f = new QFormLayout(&d);
        auto *kind = new QComboBox;
        for (const QString &k : adapters.keys())
            kind->addItem(adapters[k].toObject()["name"].toString(), k);
        auto *chip = new QComboBox;
        auto *why = new QLabel;
        why->setWordWrap(true);
        auto fill = [&] {
            chip->clear();
            for (const auto &c : adapters[kind->currentData().toString()].toObject()["chips"].toArray()) {
                const QJsonObject o = chips[c.toString()].toObject();
                const bool driven = unknown || has.contains(o["driver"]);
                chip->addItem(driven ? tr("%1 (%2)").arg(o["name"].toString(), o["usb"].toString())
                                     : tr("%1 - no driver in this printer's kernel").arg(o["name"].toString()), c.toString());
                chip->setItemData(chip->count() - 1, driven, Qt::UserRole + 1);
            }
            // the chips this kernel drives first
            for (int i = 0; i < chip->count(); i++)
                if (chip->itemData(i, Qt::UserRole + 1).toBool()) {
                    chip->setCurrentIndex(i);
                    break;
                }
        };
        fill();
        connect(kind, &QComboBox::currentIndexChanged, &d, fill);
        auto *force = new QCheckBox(tr("Plug it in although the kernel has no driver for it"));
        auto note = [&] {
            const bool driven = chip->currentData(Qt::UserRole + 1).toBool();
            force->setVisible(!driven);
            why->setText(unknown ? tr("Which drivers this printer's kernel has is not known here.")
                         : tr("This printer's kernel (%1) has drivers for: %2.").arg(kernel["kernel"].toString(), QJsonDocument(has).toVariant().toStringList().join(", ")));
        };
        connect(chip, &QComboBox::currentIndexChanged, &d, note);
        note();
        auto *name = new QLineEdit;
        name->setPlaceholderText(tr("(named for you: rs485a ...)"));
        f->addRow(tr("Adapter"), kind);
        f->addRow(tr("Its chip"), chip);
        f->addRow(why);
        f->addRow(force);
        f->addRow(tr("Name"), name);
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        f->addRow(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() != QDialog::Accepted)
            return;
        QString words = "chip=" + chip->currentData().toString();
        if (!name->text().trimmed().isEmpty())
            words += " name=" + name->text().trimmed();
        if (force->isVisible() && force->isChecked())
            words += " force";
        act(kind->currentData().toString().toUtf8(), words);
    }

    void askUnit()
    {
        const QString bus = busOf(tree->currentItem());
        if (bus.isEmpty())
            return;
        const QJsonObject units = catalogue["units"].toObject();
        QDialog d(this);
        d.setWindowTitle(tr("Plug in a unit on %1").arg(bus));
        auto *f = new QFormLayout(&d);
        auto *unit = new QComboBox;
        for (const QString &k : units.keys())
            unit->addItem(units[k].toObject()["name"].toString(), k);
        auto *kind = new QComboBox;
        kind->addItem(tr("Our model of it (now)"), "model");
        kind->addItem(tr("Its own program in an emulated chip (from the next start)"), "firmware");
        auto *slotsEdit = new QLineEdit;
        slotsEdit->setPlaceholderText("A=pla/FF0000/80,B=petg/00C853,C=unknown,D=none");
        slotsEdit->setToolTip(tr("What is in the slots, where it is not four spools of PLA: SLOT=MATERIAL/COLOUR/PERCENT, unknown (a spool without a tag) or none"));
        f->addRow(tr("Unit"), unit);
        f->addRow(tr("Emulated as"), kind);
        f->addRow(tr("Slots"), slotsEdit);
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        f->addRow(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() != QDialog::Accepted)
            return;
        QString words = "to=" + bus + " kind=" + kind->currentData().toString();
        if (!slotsEdit->text().trimmed().isEmpty())
            words += " slots=" + slotsEdit->text().remove(' ');
        act(unit->currentData().toString().toUtf8(), words);
    }

    // the adapter a row belongs to (its own name, or its parent's)
    QString busOf(QTreeWidgetItem *it) const
    {
        if (!it)
            return QString();
        return (it->parent() ? it->parent() : it)->data(0, Qt::UserRole).toString();
    }

    // The word of `words` after KEY= ("to=rs485a")
    static QString word(const QString &words, const QString &key)
    {
        for (const QString &w : words.split(' ', Qt::SkipEmptyParts))
            if (w.startsWith(key + '='))
                return w.mid(key.size() + 1);
        return QString();
    }

    // An adapter or unit plugged in or taken away: its row says so before any work is done.
    void act(const QByteArray &what, const QString &words)
    {
        if (busy)
            return;
        busy = true;
        opWhat = what;
        opWords = words;
        opFailed = false;
        const bool unit = what != "detach" && !catalogue["adapters"].toObject().contains(QString::fromUtf8(what));
        opText = what == "detach" ? tr("taking it out…")
                 : unit && running ? tr("plugging in… (its adapter is pulled and put back)") : tr("plugging in…");
        const int turnOf = ++opCount;
        said->setText(QString());
        redraw();
        QByteArray i = id.toUtf8(), w = words.toUtf8();
        auto turn = usbSocketTurn(id);
        async(this, [i, what, w, turn] {
            QMutexLocker held(turn.get());
            return take(nvm_attach_do_json(i.constData(), what.constData(), w.constData()));
        }, [this, turnOf](const QJsonObject &r) {
            busy = false;
            QStringList lines;
            for (const auto &l : r["lines"].toArray())
                lines << l.toString();
            if (!r["ok"].toBool()) {
                lines << tr("Not done: %1").arg(r["error"].toString());
                // on its row too, for a while
                opFailed = true;
                opText = tr("not done: %1").arg(r["error"].toString().section('\n', 0, 0));
                QTimer::singleShot(20000, this, [this, turnOf] {
                    if (opCount == turnOf && !busy) {
                        opWhat.clear();
                        redraw();
                    }
                });
            } else {
                opWhat.clear();
                // the printer's Linux needs a moment to make its device of a cable just plugged in
                // (an adapter is pulled and put back for a unit too): looked at every second
                // until it has, 20 s at most
                // (what was last heard of the adapters is from before: not shown again)
                nodes.clear();
                last = QJsonObject();
                watching = true;
                watchClock.start();
            }
            said->setText(lines.join("\n"));
            asking = false;
            redraw();
            fetch(true);
        });
    }

    void fetch(bool askPrinter)
    {
        if (asking || !window()->isVisible())
            return;
        // what the printer's Linux sees is asked through adb: only now and then
        if (!askPrinter && ++rounds % 5 == 0)
            askPrinter = true;
        asking = true;
        QByteArray i = id.toUtf8();
        async(this, [i, askPrinter] { return take(nvm_attach_json(i.constData(), askPrinter ? 1 : 0)); }, [this, askPrinter](const QJsonObject &r) {
            asking = false;
            if (!r["ok"].toBool()) {
                head->setText(r["error"].toString());
                return;
            }
            display(r, askPrinter);
            if (watching)
                QTimer::singleShot(1000, this, [this] { fetch(true); });
        });
    }

    void redraw()
    {
        shown.clear();
        if (!last.isEmpty())
            display(last, false);
        else
            enable();
    }

    void display(const QJsonObject &r, bool asked)
    {
        last = r;
        catalogue = r["catalogue"].toObject();
        kernel = r["kernel"].toObject();
        hasSocket = !r["socket"].isNull();
        running = r["running"].toBool();
        head->setText(!hasSocket ? r["note"].toString()
                      : tr("Hardware this printer was never sold with: an adapter in its USB socket, and filament units on the adapter's bus. "
                           "The printer gets the hardware only; its kernel: %1.").arg(kernel["kernel"].toString()));
        for (const auto &v : r["adapters"].toArray()) {
            const QJsonObject a = v.toObject();
            if (asked || !nodes.contains(a["name"].toString()) || !a["plugged"].toBool())
                nodes[a["name"].toString()] = !a["plugged"].toBool() ? QString() : !a["node"].toString().isEmpty() ? a["node"].toString() : a["node_note"].toString();
        }
        // an adapter just plugged in is waited for until the printer's Linux has made its device, or 20 s
        if (watching) {
            bool waiting = false;
            for (const auto &v : r["adapters"].toArray())
                waiting = waiting || (v.toObject()["plugged"].toBool() && !nodes.value(v.toObject()["name"].toString()).startsWith('/'));
            if (!waiting || !running || watchClock.elapsed() > 20000)
                watching = false;
        }
        const QString shownNow = QJsonDocument(r["adapters"].toArray()).toJson(QJsonDocument::Compact) + QStringList(nodes.values()).join('|')
                                 + QStringLiteral("|%1|%2|%3|%4").arg(QString::fromUtf8(opWhat), opWords, opText).arg(watching);
        if (shownNow == shown) {
            enable();
            return;
        }
        shown = shownNow;
        const QString chosen = tree->currentItem() ? tree->currentItem()->data(0, Qt::UserRole).toString() : QString();
        tree->clear();
        for (const auto &v : r["adapters"].toArray()) {
            const QJsonObject a = v.toObject(), line = a["line"].toObject();
            const QString name = a["name"].toString();
            QString what = tr("%1 adapter, %2 (USB %3, Linux's %4)").arg(a["type"].toString(), a["chip_name"].toString(), a["usb"].toString(), a["driver"].toString());
            if (a["driven"].isBool() && !a["driven"].toBool())
                what += tr(" - no driver in this kernel");
            QString state = a["plugged"].isNull() ? tr("in the socket at the next start") : a["plugged"].toBool() ? tr("plugged in") : tr("from the next start");
            if (!line.isEmpty())
                state += tr("; %1 bytes out, %2 in").arg(line["to_line"].toVariant().toLongLong()).arg(line["from_line"].toVariant().toLongLong());
            // (a device's name as it is; anything else - "not seen yet", "no driver took it" - short, whole in the tip)
            const QString node = nodes.value(name);
            const bool awaited = watching && a["plugged"].toBool() && !node.startsWith('/');
            auto *it = new QTreeWidgetItem(tree, {name, what, awaited ? tr("waiting for the printer to see it…") : node.startsWith('/') || node.isEmpty() ? node : tr("no device (see the tip)"), state});
            it->setData(0, Qt::UserRole, name);
            it->setToolTip(0, name);
            it->setToolTip(2, node);
            it->setToolTip(1, what);
            it->setToolTip(3, state + "\n" + tr("Every byte on the line: %1").arg(a["tap"].toString()));
            Busy::set(it, 2, awaited);
            mark(it, name);
            for (const auto &uv : a["units"].toArray()) {
                const QJsonObject u = uv.toObject();
                QString uw = tr("%1 as %2, box %3 (At the printer: %4)").arg(u["type"].toString(), u["kind"].toString() == "firmware" ? tr("its own program") : tr("our model"))
                                 .arg(u["number"].toInt()).arg(u["control"].toString());
                if (!u["filament_path"].toBool())
                    uw += tr("; filament path: none");
                auto *ui = new QTreeWidgetItem(it, {u["name"].toString(), uw, QString(),
                                                    u["kind"].toString() == "firmware" ? (u["running"].toBool() ? tr("running") : tr("from the next start")) : QString()});
                ui->setData(0, Qt::UserRole, u["name"].toString());
                ui->setToolTip(1, uw);
                mark(ui, u["name"].toString());
                if (!u["console"].toString().isEmpty())
                    ui->setToolTip(1, uw + "\n" + tr("Its console: %1").arg(u["console"].toString()));
                if (u["name"].toString() == chosen)
                    tree->setCurrentItem(ui);
            }
            // a unit being plugged in on this adapter's bus: its row, before it is in any list
            if (!opWhat.isEmpty() && opWhat != "detach" && word(opWords, "to") == name) {
                auto *ui = new QTreeWidgetItem(it, {word(opWords, "name").isEmpty() ? QStringLiteral("…") : word(opWords, "name"), QString::fromUtf8(opWhat), QString(), opText});
                ui->setToolTip(3, opText);
                Busy::set(ui, 3, !opFailed);
            }
            it->setExpanded(true);
            if (name == chosen)
                tree->setCurrentItem(it);
        }
        // an adapter being plugged in: its row, before it is in any list
        if (!opWhat.isEmpty() && opWhat != "detach" && word(opWords, "to").isEmpty()) {
            const QString kind = catalogue["adapters"].toObject()[QString::fromUtf8(opWhat)].toObject()["name"].toString();
            auto *it = new QTreeWidgetItem(tree, {word(opWords, "name").isEmpty() ? QStringLiteral("…") : word(opWords, "name"), kind.isEmpty() ? QString::fromUtf8(opWhat) : kind, QString(), opText});
            it->setToolTip(3, opText);
            Busy::set(it, 3, !opFailed);
        }
        if (!tree->topLevelItemCount())
            new QTreeWidgetItem(tree, {QString(), tr("No adapter is plugged in"), QString(), QString()});
        else if (!tree->currentItem())
            tree->setCurrentItem(tree->topLevelItem(0));
        columns->fit();
        enable();
    }

    // the row that is being taken away says so
    void mark(QTreeWidgetItem *it, const QString &name)
    {
        if (opWhat != "detach" || opWords.section(' ', 0, 0) != name)
            return;
        it->setText(3, opText);
        it->setToolTip(3, opText);
        Busy::set(it, 3, !opFailed);
    }

    void enable()
    {
        auto *it = tree->currentItem();
        const bool named = it && !it->data(0, Qt::UserRole).toString().isEmpty();
        addAdapter->setEnabled(hasSocket && !busy && !catalogue.isEmpty());
        addUnit->setEnabled(!busy && named);
        remove->setEnabled(!busy && named);
        // a button that cannot be pressed says why
        const QString waits = tr("Waits until what is being plugged in or taken out is done.");
        addAdapter->setToolTip(addAdapter->isEnabled() ? tr("Plug an adapter into the printer's USB socket: the printer gets the hardware, the program on it that speaks to the bus is yours")
                               : !hasSocket ? tr("This printer's board has no USB socket in the emulator.")
                               : busy ? waits : tr("The list of adapters has not been read yet."));
        addUnit->setToolTip(addUnit->isEnabled() ? tr("A filament unit on the chosen adapter's bus") : busy ? waits : tr("Mark an adapter in the list to plug a unit in on its bus."));
        remove->setToolTip(remove->isEnabled() ? tr("Take the chosen adapter (with its units) or unit away") : busy ? waits : tr("Mark an adapter or a unit in the list to take it away."));
    }

    QString id, shown, opWords, opText;
    QByteArray opWhat;                 // what is being done now (or failed a moment ago), for its row
    QJsonObject catalogue, kernel, last;
    Columns *columns;
    QElapsedTimer watchClock;
    int opCount = 0;
    bool running = false, watching = false, opFailed = false;
    QMap<QString, QString> nodes;
    QLabel *head, *said;
    QTreeWidget *tree;
    QPushButton *addAdapter, *addUnit, *remove;
    QTimer *timer;
    int rounds = 0;
    bool hasSocket = false, busy = false, asking = false;
};
