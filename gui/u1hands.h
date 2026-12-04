// What a hand can do to a printer whose tool heads each have a dock (the Snapmaker U1), in the
// printer window's "At the printer" panel: the build plate taken off the bed, each head in its
// dock, on the carriage or taken away, a dock's latch jammed, the filament pulled out of a
// head, the mains cut, and - folded away - where each nozzle sits against the carriage.
// Every control is one `control` word (host/cli's help: plate=, tool=, headN=, dockN=,
// filamentN=, mains=, headN_offset=) and shows what the simulated machine's status says
// (printer.docks, printer.mains), so a change made on the command line, or a head the
// firmware's own tool change fetched, shows here too.
// The simulator refuses none of these at any time (printer_boards.c boards_set_control), so
// nothing here is switched off for a reason of this window's own making; what a word does
// beyond the obvious is in its tooltip.
#pragma once
#include "widgets.h"
#include <QElapsedTimer>
#include <functional>

class U1Hands : public QWidget
{
public:
    // `control`: the window's own (PrinterWindow::control); `menu`: the "At the printer" menu,
    // for the two things that are a plain yes or no
    U1Hands(int heads, std::function<void(const QString &)> control, QMenu *menu, QWidget *parent = nullptr)
        : QWidget(parent), send(std::move(control))
    {
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);

        // what the firmware is waiting for a hand to do, when it says so (asked())
        hint = new QLabel;
        hint->setWordWrap(true);
        hint->setObjectName("u1hint");
        hint->setStyleSheet("QLabel#u1hint { border: 1px solid palette(highlight); border-radius: 4px; padding: 5px; }");
        hint->hide();
        outer->addWidget(hint);

        plate = new QCheckBox(tr("Build plate taken off the bed"));
        plate->setToolTip(tr("The steel sheet lifted off the bed, as the offset calibration asks (\"Remove the PEI sheet\"). "
                             "The nozzles then touch the bare bed, 0.6 mm lower, and can go down into the bed's calibration hole. "
                             "The printer finds out when it next probes for the plate."));
        outer->addWidget(plate);
        connect(plate, &QCheckBox::clicked, this, [this](bool off) { send(off ? "plate=off" : "plate=on"); });
        plateAct = menu->addAction(plate->text());
        plateAct->setCheckable(true);
        connect(plateAct, &QAction::triggered, this, [this](bool off) { send(off ? "plate=off" : "plate=on"); });

        auto *g = new QGridLayout;
        const QString columns[] = {tr("Head"), tr("Where it is"), tr("Dock jammed"), tr("Filament out")};
        for (int c = 0; c < 4; c++)
            g->addWidget(new QLabel(columns[c]), 0, c);
        for (int n = 0; n < heads; n++) {
            auto *name = new QLabel(tr("%1 (T%2)").arg(n + 1).arg(n));
            name->setToolTip(tr("Tool head %1 on the printer's screen; T%2 in G-code, head%2 on the command line").arg(n + 1).arg(n));
            g->addWidget(name, n + 1, 0);

            auto *where = new QComboBox;
            where->addItems({tr("In its dock"), tr("On the carriage"), tr("Taken away")});
            where->setItemData(0, tr("Put back into its dock by hand"), Qt::ToolTipRole);
            where->setItemData(1, tr("Put onto the carriage by hand, wherever the carriage is. The carriage holds one head: "
                                     "a head that was on it is then in its own dock."), Qt::ToolTipRole);
            where->setItemData(2, tr("Taken out of the printer, from its dock or off the carriage: its dock is empty, "
                                     "and the printer cannot pick it up"), Qt::ToolTipRole);
            where->setToolTip(tr("Where this tool head is. The printer's own tool changes move it between its dock and the carriage; "
                                 "choosing a place here moves it by hand, and the printer finds out by its sensors."));
            connect(where, &QComboBox::activated, this, [this, n](int place) {
                send(place == 1 ? QStringLiteral("tool=%1").arg(n) : QStringLiteral("head%1=%2").arg(n).arg(place == 2 ? "out" : "in"));
            });
            g->addWidget(where, n + 1, 1);
            places << where;

            auto *jam = new QCheckBox;
            jam->setToolTip(tr("This dock's latch neither takes hold nor lets go: the carriage comes away without the head, "
                               "or keeps the one it brought. The printer's pick-up or return then fails its check."));
            connect(jam, &QCheckBox::clicked, this, [this, n](bool yes) { send(QStringLiteral("dock%1=%2").arg(n).arg(yes ? "jam" : "ok")); });
            g->addWidget(jam, n + 1, 2, Qt::AlignHCenter);
            jams << jam;

            auto *out = new QCheckBox;
            out->setToolTip(tr("The filament pulled out of this head: its filament sensor sees none"));
            connect(out, &QCheckBox::clicked, this, [this, n](bool yes) { send(QStringLiteral("filament%1=%2").arg(n).arg(yes ? "out" : "in")); });
            g->addWidget(out, n + 1, 3, Qt::AlignHCenter);
            filaments << out;
        }
        g->setColumnStretch(4, 1);
        outer->addLayout(g);

        mains = new QCheckBox(tr("Mains cut"));
        mains->setToolTip(tr("The power from the wall is gone. Only the printer's signal that watches the mains is cut here - "
                             "the emulated printer itself goes on running - so its power-loss handling can be watched: "
                             "during a print it saves where it was and stops."));
        outer->addWidget(mains);
        connect(mains, &QCheckBox::clicked, this, [this](bool off) { send(off ? "mains=off" : "mains=on"); });
        mainsAct = menu->addAction(mains->text());
        mainsAct->setCheckable(true);
        connect(mainsAct, &QAction::triggered, this, [this](bool off) { send(off ? "mains=off" : "mains=on"); });

        // folded away: each nozzle against the carriage's place
        auto *fold = new QToolButton;
        fold->setText(tr("Nozzle offsets (advanced)"));
        fold->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        fold->setArrowType(Qt::RightArrow);
        fold->setCheckable(true);
        fold->setAutoRaise(true);
        outer->addWidget(fold, 0, Qt::AlignLeft);
        auto *folded = new QWidget;
        auto *fl = new QVBoxLayout(folded);
        fl->setContentsMargins(0, 0, 0, 0);
        auto *og = new QGridLayout;
        const QString axes[] = {tr("Head"), tr("X, mm"), tr("Y, mm"), tr("Z, mm")};
        for (int c = 0; c < 4; c++)
            og->addWidget(new QLabel(axes[c]), 0, c);
        for (int n = 0; n < heads; n++) {
            og->addWidget(new QLabel(tr("%1 (T%2)").arg(n + 1).arg(n)), n + 1, 0);
            for (int k = 0; k < 3; k++) {
                auto *s = new QDoubleSpinBox;
                s->setRange(-5, 5);
                s->setDecimals(3);
                s->setSingleStep(0.01);
                s->setKeyboardTracking(false);      // a typed figure counts when it is finished
                connect(s, &QDoubleSpinBox::valueChanged, this, [this, n](double) {
                    if (setting)
                        return;
                    send(QStringLiteral("head%1_offset=%2/%3/%4").arg(n).arg(offsets[n * 3]->value(), 0, 'f', 3)
                             .arg(offsets[n * 3 + 1]->value(), 0, 'f', 3).arg(offsets[n * 3 + 2]->value(), 0, 'f', 3));
                });
                og->addWidget(s, n + 1, k + 1);
                offsets << s;
            }
        }
        og->setColumnStretch(4, 1);
        fl->addLayout(og);
        auto *about = new QLabel(tr("Where each nozzle really sits against the place the carriage holds its head at: what the printer's "
                                    "offset calibration measures. Changing one is bending that head a little; the printer goes on "
                                    "using the offsets it measured last until it calibrates again."));
        about->setWordWrap(true);
        about->setEnabled(false);
        fl->addWidget(about);
        folded->hide();
        outer->addWidget(folded);
        connect(fold, &QToolButton::toggled, this, [fold, folded](bool open) {
            fold->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
            folded->setVisible(open);
        });
    }

    // the simulated machine's status ("printer"): the controls follow it
    void sync(const QJsonObject &p)
    {
        const QJsonObject d = p["docks"].toObject();
        const QJsonArray at = d["at"].toArray(), jammed = d["jammed"].toArray(), fil = d["filament"].toArray(), off = d["offsets"].toArray();
        plateOff = !d["plate"].toBool(true);
        plate->setChecked(plateOff);
        plateAct->setChecked(plateOff);
        for (qsizetype n = 0; n < places.size(); n++) {
            const QString a = at.at(n).toString();
            const int place = a == "carriage" ? 1 : a == "out" ? 2 : 0;
            // (not under a list the user has open: the choice would jump)
            if (places[n]->currentIndex() != place && !places[n]->view()->isVisible())
                places[n]->setCurrentIndex(place);
            jams[n]->setChecked(jammed.at(n).toBool());
            // (an emulator that does not say it yet: left as it is, and said so)
            filaments[n]->setEnabled(n < fil.size());
            if (n < fil.size())
                filaments[n]->setChecked(!fil.at(n).toBool());
            else
                filaments[n]->setToolTip(tr("This printer's emulator does not report its heads' filament: start it again with this version's emulators"));
        }
        const bool known = p.contains("mains");
        mains->setEnabled(known);
        mainsAct->setEnabled(known);
        if (known) {
            mains->setChecked(!p["mains"].toBool());
            mainsAct->setChecked(!p["mains"].toBool());
        } else {
            mains->setToolTip(tr("This printer's emulator does not report its mains: start it again with this version's emulators"));
        }
        setting = true;
        for (qsizetype i = 0; i < offsets.size(); i++)
            if (!offsets[i]->hasFocus())
                offsets[i]->setValue(off.at(i / 3).toArray().at(i % 3).toDouble());
        setting = false;
        showHint();
    }

    // What the firmware waits for a hand to do, as the core read it from the printer (the job
    // status's "asks", moonraker.rs asks_of: {"step", "plate": "off"|"on", "soon", "heads"};
    // empty: nothing).
    void asked(const QJsonObject &asks)
    {
        const QString step = asks["step"].toString();
        if (step != askStep) {
            askStep = step;
            askSince.restart();
        }
        askPlate = asks["plate"].toString();
        askSoon = asks["soon"].toBool();
        askHeads.clear();
        for (const auto &v : asks["heads"].toArray())
            askHeads << v.toInt();
        showHint();
    }

    // nothing is known of the firmware (the printer is off, or its Moonraker does not answer)
    void forget() { asked(QJsonObject()); }

private:
    void showHint()
    {
        QStringList lines;
        // "soon": the step after which the screen asks, which between two heads lasts a moment only
        const bool lasted = !askSoon || askSince.elapsed() >= 6000;
        bool forPlate = false;
        if (askPlate == "off" && !plateOff && lasted) {
            forPlate = true;
            lines << (askStep == "plate_detection_error"
                          ? tr("<b>The printer is asking for the build plate to be taken off</b>: its offset calibration checked and found "
                               "the plate still on the bed. Tick \"Build plate taken off the bed\" below, then let it try again.")
                          : tr("<b>The printer is asking for the build plate to be taken off</b> (its offset calibration: "
                               "\"Remove the PEI sheet\"). Tick \"Build plate taken off the bed\" below, then tap Next on its screen."));
        } else if (askPlate == "on" && plateOff) {
            forPlate = true;
            lines << tr("<b>The printer is asking for the build plate to be put back</b> (its offset calibration is done). "
                        "Untick \"Build plate taken off the bed\" below, then tap Next on its screen.");
        }
        // a head the firmware says is detached, while it is taken away here (its list keeps the error afterwards)
        for (qsizetype n = 0; n < places.size(); n++) {
            const bool away = askHeads.contains(int(n)) && places[n]->currentIndex() == 2;
            if (away)
                lines << tr("<b>The printer is asking for tool head %1 to be put back into its dock</b> (\"Toolhead %1 detached\"). "
                            "Choose \"In its dock\" for head %1 below.").arg(n + 1);
            QFont f = places[n]->font();
            f.setBold(away);
            places[n]->setFont(f);
        }
        hint->setText(lines.join("<br>"));
        hint->setVisible(!lines.isEmpty());
        QFont f = plate->font();
        f.setBold(forPlate);
        plate->setFont(f);
    }

    std::function<void(const QString &)> send;
    QLabel *hint;
    QCheckBox *plate, *mains;
    QAction *plateAct, *mainsAct;
    QList<QComboBox *> places;
    QList<QCheckBox *> jams, filaments;
    QList<QDoubleSpinBox *> offsets;    // three a head: x, y, z
    bool setting = false, plateOff = false, askSoon = false;
    QString askStep, askPlate;
    QList<int> askHeads;                // heads the firmware says are detached
    QElapsedTimer askSince;
};
