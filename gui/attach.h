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
        addProbe = new QPushButton(themed("list-add", QStyle::SP_FileDialogNewFolder), tr("Fit a probe…"));
        addProbe->setToolTip(tr("A bed probe on the tool head (BLTouch, CR-Touch, inductive, Tap), wired to the printer's pins: from the next start"));
        row->addWidget(addAdapter);
        row->addWidget(addUnit);
        row->addWidget(addProbe);
        addCamera = new QPushButton(themed("camera-web", QStyle::SP_DesktopIcon), tr("Add a camera…"));
        row->addWidget(addCamera);
        row->addStretch(1);
        row->addWidget(remove);
        bl->addLayout(row);
        said = new QLabel;
        said->setWordWrap(true);
        said->setTextInteractionFlags(Qt::TextSelectableByMouse);
        bl->addWidget(said);

        connect(addAdapter, &QPushButton::clicked, this, [this] { askAdapter(); });
        connect(addUnit, &QPushButton::clicked, this, [this] { askUnit(); });
        connect(addProbe, &QPushButton::clicked, this, [this] { askProbe(); });
        connect(addCamera, &QPushButton::clicked, this, [this] { askCamera(); });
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
        // this printer's own ports that can be a bus (the U1's CAN connector), not yet in use
        for (const auto &p : ports) {
            const QString k = p.toObject()["name"].toString();
            if (!nodes.contains(k))
                kind->addItem(tr("%1 (built in)").arg(p.toObject()["what"].toString()), k);
        }
        auto *chip = new QComboBox;
        auto *why = new QLabel;
        why->setWordWrap(true);
        // a CAN bus's rate
        auto *rate = new QComboBox;
        rate->setEditable(true);
        for (const char *r : {"500000", "1000000", "250000", "125000"})
            rate->addItem(QString::fromLatin1(r));
        rate->setToolTip(tr("The bus's bit rate (bit/s). The printer's interface must be set to the same rate (ip link set canN type can bitrate …), "
                            "else nothing passes; a Klipper toolhead board on the bus is built for it"));
        auto isCan = [&] {
            const QString k = kind->currentData().toString();
            return adapters[k].toObject()["bus"].toString() == "can" || catalogue["ports"].toObject().contains(k);
        };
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
        name->setPlaceholderText(tr("(named for you: rs485a, cana ...)"));
        f->addRow(tr("Adapter"), kind);
        f->addRow(tr("Its chip"), chip);
        f->addRow(why);
        f->addRow(force);
        f->addRow(tr("Name"), name);
        f->addRow(tr("Bit rate"), rate);
        // a built-in port has no chip and no name of its own choosing; only a CAN bus has a bit rate
        auto shape = [&] {
            const bool port = catalogue["ports"].toObject().contains(kind->currentData().toString());
            for (QWidget *w : {static_cast<QWidget *>(chip), static_cast<QWidget *>(name)}) {
                w->setVisible(!port);
                if (auto *l = f->labelForField(w))
                    l->setVisible(!port);
            }
            why->setVisible(!port);
            if (port)
                force->setVisible(false);
            else
                note();
            rate->setVisible(isCan());
            if (auto *l = f->labelForField(rate))
                l->setVisible(isCan());
        };
        connect(kind, &QComboBox::currentIndexChanged, &d, shape);
        shape();
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        f->addRow(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() != QDialog::Accepted)
            return;
        const bool port = catalogue["ports"].toObject().contains(kind->currentData().toString());
        QString words = port ? QString() : "chip=" + chip->currentData().toString();
        if (!port && !name->text().trimmed().isEmpty())
            words += " name=" + name->text().trimmed();
        if (!port && force->isVisible() && force->isChecked())
            words += " force";
        if (isCan() && !rate->currentText().trimmed().isEmpty())
            words += " bitrate=" + rate->currentText().trimmed();
        act(kind->currentData().toString().toUtf8(), words.trimmed());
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
        // a board that runs its own program and has no slots (a Klipper toolhead): nothing to choose but the unit
        auto shape = [&] {
            const bool box = units[unit->currentData().toString()].toObject()["slots"].toInt() > 0;
            for (QWidget *w : {static_cast<QWidget *>(kind), static_cast<QWidget *>(slotsEdit)}) {
                w->setVisible(box);
                if (auto *l = f->labelForField(w))
                    l->setVisible(box);
            }
            if (!box)
                kind->setCurrentIndex(kind->findData("firmware"));
        };
        connect(unit, &QComboBox::currentIndexChanged, &d, shape);
        shape();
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

    // the camera a row is (its settings), or nothing
    QJsonObject cameraOf(QTreeWidgetItem *it) const
    {
        return it ? cameraNamed(it->data(0, Qt::UserRole).toString()) : QJsonObject();
    }
    QJsonObject cameraNamed(const QString &n) const
    {
        for (const auto &v : last["cameras"].toObject()["attached"].toArray())
            if (!n.isEmpty() && v.toObject()["name"].toString() == n)
                return v.toObject();
        return QJsonObject();
    }

    // A virtual webcam - a UVC camera on the USB socket that shows scribbler's own picture of the
    // printer - or the chosen one changed: where it is, where it looks, how wide, its size and rate.
    void askCamera()
    {
        const QJsonObject cams = last["cameras"].toObject(), kind = catalogue["cameras"].toObject()["webcam"].toObject();
        const QJsonObject mine = cameraOf(tree->currentItem());
        const QJsonObject cur = mine.isEmpty() ? cams["new"].toObject() : mine;
        const QString editing = mine["name"].toString();
        QDialog d(this);
        d.setWindowTitle(editing.isEmpty() ? tr("Add a camera") : tr("Camera %1").arg(editing));
        auto *f = new QFormLayout(&d);
        auto *about = new QLabel(editing.isEmpty() ? tr("A USB webcam (UVC, MJPEG and YUYV) in the printer's USB socket that shows scribbler's picture of the printer from where it is placed. "
                                                        "Pictures are drawn only while the printer's software reads the stream. Placed by default: %1.").arg(cur["about"].toString())
                                                   : tr("Moved and turned at once; a new size, rate or transfer unplugs it and plugs it in again."));
        about->setWordWrap(true);
        f->addRow(about);
        const QJsonObject k = cams["kernel"].toObject();
        if (k["uvcvideo"].isBool() && !k["uvcvideo"].toBool())
            f->addRow(new QLabel(tr("This printer's kernel (%1) has no camera driver (uvcvideo).").arg(k["kernel"].toString())));
        if (!k["notice"].toString().isEmpty()) {
            auto *n = new QLabel(k["notice"].toString());
            n->setWordWrap(true);
            f->addRow(n);
        }
        auto *name = new QLineEdit(editing);
        name->setPlaceholderText(tr("(named for you: cam, cam2 ...)"));
        name->setEnabled(editing.isEmpty());
        auto three = [](const QJsonValue &v, const QString &tip) {
            auto *box = new QWidget;
            auto *h = new QHBoxLayout(box);
            h->setContentsMargins(0, 0, 0, 0);
            QList<QDoubleSpinBox *> out;
            const QJsonArray a = v.toArray();
            for (int i = 0; i < 3; i++) {
                auto *sp = new QDoubleSpinBox;
                sp->setRange(-2000, 2000);
                sp->setDecimals(1);
                sp->setPrefix(QStringList{"X ", "Y ", "Z "}[i]);
                sp->setValue(a[i].toDouble());
                sp->setToolTip(tip);
                h->addWidget(sp);
                out << sp;
            }
            return std::make_pair(box, out);
        };
        const QString coords = tr("mm: X and Y from the bed's front left corner, Z up from the bed's surface with the printer at Z 0; "
                                  "on the tool head: from the nozzle's tip; on the bed: from its front left corner at its surface");
        auto pos = three(cur["pos"], coords), look = three(cur["look"], coords);
        auto *fov = new QDoubleSpinBox;
        fov->setRange(10, 150);
        fov->setSuffix(tr(" °"));
        fov->setValue(cur["fov"].toDouble(60));
        fov->setToolTip(tr("The picture's field of view from top to bottom"));
        auto *res = new QComboBox;
        for (const auto &v : kind["sizes"].toArray())
            res->addItem(v.toString());
        if (res->findText(cur["res"].toString()) < 0)
            res->addItem(cur["res"].toString());
        res->setCurrentText(cur["res"].toString());
        res->setToolTip(tr("The camera's own size (its default frame); it offers the others too, as webcams do: the printer's software chooses"));
        auto *fps = new QSpinBox;
        fps->setRange(1, 30);
        fps->setValue(cur["fps"].toInt(15));
        fps->setSuffix(tr(" frames a second"));
        fps->setToolTip(tr("Its highest rate; it offers the usual lower ones too (15: 15, 10, 5): the printer's software chooses"));
        auto *transfer = new QComboBox;
        transfer->addItem(tr("bulk (held transfers: nothing polls while waiting)"), "bulk");
        transfer->addItem(tr("isochronous (as most webcams)"), "iso");
        transfer->setCurrentIndex(cur["transfer"].toString() == "iso" ? 1 : 0);
        auto *on = new QComboBox;
        on->addItem(tr("the frame (it stands still)"), "frame");
        on->addItem(tr("the tool head (a nozzle camera)"), "head");
        on->addItem(tr("the bed (moves with it)"), "bed");
        on->setCurrentIndex(qMax(0, on->findData(cur["on"].toString())));
        auto *render = new QComboBox;
        render->addItem(tr("on the GPU where there is one, else in software"), "auto");
        render->addItem(tr("in software"), "software");
        render->setCurrentIndex(cur["render"].toString() == "software" ? 1 : 0);
        auto *identity = new QComboBox;
        identity->addItem(tr("a plain UVC camera"), "generic");
        identity->addItem(tr("Creality's camera (the K1 family's stock camera service takes it)"), "creality");
        identity->setCurrentIndex(cur["identity"].toString() == "creality" ? 1 : 0);
        identity->setToolTip(kind["identities"].toObject()["creality"].toString());
        f->addRow(tr("Name"), name);
        f->addRow(tr("Where it is"), pos.first);
        f->addRow(tr("Looks at"), look.first);
        f->addRow(tr("Fixed to"), on);
        f->addRow(tr("Field of view"), fov);
        f->addRow(tr("Size"), res);
        f->addRow(tr("Rate"), fps);
        f->addRow(tr("Transfer"), transfer);
        f->addRow(tr("Pictures drawn"), render);
        f->addRow(tr("It says it is"), identity);
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        f->addRow(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() != QDialog::Accepted)
            return;
        auto triple = [](const QList<QDoubleSpinBox *> &l) { return QStringLiteral("%1,%2,%3").arg(l[0]->value()).arg(l[1]->value()).arg(l[2]->value()); };
        QStringList words;
        if (!name->text().trimmed().isEmpty())
            words << "name=" + name->text().trimmed();
        words << "pos=" + triple(pos.second) << "look=" + triple(look.second) << QStringLiteral("fov=%1").arg(fov->value()) << "res=" + res->currentText()
              << QStringLiteral("fps=%1").arg(fps->value()) << "transfer=" + transfer->currentData().toString() << "on=" + on->currentData().toString()
              << "render=" + render->currentData().toString() << "identity=" + identity->currentData().toString();
        act("webcam", words.join(' '));
    }

    // A bed probe (probes.rs): what, where it is wired, where it sits. A printer that has one attached
    // asks first: replace it, or fit both (the owner's rule: never one taken off unasked).
    void askProbe()
    {
        const QJsonObject types = catalogue["probes"].toObject()["types"].toObject();
        const QJsonObject mine = last["probes"].toObject();
        QDialog d(this);
        d.setWindowTitle(tr("Fit a bed probe"));
        auto *f = new QFormLayout(&d);
        auto *type = new QComboBox;
        for (const QString &k : types.keys()) {
            const QJsonObject t = types[k].toObject();
            type->addItem(t["name"].toString(), k);
            if (!t["not_built"].isUndefined()) {
                // designed, not built: shown, not chosen
                auto *model = qobject_cast<QStandardItemModel *>(type->model());
                if (auto *item = model ? model->item(type->count() - 1) : nullptr) {
                    item->setEnabled(false);
                    item->setToolTip(t["not_built"].toString());
                }
            }
        }
        auto *on = new QComboBox;
        for (const auto &v : mine["ports"].toArray())
            on->addItem(v.toObject()["about"].toString(), v.toObject()["name"].toString());
        on->addItem(tr("Free pins of the printer's chips…"), QString());
        auto *pins = new QLineEdit;
        pins->setPlaceholderText(tr("CONTROL,SIGNAL for a BLTouch (PB0,PB1 or nozzle_mcu:PA8,nozzle_mcu:PA9); one pin for a switch"));
        auto *x = new QLineEdit, *y = new QLineEdit, *z = new QLineEdit;
        x->setPlaceholderText(tr("the port's, else 0"));
        y->setPlaceholderText(tr("the port's, else 0"));
        z->setToolTip(tr("The nozzle's height over the bed under the probe when it triggers: Klipper's z_offset. Below 0 for a Tap (its pre-travel)."));
        f->addRow(tr("Probe"), type);
        f->addRow(tr("Wired to"), on);
        f->addRow(tr("Pins"), pins);
        f->addRow(tr("X offset from the nozzle, mm"), x);
        f->addRow(tr("Y offset from the nozzle, mm"), y);
        f->addRow(tr("Triggers at, mm"), z);
        auto shape = [&] {
            const bool free = on->currentData().toString().isEmpty();
            pins->setVisible(free);
            if (auto *l = f->labelForField(pins))
                l->setVisible(free);
            z->setPlaceholderText(QString::number(types[type->currentData().toString()].toObject()["z"].toDouble()));
        };
        connect(on, &QComboBox::currentIndexChanged, &d, shape);
        connect(type, &QComboBox::currentIndexChanged, &d, shape);
        for (int i = 0; i < type->count(); i++) {
            if (types[type->itemData(i).toString()].toObject()["not_built"].isUndefined()) {
                type->setCurrentIndex(i);
                break;
            }
        }
        shape();
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        f->addRow(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() != QDialog::Accepted)
            return;
        QStringList words;
        words << "on=" + (on->currentData().toString().isEmpty() ? pins->text().remove(' ') : on->currentData().toString());
        if (!x->text().trimmed().isEmpty())
            words << "x_offset=" + x->text().trimmed();
        if (!y->text().trimmed().isEmpty())
            words << "y_offset=" + y->text().trimmed();
        if (!z->text().trimmed().isEmpty())
            words << "z=" + z->text().trimmed();
        const QJsonArray fitted = mine["attached"].toArray();
        if (!fitted.isEmpty()) {
            QStringList have;
            for (const auto &v : fitted)
                have << QStringLiteral("%1 (%2)").arg(v.toObject()["name"].toString(), v.toObject()["what"].toString());
            QMessageBox m(QMessageBox::Question, tr("A probe is attached already"),
                          tr("This printer has %1 attached. Replace it with the new probe, or fit both (a scanning probe beside a Z switch, say)? "
                             "Which one Klipper uses is printer.cfg's business either way.").arg(have.join(", ")), QMessageBox::Cancel, this);
            auto *rep = m.addButton(tr("Replace it"), QMessageBox::AcceptRole);
            auto *both = m.addButton(tr("Fit both"), QMessageBox::AcceptRole);
            m.exec();
            if (m.clickedButton() == rep)
                words << "replace";
            else if (m.clickedButton() == both)
                words << "also";
            else
                return;
        }
        act(type->currentData().toString().toUtf8(), words.join(' '));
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
        const bool probe = catalogue["probes"].toObject()["types"].toObject().contains(QString::fromUtf8(what));
        const bool unit = what != "detach" && what != "webcam" && !probe && !catalogue["adapters"].toObject().contains(QString::fromUtf8(what))
                          && !catalogue["ports"].toObject().contains(QString::fromUtf8(what));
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
        ports = r["ports"].toArray();
        head->setText(!hasSocket ? r["note"].toString()
                      : tr("Hardware this printer was never sold with: an adapter in its USB socket (RS-485, CAN), and units on the adapter's bus (filament boxes, Klipper boards). "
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
                waiting = waiting || (v.toObject()["plugged"].toBool() && !isDevice(nodes.value(v.toObject()["name"].toString())));
            if (!waiting || !running || watchClock.elapsed() > 20000)
                watching = false;
        }
        const QString shownNow = QJsonDocument(r["adapters"].toArray()).toJson(QJsonDocument::Compact) + QJsonDocument(r["probes"].toObject()).toJson(QJsonDocument::Compact)
                                 + QJsonDocument(r["cameras"].toObject()["attached"].toArray()).toJson(QJsonDocument::Compact)
                                 + QStringList(nodes.values()).join('|')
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
            const bool native = a["port"].toString() == "native", can = a["bus"].toString() == "can";
            QString what = native ? tr("%1, a CAN bus at %2 bit/s").arg(a["port_name"].toString()).arg(a["bitrate"].toInt())
                           : tr("%1 adapter, %2 (USB %3, Linux's %4)").arg(a["type"].toString(), a["chip_name"].toString(), a["usb"].toString(), a["driver"].toString());
            if (can && !native)
                what += tr(", a CAN bus at %1 bit/s").arg(a["bitrate"].toInt());
            if (a["driven"].isBool() && !a["driven"].toBool())
                what += tr(" - no driver in this kernel");
            QString state = a["plugged"].isNull() ? (native ? tr("in use from the next start") : tr("in the socket at the next start"))
                            : a["plugged"].toBool() ? (native ? tr("in use") : tr("plugged in")) : tr("from the next start");
            if (!line.isEmpty() && can && line["adapter"].toBool(true)) {
                // the printer's side of a CAN adapter: up at the rate it set, or down; and why nothing passes
                state += line["started"].toBool() ? tr("; up at %1 bit/s").arg(line["bitrate_set"].toInt()) : tr("; down");
                state += tr("; %1 frames out, %2 in").arg(line["to_bus"].toVariant().toLongLong()).arg(line["from_bus"].toVariant().toLongLong());
                if (line["started"].toBool() && !line["passing"].toBool())
                    state += tr(" - NOTHING PASSES: %1").arg(line["why"].toString());
            } else if (!line.isEmpty() && can) {
                state += tr("; %1 frames from the test peer, %2 from the others").arg(line["peer_sent"].toVariant().toLongLong()).arg(line["peer_heard"].toVariant().toLongLong());
            } else if (!line.isEmpty()) {
                state += tr("; %1 bytes out, %2 in").arg(line["to_line"].toVariant().toLongLong()).arg(line["from_line"].toVariant().toLongLong());
            }
            // (a device's name as it is; anything else - "not seen yet", "no driver took it" - short, whole in the tip)
            QString node = nodes.value(name);
            if (native) {
                // the printer's own interface that the port's chip bridges to
                const QJsonArray own = r["own_can"].toArray();
                node = own.size() == 1 ? tr("%1 (its main chip's bridge)").arg(own[0].toObject()["node"].toString()) : tr("its own CAN interface (can0)");
            }
            const bool awaited = !native && watching && a["plugged"].toBool() && !isDevice(node);
            auto *it = new QTreeWidgetItem(tree, {name, what, awaited ? tr("waiting for the printer to see it…") : native || isDevice(node) || node.isEmpty() ? node : tr("no device (see the tip)"), state});
            it->setData(0, Qt::UserRole, name);
            it->setToolTip(0, name);
            it->setToolTip(2, node);
            it->setToolTip(1, what);
            it->setToolTip(3, state + "\n" + (can ? tr("Every frame on the bus: %1 (scribbler can %2 %3 dump)").arg(a["tap"].toString(), id, name)
                                                  : tr("Every byte on the line: %1").arg(a["tap"].toString())));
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
            for (const auto &bv : a["boards"].toArray()) {
                const QJsonObject b = bv.toObject();
                const QString bw = tr("Klipper toolhead board (STM32F103), canbus_uuid %1").arg(b["canbus_uuid"].toString());
                const QString bs = b["running"].toBool() ? tr("running; its heater %1 °C%2").arg(b["hotend"].toDouble(), 0, 'f', 1).arg(b["heating"].toInt() ? tr(", on") : QString())
                                   : tr("from the next start");
                auto *bi = new QTreeWidgetItem(it, {b["name"].toString(), bw, QString(), bs});
                bi->setData(0, Qt::UserRole, b["name"].toString());
                const QJsonObject p = b["pins"].toObject();
                bi->setToolTip(1, bw + "\n" + tr("printer.cfg: [mcu %1] canbus_uuid: %2; heater %1:%3, sensor %1:%4 (%5), fan %1:%6")
                                       .arg(b["name"].toString(), b["canbus_uuid"].toString(), p["heater"].toString(), p["thermistor"].toString(),
                                            p["sensor_type"].toString(), p["fan"].toString()) + "\n" + tr("Its emulator's messages: %1").arg(b["console"].toString()));
                mark(bi, b["name"].toString());
                if (b["name"].toString() == chosen)
                    tree->setCurrentItem(bi);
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
        // bed probes: the attached ones (removable), the printer's own (not)
        const QJsonObject probes = r["probes"].toObject();
        for (const auto &v : probes["built_in"].toArray()) {
            const QJsonObject b = v.toObject();
            auto *it = new QTreeWidgetItem(tree, {tr("(built in)"), tr("Bed probe: %1").arg(b["what"].toString()), QString(), b["klipper"].toString()});
            it->setToolTip(1, b["what"].toString());
        }
        for (const auto &v : probes["attached"].toArray()) {
            const QJsonObject p = v.toObject();
            const QString name = p["name"].toString();
            QStringList pinsCfg;
            for (const auto &q : p["pins_cfg"].toArray())
                pinsCfg << q.toString();
            const QString what = tr("Bed probe: %1 on %2 (%3), %4 / %5 mm from the nozzle, triggers at %6 mm")
                                     .arg(p["what"].toString(), p["on"].toString(), pinsCfg.join(", ")).arg(p["x_offset"].toDouble()).arg(p["y_offset"].toDouble()).arg(p["z"].toDouble());
            QStringList cfg;
            for (const auto &l : p["config"].toArray())
                cfg << l.toString();
            const QString state = p["fitted"].isBool() ? (p["fitted"].toBool() ? tr("on the head") : tr("on the head from the next start")) : tr("on the head at the next start");
            auto *it = new QTreeWidgetItem(tree, {name, what, QString(), state});
            it->setData(0, Qt::UserRole, name);
            it->setToolTip(1, what + "\n" + tr("printer.cfg:") + "\n" + cfg.join("\n") + (p["unplugs"].isString() ? "\n" + tr("The %1 is unplugged from %2 meanwhile.").arg(p["unplugs"].toString(), p["on"].toString()) : QString()));
            mark(it, name);
            if (name == chosen)
                tree->setCurrentItem(it);
        }
        // virtual webcams: where each is, and whether anything reads it now
        for (const auto &v : r["cameras"].toObject()["attached"].toArray()) {
            const QJsonObject c = v.toObject(), live = c["live"].toObject(), drawn = c["renderer"].toObject();
            const QString name = c["name"].toString();
            auto v3 = [](const QJsonValue &x) {
                const QJsonArray a = x.toArray();
                return QStringLiteral("%1, %2, %3").arg(a[0].toDouble()).arg(a[1].toDouble()).arg(a[2].toDouble());
            };
            const QString on = c["on"].toString() == "head" ? tr(" (on the tool head)") : c["on"].toString() == "bed" ? tr(" (on the bed)") : QString();
            const QString what = tr("USB webcam %1 at %2 frames a second (UVC, %3), at %4 looking at %5, %6°%7")
                                     .arg(c["res"].toString()).arg(c["fps"].toInt()).arg(c["transfer"].toString(), v3(c["pos"]), v3(c["look"])).arg(c["fov"].toDouble()).arg(on);
            QString state = live.isEmpty() ? tr("in the socket at the next start")
                            : live["streaming"].toBool() ? tr("streaming %1 %2x%3 at %4 a second").arg(live["format"].toString()).arg(live["width"].toInt()).arg(live["height"].toInt()).arg(live["fps"].toDouble(), 0, 'f', 0)
                            : tr("plugged in; nothing reads it, nothing is drawn");
            if (live["streaming"].toBool() && drawn["running"].toBool())
                state += tr("; drawn by %1").arg(drawn["render"].toString());
            auto *it = new QTreeWidgetItem(tree, {name, what, live.isEmpty() ? QString() : tr("a UVC camera (/dev/video*)"), state});
            it->setData(0, Qt::UserRole, name);
            it->setToolTip(1, what);
            it->setToolTip(3, state + (live.isEmpty() ? QString() : "\n" + tr("%1 pictures asked for: %2 drawn, %3 unchanged (sent again)").arg(live["requests"].toVariant().toLongLong())
                                                                             .arg(live["new"].toVariant().toLongLong()).arg(live["same"].toVariant().toLongLong())));
            mark(it, name);
            if (name == chosen)
                tree->setCurrentItem(it);
        }
        // an adapter being plugged in: its row, before it is in any list (a camera changed has its row)
        if (!opWhat.isEmpty() && opWhat != "detach" && word(opWords, "to").isEmpty() && !(opWhat == "webcam" && !cameraNamed(word(opWords, "name")).isEmpty())) {
            QString kind = catalogue["adapters"].toObject()[QString::fromUtf8(opWhat)].toObject()["name"].toString();
            if (kind.isEmpty())
                kind = catalogue["ports"].toObject()[QString::fromUtf8(opWhat)].toObject()["name"].toString();
            if (kind.isEmpty())
                kind = catalogue["cameras"].toObject()[QString::fromUtf8(opWhat)].toObject()["name"].toString();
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

    // what the printer's Linux made of an adapter: a device file, or a network interface (canN)
    static bool isDevice(const QString &node)
    {
        return node.startsWith('/') || (node.startsWith("can") && node.size() <= 6);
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
        addProbe->setEnabled(!busy && !catalogue["probes"].toObject().isEmpty());
        const bool camera = !cameraOf(it).isEmpty();
        addCamera->setEnabled(!busy && (camera || (hasSocket && !catalogue["cameras"].toObject().isEmpty())));
        addCamera->setText(camera ? tr("Change the camera…") : tr("Add a camera…"));
        addCamera->setToolTip(camera ? tr("Move or turn the chosen camera, or change its size or rate")
                              : tr("A USB webcam that shows scribbler's picture of the printer, placed in it like a real camera: drawn only while the printer's software reads it"));
        remove->setEnabled(!busy && named);
        // a button that cannot be pressed says why
        const QString waits = tr("Waits until what is being plugged in or taken out is done.");
        addAdapter->setToolTip(addAdapter->isEnabled() ? tr("Plug an adapter into the printer's USB socket: the printer gets the hardware, the program on it that speaks to the bus is yours")
                               : !hasSocket ? tr("This printer's board has no USB socket in the emulator.")
                               : busy ? waits : tr("The list of adapters has not been read yet."));
        addUnit->setToolTip(addUnit->isEnabled() ? tr("A unit on the chosen adapter's bus: a filament box (RS-485), a Klipper toolhead board (CAN)") : busy ? waits : tr("Mark an adapter in the list to plug a unit in on its bus."));
        remove->setToolTip(remove->isEnabled() ? tr("Take the chosen adapter (with its units) or unit away") : busy ? waits : tr("Mark an adapter or a unit in the list to take it away."));
    }

    QString id, shown, opWords, opText;
    QByteArray opWhat;                 // what is being done now (or failed a moment ago), for its row
    QJsonObject catalogue, kernel, last;
    QJsonArray ports;                  // this printer's own ports that can be a bus
    Columns *columns;
    QElapsedTimer watchClock;
    int opCount = 0;
    bool running = false, watching = false, opFailed = false;
    QMap<QString, QString> nodes;
    QLabel *head, *said;
    QTreeWidget *tree;
    QPushButton *addAdapter, *addUnit, *addProbe, *addCamera, *remove;
    QTimer *timer;
    int rounds = 0;
    bool hasSocket = false, busy = false, asking = false;
};
