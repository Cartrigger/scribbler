// The printer window's Tweaks tab (the tweaks engine, host/core tweaks.rs): each tweak for the
// printer's firmware with its state as read from the printer or its settings and its control;
// those that cannot be changed now, disabled with the reason; "takes effect at the next start"
// for the emulator's; a staged Klipper restart with "Restart now" (not while printing), and
// whether Klipper came back ready. Every value is a saved per-printer setting. Also the create
// dialog's two preset dials (PresetDials), with an Advanced box that shows each setting.
#pragma once
#include "widgets.h"

class TweaksPage : public QWidget
{
public:
    explicit TweaksPage(const QString &printer, QWidget *parent = nullptr) : QWidget(parent), id(printer)
    {
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(8, 8, 8, 8);
        auto *top = new QHBoxLayout;
        head = new QLabel;
        head->setWordWrap(true);
        top->addWidget(head, 1);
        advanced = new QCheckBox(tr("Advanced"));
        advanced->setToolTip(tr("Also the settings for special cases (heat scale)"));
        advanced->setChecked(QSettings().value("tweaks/advanced", false).toBool());
        top->addWidget(advanced);
        outer->addLayout(top);
        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *inner = new QWidget;
        auto *il = new QVBoxLayout(inner);
        il->setContentsMargins(0, 0, 0, 0);
        // the controller chips, each simulated or emulated (host/core simchips.rs)
        chipsBox = new QGroupBox(tr("Controller chips"));
        auto *cbl = new QVBoxLayout(chipsBox);
        chipsHead = new QLabel;
        chipsHead->setWordWrap(true);
        cbl->addWidget(chipsHead);
        chipGrid = new QGridLayout;
        chipGrid->setColumnStretch(3, 1);
        chipGrid->setVerticalSpacing(2);
        cbl->addLayout(chipGrid);
        il->addWidget(chipsBox);
        chipsBox->setVisible(false);
        grid = new QGridLayout;
        il->addLayout(grid, 1);
        grid->setColumnStretch(2, 1);
        grid->setVerticalSpacing(4);
        scroll->setWidget(inner);
        outer->addWidget(scroll, 1);

        restartBox = new QGroupBox(tr("Restart"));
        auto *rl = new QHBoxLayout(restartBox);
        restartText = new QLabel;
        restartText->setWordWrap(true);
        rl->addWidget(restartText, 1);
        restartButton = new QPushButton(themed("view-refresh", QStyle::SP_BrowserReload), tr("Restart now"));
        rl->addWidget(restartButton);
        outer->addWidget(restartBox);
        note = new QLabel;
        note->setWordWrap(true);
        outer->addWidget(note);

        connect(advanced, &QCheckBox::toggled, this, [this](bool on) {
            QSettings().setValue("tweaks/advanced", on);
            shownIds.clear();       // built anew
            display(last);
        });
        connect(restartButton, &QPushButton::clicked, this, [this] { restartNow(); });
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { fetch(); });
        timer->start(3000);
        fetch();
    }

    // For the selftest (PrinterWindow::play): "tweak ID VALUE" (VALUE as JSON or a word), "prepare ID",
    // "restart", "advanced on|off", "chip NAME simulated|emulated"
    bool play(const QString &what, const QString &arg)
    {
        if (what == "tweak") {
            const QString t = arg.section(' ', 0, 0), v = arg.section(' ', 1);
            setTweak(t, v.toUtf8());
        } else if (what == "prepare") {
            prepare(arg);
        } else if (what == "restart") {
            restartNow();
        } else if (what == "advanced") {
            advanced->setChecked(arg == "on");
        } else if (what == "chip") {
            setChip(arg.section(' ', 0, 0), arg.section(' ', 1, 1));
        } else {
            return false;
        }
        return true;
    }

    void fetchSoon() { QTimer::singleShot(400, this, [this] { fetch(); }); }

private:
    void fetch()
    {
        if (asking || !window()->isVisible())
            return;
        asking = true;
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_tweaks_json(i.constData())); }, [this](const QJsonObject &r) {
            asking = false;
            if (!r["ok"].toBool()) {
                head->setText(r["error"].toString());
                return;
            }
            last = r;
            display(r);
        });
    }

    static QString fw(const QString &f) { return f == "simpleaf" ? tr("SimpleAF (Kalico)") : f == "stock" ? tr("stock firmware") : f; }

    void display(const QJsonObject &r)
    {
        if (r.isEmpty())
            return;
        const bool running = r["running"].toBool();
        QString h = running ? (r["klippy"].isString() ? tr("Running, Klipper %1").arg(r["klippy"].toString())
                                                       : tr("Running; no Moonraker answers (the stock K1 family has none, or it is not up yet): live tweaks go through it"))
                            : tr("Switched off");
        h += tr(" · %1 (found %2)").arg(fw(r["firmware"].toString()), r["firmware_how"].toString() == "klipper" ? tr("by asking Klipper") : tr("by its configuration files"));
        const QJsonObject dials = r["dials"].toObject(), presets = r["presets"].toObject();
        auto dialName = [&](const QString &dial) {
            const QString k = dials[dial].toString();
            return k == "custom" ? tr("Custom") : presets[dial].toObject()[k].toObject()["label"].toString(k);
        };
        h += "<br>" + tr("Print experience: <b>%1</b> · Hardware: <b>%2</b>").arg(dialName("print"), dialName("hardware"));
        head->setText(h);
        head->setToolTip(presets["chips_note"].toString());
        showChips(r["chips"].toArray(), running);

        // the rows: built anew when the tweaks shown change, else only their values
        QStringList ids;
        for (const auto &v : r["tweaks"].toArray())
            if (advanced->isChecked() || !v.toObject()["advanced"].toBool())
                ids << v.toObject()["id"].toString();
        if (ids != shownIds) {
            while (QLayoutItem *it = grid->takeAt(0)) {
                if (it->widget())
                    it->widget()->deleteLater();
                delete it;
            }
            rows.clear();
            for (int i = 0; i < grid->rowCount(); i++)
                grid->setRowStretch(i, 0);
            int line = 0;
            for (const auto &v : r["tweaks"].toArray()) {
                const QJsonObject t = v.toObject();
                if (!ids.contains(t["id"].toString()))
                    continue;
                rows[t["id"].toString()] = makeRow(t, line);
                line += 3;
            }
            grid->setRowStretch(line, 1);
            shownIds = ids;
        }
        for (const auto &v : r["tweaks"].toArray()) {
            const QJsonObject t = v.toObject();
            if (rows.contains(t["id"].toString()))
                refreshRow(rows[t["id"].toString()], t);
        }
        if (ids.isEmpty())
            note->setText(tr("No tweaks for this printer's firmware."));

        // the staged restart
        const QJsonObject rs = r["restart"].toObject(), lastRestart = rs["last"].toObject();
        QStringList what;
        for (const auto &it : rs["items"].toArray())
            what << it.toObject()["what"].toString();
        QString text;
        if (restarting)
            text = tr("Restarting Klipper… (waiting until it is back)");
        else if (rs["needed"].toBool())
            text = tr("<b>Needs restart (%1):</b> %2").arg(rs["service"].toString(), what.join("; ").toHtmlEscaped())
                   + (rs["allowed"].toBool() ? QString() : "<br><i>" + rs["why"].toString().toHtmlEscaped() + "</i>");
        else
            text = tr("Nothing waits for a restart.");
        if (!lastRestart.isEmpty() && !restarting)
            text += "<br>" + (lastRestart["ready"].toBool() ? tr("Last restart (%1): Klipper came back ready after %2 s.").arg(lastRestart["gcode"].toString()).arg(lastRestart["seconds"].toDouble())
                                                            : tr("Last restart (%1): <b>Klipper did not come back ready</b> (%2 %3).").arg(lastRestart["gcode"].toString(), lastRestart["state"].toString(), lastRestart["message"].toString().toHtmlEscaped()));
        restartText->setText(text);
        restartButton->setEnabled(!restarting && rs["needed"].toBool() && rs["allowed"].toBool());
        restartButton->setToolTip(rs["allowed"].toBool() ? tr("Restart Klipper now (%1): the staged changes take effect").arg(what.join("; ")) : rs["why"].toString());
        restartBox->setVisible(running && r["klippy"].isString());
    }

    // One line for each controller chip: Emulated / Simulated, what it runs as now, and why it
    // cannot be simulated where it cannot (greyed). A change is a setting (chip.NAME, as
    // `scribbler set ID chip.NAME=...`), taken at the printer's next start.
    struct ChipRow {
        QRadioButton *emulated = nullptr, *simulated = nullptr;
        QLabel *state = nullptr, *about = nullptr;
    };

    void showChips(const QJsonArray &list, bool running)
    {
        chipsBox->setVisible(!list.isEmpty());
        QStringList names;
        for (const auto &v : list)
            names << v.toObject()["name"].toString();
        if (names != chipNames) {
            while (QLayoutItem *it = chipGrid->takeAt(0)) {
                if (it->widget())
                    it->widget()->deleteLater();
                delete it;
            }
            chipRows.clear();
            int line = 0;
            for (const auto &v : list) {
                const QJsonObject c = v.toObject();
                const QString name = c["name"].toString();
                ChipRow w;
                auto *lab = new QLabel(tr("<b>%1</b> <small>(%2, Klipper's %3)</small>").arg(name.toHtmlEscaped(), c["family"].toString().toUpper(), c["klipper"].toString()));
                lab->setToolTip(tr("Firmware: %1").arg(c["firmware"].toString()));
                chipGrid->addWidget(lab, line, 0);
                auto *group = new QButtonGroup(chipGrid);
                w.emulated = new QRadioButton(tr("Emulated"));
                w.emulated->setToolTip(tr("The chip's own firmware in an emulated processor"));
                w.simulated = new QRadioButton(tr("Simulated"));
                w.simulated->setToolTip(tr("Our model of the chip: Klipper's protocol, no emulated processor, far less of this computer"));
                group->addButton(w.emulated);
                group->addButton(w.simulated);
                chipGrid->addWidget(w.emulated, line, 1);
                chipGrid->addWidget(w.simulated, line, 2);
                w.state = new QLabel;
                w.state->setTextFormat(Qt::RichText);
                w.state->setWordWrap(true);
                chipGrid->addWidget(w.state, line, 3);
                w.about = new QLabel;
                w.about->setWordWrap(true);
                w.about->setEnabled(false);       // (greyed: the reason)
                chipGrid->addWidget(w.about, line + 1, 0, 1, 4);
                connect(w.emulated, &QRadioButton::clicked, this, [this, name] { setChip(name, "emulated"); });
                connect(w.simulated, &QRadioButton::clicked, this, [this, name] { setChip(name, "simulated"); });
                chipRows[name] = w;
                line += 2;
            }
            chipNames = names;
        }
        for (const auto &v : list) {
            const QJsonObject c = v.toObject();
            const QString name = c["name"].toString(), kind = c["kind"].toString();
            ChipRow &w = chipRows[name];
            const bool busy = chipPending.contains(name);
            {
                QSignalBlocker b1(w.emulated), b2(w.simulated);
                (kind == "simulated" ? w.simulated : w.emulated)->setChecked(true);
            }
            w.emulated->setEnabled(!busy);
            // (a chip set to simulated by hand can always be set back)
            w.simulated->setEnabled(!busy && (c["can_simulate"].toBool() || kind == "simulated"));
            QString st;
            const QString as = c["running_as"].toString();
            if (busy)
                st = tr("<i>working…</i>");
            else if (running && !as.isEmpty()) {
                st = tr("running %1").arg(as);
                if (as == "simulated") {
                    st += tr(" · %1").arg(c["state"].toString());
                    if (c["commands"].isDouble())
                        st += tr(" · %1 commands").arg(c["commands"].toInteger());
                    if (c["late"].toInteger() > 0)
                        st += tr(" · %1 late").arg(c["late"].toInteger());
                }
                if (!c["note"].toString().isEmpty())
                    st += " · <b>" + c["note"].toString().toHtmlEscaped() + "</b>";
                if (!c["error"].toString().isEmpty())
                    st += "<br><b>" + tr("Stopped: %1").arg(c["error"].toString().toHtmlEscaped()) + "</b>";
            } else {
                st = tr("%1 at the next start").arg(kind);
            }
            w.state->setText(st);
            const QString why = c["why_not"].toString();
            w.about->setText(why.isEmpty() ? QString() : kind == "simulated" ? tr("Simulated as set by hand, not offered here: %1").arg(why) : tr("Cannot be simulated here: %1").arg(why));
            w.about->setVisible(!why.isEmpty());
        }
        chipsHead->setText(tr("Each chip runs as its real firmware in an emulated processor, or as our model of it. "
                              "A change takes effect at the printer's next start%1.")
                               .arg(running ? tr(" (switch it off and on again)") : QString()));
        chipsHead->setToolTip(last["presets"].toObject()["chips_note"].toString());
    }

    void setChip(const QString &name, const QString &kind)
    {
        chipPending.insert(name);
        const QByteArray i = id.toUtf8(), v = QJsonDocument(QJsonObject{{"chip." + name, kind}}).toJson(QJsonDocument::Compact);
        async(this, [i, v] { return take(nvm_set_settings_json(i.constData(), v.constData())); }, [this, name, kind](const QJsonObject &r) {
            chipPending.remove(name);
            note->setText(r["ok"].toBool() ? tr("Chip %1: %2 from the printer's next start.").arg(name, kind) : r["error"].toString());
            fetchSoon();
        });
        if (!last.isEmpty())
            display(last);
    }

    struct Row {
        QLabel *name = nullptr, *state = nullptr, *about = nullptr;
        QCheckBox *on = nullptr;
        QSpinBox *spin = nullptr;
        QPushButton *action = nullptr;
    };

    Row makeRow(const QJsonObject &t, int line)
    {
        Row w;
        const QString tid = t["id"].toString(), kind = t["value"].toObject()["kind"].toString();
        w.name = new QLabel("<b>" + t["label"].toString().toHtmlEscaped() + "</b>");
        w.name->setToolTip(t["description"].toString());
        grid->addWidget(w.name, line, 0);
        auto *controls = new QWidget;
        auto *cl = new QHBoxLayout(controls);
        cl->setContentsMargins(0, 0, 0, 0);
        const QJsonObject val = t["value"].toObject();
        if (kind == "switch" || kind == "factor") {
            w.on = new QCheckBox(tr("On"));
            cl->addWidget(w.on);
        }
        if (kind == "factor" || kind == "number") {
            w.spin = new QSpinBox;
            w.spin->setRange(val["min"].toInt(1), val["ui_max"].toInt(val["max"].toInt(10)));
            w.spin->setSuffix(kind == "factor" ? tr("x faster") : QString("x"));
            w.spin->setToolTip(kind == "factor" ? tr("How many times faster a heater at full power heats (on: %1x; here up to %2x)").arg(val["on"].toInt()).arg(val["ui_max"].toInt())
                                                : t["warning"].toString());
            cl->addWidget(w.spin);
        }
        cl->addStretch(1);
        grid->addWidget(controls, line, 1);
        w.state = new QLabel;
        w.state->setWordWrap(true);
        w.state->setTextFormat(Qt::RichText);
        grid->addWidget(w.state, line, 2);
        w.about = new QLabel;
        w.about->setWordWrap(true);
        w.about->setTextFormat(Qt::RichText);
        w.about->setEnabled(false);       // (greyed: the explanation)
        grid->addWidget(w.about, line + 1, 0, 1, 3);
        if (t["action"].isObject()) {
            w.action = new QPushButton(t["action"].toObject()["label"].toString());
            grid->addWidget(w.action, line + 2, 1);
            connect(w.action, &QPushButton::clicked, this, [this, tid] { prepare(tid); });
        }
        auto *sep = new QFrame;
        sep->setFrameShape(QFrame::HLine);
        sep->setFrameShadow(QFrame::Sunken);
        grid->addWidget(sep, line + 2, 2);
        if (w.on)
            connect(w.on, &QCheckBox::toggled, this, [this, tid, kind](bool on) {
                const QJsonObject t = find(tid);
                if (kind == "factor") {
                    const int n = rows[tid].spin->value(), deflt = t["value"].toObject()["on"].toInt(20);
                    setTweak(tid, !on ? QByteArray("\"off\"") : n == deflt ? QByteArray("\"on\"") : QByteArray::number(n));
                } else {
                    setTweak(tid, on ? "\"on\"" : "\"off\"");
                }
            });
        if (w.spin)
            connect(w.spin, &QSpinBox::editingFinished, this, [this, tid, kind] {
                const QJsonObject t = find(tid);
                const int n = rows[tid].spin->value();
                if (kind == "factor") {
                    if (rows[tid].on->isChecked())
                        setTweak(tid, n == t["value"].toObject()["on"].toInt(20) ? QByteArray("\"on\"") : QByteArray::number(n));
                } else {
                    setTweak(tid, QByteArray::number(n));
                }
            });
        return w;
    }

    QJsonObject find(const QString &tid) const
    {
        for (const auto &v : last["tweaks"].toArray())
            if (v.toObject()["id"].toString() == tid)
                return v.toObject();
        return {};
    }

    void refreshRow(Row &w, const QJsonObject &t)
    {
        const bool enabled = t["enabled"].toBool() && !pending.contains(t["id"].toString());
        const QJsonValue saved = t["saved"];
        const QString kind = t["value"].toObject()["kind"].toString();
        if (w.on) {
            QSignalBlocker b(w.on);
            w.on->setChecked(saved.isString() ? saved.toString() != "off" : saved.toDouble() > 1);
            w.on->setEnabled(enabled);
        }
        if (w.spin && !w.spin->hasFocus()) {
            QSignalBlocker b(w.spin);
            const int n = kind == "factor" ? (saved.isDouble() ? saved.toInt() : t["value"].toObject()["on"].toInt(20)) : int(saved.toDouble(1));
            if (n > w.spin->maximum())      // (set higher on the command line: shown as it is)
                w.spin->setMaximum(n);
            w.spin->setValue(n);
            w.spin->setEnabled(enabled && (kind != "factor" || (w.on && w.on->isChecked())));
        }
        QString state = t["state"].toString();
        if (t["pending"].toBool())
            state = "<b>" + state.toHtmlEscaped() + "</b>";
        else
            state = state.toHtmlEscaped();
        w.state->setText(pending.contains(t["id"].toString()) ? tr("<i>working…</i>") : state);
        QString about = t["description"].toString().toHtmlEscaped();
        if (!t["warning"].toString().isEmpty())
            about += "<br>" + tr("<b>Note:</b> %1").arg(t["warning"].toString().toHtmlEscaped());
        if (!t["enabled"].toBool() && !t["why_not"].toString().isEmpty())
            about += "<br>" + tr("<i>Not now: %1</i>").arg(t["why_not"].toString().toHtmlEscaped());
        w.about->setText(about);
        if (w.action) {
            const QJsonObject a = t["action"].toObject();
            w.action->setEnabled(a["enabled"].toBool() && !pending.contains(t["id"].toString()));
            w.action->setToolTip(a["enabled"].toBool() ? t["description"].toString() : a["why_not"].toString());
        }
    }

    void setTweak(const QString &tid, const QByteArray &value)
    {
        pending.insert(tid);
        QByteArray i = id.toUtf8(), t = tid.toUtf8();
        async(this, [i, t, value] { return take(nvm_tweak_set_json(i.constData(), t.constData(), value.constData())); }, [this, tid](const QJsonObject &r) {
            pending.remove(tid);
            QStringList notes;
            for (const auto &n : r["notes"].toArray())
                notes << n.toString();
            note->setText(r["ok"].toBool() ? tr("%1: %2").arg(find(tid)["label"].toString(), notes.join("; ")) : r["error"].toString());
            fetchSoon();
        });
        if (!last.isEmpty())
            display(last);
    }

    void prepare(const QString &tid)
    {
        pending.insert(tid);
        note->setText(tr("%1: working (Klipper probes the bed; this takes a few minutes)…").arg(find(tid)["label"].toString()));
        QByteArray i = id.toUtf8(), t = tid.toUtf8();
        async(this, [i, t] { return take(nvm_tweak_prepare_json(i.constData(), t.constData())); }, [this, tid](const QJsonObject &r) {
            pending.remove(tid);
            note->setText(r["ok"].toBool() ? tr("%1: done%2").arg(find(tid)["label"].toString(), r["staged"].toBool() ? tr("; it needs a Klipper restart to be kept") : QString())
                                           : r["error"].toString());
            fetchSoon();
        });
        if (!last.isEmpty())
            display(last);
    }

    void restartNow()
    {
        restarting = true;
        display(last);
        QByteArray i = id.toUtf8();
        async(this, [i] { return take(nvm_tweaks_restart_json(i.constData())); }, [this](const QJsonObject &r) {
            restarting = false;
            note->setText(!r["ok"].toBool() ? r["error"].toString()
                          : r["ready"].toBool() ? tr("Klipper came back ready (%1 s).").arg(r["seconds"].toDouble())
                                                : tr("Klipper did not come back ready: %1 %2").arg(r["state"].toString(), r["message"].toString()));
            fetchSoon();
        });
    }

    QString id;
    QLabel *head, *note, *restartText;
    QCheckBox *advanced;
    QGridLayout *grid, *chipGrid;
    QGroupBox *restartBox, *chipsBox;
    QLabel *chipsHead;
    QMap<QString, ChipRow> chipRows;
    QStringList chipNames;
    QSet<QString> chipPending;
    QPushButton *restartButton;
    QTimer *timer;
    QJsonObject last;
    QStringList shownIds;
    QMap<QString, Row> rows;
    QSet<QString> pending;
    bool asking = false, restarting = false;
};

// The create dialog's two dials - print experience (Accurate / Balanced / Fast) and hardware
// (Emulated / Mixed / Simulated) - for the chosen model, and with "Advanced" every setting they
// set, editable; a dial then reads "Custom" when its settings match none of its presets.
class PresetDials : public QGroupBox
{
public:
    explicit PresetDials(QWidget *parent = nullptr) : QGroupBox(tr("Presets"), parent)
    {
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);     // (as tall as its rows: Advanced makes the dialog taller)
        auto *l = new QVBoxLayout(this);
        auto *form = new QFormLayout;
        print = new QComboBox;
        hardware = new QComboBox;
        form->addRow(tr("Print experience:"), print);
        form->addRow(tr("Hardware:"), hardware);
        l->addLayout(form);
        about = new QLabel;
        about->setWordWrap(true);
        about->setEnabled(false);
        l->addWidget(about);
        chips = new QLabel;
        chips->setWordWrap(true);
        l->addWidget(chips);
        advanced = new QCheckBox(tr("Advanced: every setting"));
        l->addWidget(advanced);
        settingsBox = new QWidget;
        // (two settings to a line: a dialog that fits a small screen)
        settingsForm = new QGridLayout(settingsBox);
        settingsForm->setContentsMargins(16, 0, 0, 0);
        settingsForm->setColumnStretch(1, 1);
        settingsForm->setColumnStretch(3, 1);
        l->addWidget(settingsBox);
        settingsBox->setVisible(false);
        connect(advanced, &QCheckBox::toggled, this, [this](bool on) {
            settingsBox->setVisible(on);
            QWidget *w = window();
            // (a form's rows squeeze below their size in a dialog that is shown already: held at the form's own height)
            settingsBox->setMinimumHeight(on ? settingsForm->sizeHint().height() : 0);
            // (not adjustSize: it keeps a window within two thirds of the screen)
            QTimer::singleShot(0, w, [w] {
                const int most = w->screen() ? w->screen()->availableGeometry().height() - 60 : 2000;
                w->resize(w->width(), qMin(most, qMax(w->minimumSizeHint().height(), w->sizeHint().height())));
            });
        });
        connect(print, &QComboBox::activated, this, [this] { dialTurned("print", print); });
        connect(hardware, &QComboBox::activated, this, [this] { dialTurned("hardware", hardware); });
    }

    // The model chosen; the dials as the launcher's preferences have them.
    void setModel(const QString &model, const QString &printPreset, const QString &hardwarePreset)
    {
        modelId = model;
        values = QJsonObject();
        const QJsonObject r = view();
        if (!r["ok"].toBool()) {
            setEnabled(false);
            return;
        }
        setEnabled(true);
        presets = r["presets"].toObject();
        fill(print, "print");
        fill(hardware, "hardware");
        settings = r["settings"].toArray();
        // the editors for each setting
        while (QLayoutItem *it = settingsForm->takeAt(0)) {
            delete it->widget();
            delete it;
        }
        editors.clear();
        for (const auto &v : settings) {
            const QJsonObject s = v.toObject();
            const QString key = s["key"].toString(), kind = s["value"].toObject()["kind"].toString();
            QWidget *e;
            if (kind == "choice" || kind == "switch" || kind == "factor") {
                auto *c = new QComboBox;
                if (kind == "choice")
                    for (const auto &ch : s["value"].toObject()["choices"].toArray())
                        c->addItem(ch.toString(), ch.toString());
                else if (kind == "switch")
                    c->addItem(tr("on"), "on"), c->addItem(tr("off"), "off");
                else {
                    c->addItem(tr("off"), "off");
                    c->addItem(tr("on (%1x)").arg(s["value"].toObject()["on"].toInt()), "on");
                    for (int n : {10, 30})
                        c->addItem(tr("%1x").arg(n), n);
                }
                connect(c, &QComboBox::activated, this, [this, key, c] { edited(key, QJsonValue::fromVariant(c->currentData())); });
                e = c;
            } else {
                auto *sp = new QSpinBox;
                sp->setRange(s["value"].toObject()["min"].toInt(1), s["value"].toObject()["max"].toInt(10));
                connect(sp, &QSpinBox::valueChanged, this, [this, key](int n) { edited(key, n); });
                e = sp;
            }
            QString tip = s["description"].toString();
            if (!s["warning"].toString().isEmpty())
                tip += "\n" + s["warning"].toString();
            if (!s["needs_agent"].toString().isEmpty())
                tip += "\n" + s["needs_agent"].toString();
            if (s["firmware"].toArray().contains("simpleaf") && !s["firmware"].toArray().contains("any"))
                tip += "\n" + tr("SimpleAF only: kept for when it is installed.");
            e->setToolTip(tip);
            auto *lab = new QLabel(s["label"].toString() + (s["advanced"].toBool() ? tr(" (advanced)") : QString()) + ":");
            lab->setToolTip(tip);
            const int n = editors.size();
            lab->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            settingsForm->addWidget(lab, n / 2, (n % 2) * 2);
            settingsForm->addWidget(e, n / 2, (n % 2) * 2 + 1, Qt::AlignLeft);
            editors[key] = e;
        }
        turn("print", printPreset);
        turn("hardware", hardwarePreset);
    }

    // What was chosen: {"print", "hardware", "settings"} (the settings only when edited one by one).
    QJsonObject choice() const
    {
        QJsonObject c{{"print", print->currentData().toString()}, {"hardware", hardware->currentData().toString()}};
        QJsonObject s = values;
        s.remove("preset_print");
        s.remove("preset_hardware");
        c["settings"] = s;
        return c;
    }
    QString printPreset() const { return print->currentData().toString(); }
    QString hardwarePreset() const { return hardware->currentData().toString(); }

    // For the selftest: "dial print|hardware NAME", "advanced on|off", "set KEY VALUE"
    void play(const QString &what, const QString &arg)
    {
        if (what == "dial") {
            QComboBox *c = arg.section(' ', 0, 0) == "print" ? print : hardware;
            const int i = c->findData(arg.section(' ', 1, 1));
            if (i >= 0) {
                c->setCurrentIndex(i);
                dialTurned(arg.section(' ', 0, 0), c);
            }
        } else if (what == "advanced") {
            advanced->setChecked(arg == "on");
        } else if (what == "set") {
            const QString key = arg.section(' ', 0, 0), v = arg.section(' ', 1);
            if (auto *c = qobject_cast<QComboBox *>(editors.value(key))) {
                const int i = c->findText(v) >= 0 ? c->findText(v) : c->findData(v);
                if (i >= 0) {
                    c->setCurrentIndex(i);
                    edited(key, QJsonValue::fromVariant(c->currentData()));
                }
            } else if (auto *s = qobject_cast<QSpinBox *>(editors.value(key))) {
                s->setValue(v.toInt());
            }
        }
    }

private:
    QJsonObject view() const
    {
        return take(nvm_tweaks_model_json(modelId.toUtf8().constData(), QJsonDocument(values).toJson(QJsonDocument::Compact).constData()));
    }

    void fill(QComboBox *c, const QString &dial)
    {
        QSignalBlocker b(c);
        c->clear();
        const QJsonObject ps = presets[dial].toObject();
        for (const auto &k : presets[dial + "_order"].toArray())
            c->addItem(ps[k.toString()].toObject()["label"].toString(), k.toString());
        c->addItem(tr("Custom"), "custom");
        // (Custom is what the dial says; it is not chosen)
        auto *m = qobject_cast<QStandardItemModel *>(c->model());
        if (m)
            m->item(c->count() - 1)->setEnabled(false);
    }

    // A preset chosen: its settings into the editors
    void turn(const QString &dial, const QString &preset)
    {
        QComboBox *c = dial == "print" ? print : hardware;
        int i = c->findData(preset);
        if (i < 0 || preset == "custom")
            i = c->findData(dial == "print" ? "accurate" : "mixed");
        c->setCurrentIndex(i);
        const QJsonObject s = presets[dial].toObject()[c->currentData().toString()].toObject()["settings"].toObject();
        for (auto it = s.begin(); it != s.end(); ++it) {
            if (it.value().isNull())
                values.remove(it.key());
            else
                values[it.key()] = it.value();
        }
        values["preset_" + dial] = c->currentData().toString();
        refresh();
    }

    void dialTurned(const QString &dial, QComboBox *c)
    {
        if (c->currentData().toString() == "custom")
            return;
        turn(dial, c->currentData().toString());
        custom = false;
        // (the other dial's own edits stay)
    }

    void edited(const QString &key, const QJsonValue &v)
    {
        values[key] = v;
        custom = true;
        refresh();
    }

    // the editors from the values, the dials from the core's matching
    void refresh()
    {
        const QJsonObject r = view();
        const QJsonObject d = r["dials"].toObject();
        for (const auto &[dial, c] : {std::pair<QString, QComboBox *>{"print", print}, {"hardware", hardware}}) {
            QSignalBlocker b(c);
            c->setCurrentIndex(qMax(0, c->findData(d[dial].toString())));
        }
        for (const auto &v : r["settings"].toArray()) {
            const QJsonObject s = v.toObject();
            QWidget *e = editors.value(s["key"].toString());
            const QJsonValue cur = s["current"];
            if (auto *c = qobject_cast<QComboBox *>(e)) {
                QSignalBlocker b(c);
                int i = c->findData(cur.toVariant());
                if (i < 0 && cur.isDouble()) {       // a factor not in the list
                    c->addItem(tr("%1x").arg(cur.toDouble()), cur.toDouble());
                    i = c->count() - 1;
                }
                c->setCurrentIndex(qMax(0, i));
            } else if (auto *sp = qobject_cast<QSpinBox *>(e)) {
                QSignalBlocker b(sp);
                sp->setValue(int(cur.toDouble(1)));
            }
        }
        const QString pa = presets["print"].toObject()[print->currentData().toString()].toObject()["about"].toString();
        const QString ha = presets["hardware"].toObject()[hardware->currentData().toString()].toObject()["about"].toString();
        about->setText((pa.isEmpty() ? tr("Print: your own settings.") : pa) + "\n" + (ha.isEmpty() ? tr("Hardware: your own settings.") : ha));
        chips->setText(r["chips_note"].toString());
    }

    QComboBox *print, *hardware;
    QLabel *about, *chips;
    QCheckBox *advanced;
    QWidget *settingsBox;
    QGridLayout *settingsForm;
    QString modelId;
    QJsonObject presets, values;
    QJsonArray settings;
    QMap<QString, QWidget *> editors;
    bool custom = false;
};
