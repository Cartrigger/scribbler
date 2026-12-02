// Klipper's console in the printer's window, as Mainsail's shows it: what Klipper said (echo and
// "//" lines, RESPOND output, "!!" errors in red) and what it was told, from Moonraker's
// gcode_store, and a line to give it a command (nvm_klipper_messages_json). A printer without
// Moonraker (Creality's own LAN protocol only: the stock K1 family) has no store: there Klipper's
// output comes live from its own socket through our adb (a printer made with adb=), or from its
// log, and the commands sent from this window are shown here as they go.
#pragma once
#include "widgets.h"

class KlipperLog : public QWidget
{
public:
    explicit KlipperLog(const QString &printer, QWidget *parent = nullptr) : QWidget(parent), id(printer)
    {
        auto *l = new QVBoxLayout(this);
        l->setContentsMargins(4, 4, 4, 4);
        text = new QPlainTextEdit;
        text->setReadOnly(true);
        text->setMaximumBlockCount(3000);       // the oldest lines go
        text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        text->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        l->addWidget(text, 1);
        auto *row = new QHBoxLayout;
        line = new QLineEdit;
        line->setPlaceholderText(tr("G-code for Klipper: G28, M115, STATUS …"));
        row->addWidget(line, 1);
        auto *clear = new QPushButton(tr("Clear"));
        row->addWidget(clear);
        l->addLayout(row);
        note = new QLabel;
        note->setWordWrap(true);
        l->addWidget(note);
        connect(clear, &QPushButton::clicked, text, &QPlainTextEdit::clear);
        connect(line, &QLineEdit::returnPressed, this, [this] {
            const QString c = line->text().trimmed();
            if (c.isEmpty())
                return;
            line->clear();
            send(c);
        });
        timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { fetch(); });
        setActive(false);
    }

    // The printer runs and is on a network: ask Moonraker every second or two while the window
    // is shown; else nothing at all.
    void setActive(bool on)
    {
        if (on == active)
            return;
        active = on;
        line->setEnabled(on);
        if (on) {
            timer->start(1500);
            fetch();
        } else {
            timer->stop();
            note->setText(tr("Klipper's messages show here while the printer runs on a network."));
        }
    }

    // A command sent from elsewhere in the window (the Machine panel's Command line), and its answer.
    void sent(const QString &command, const QJsonObject &answer)
    {
        if (!fromStore)         // (Moonraker's store has the command and Klipper's answer itself)
            add(QDateTime::currentDateTime(), "command", command);
        if (!answer["ok"].toBool() && !fromStore)
            add(QDateTime::currentDateTime(), "response", "!! " + answer["error"].toString());
        if (answer["ok"].toBool() && !fromStore) {
            for (const auto &a : answer["answer"].toArray())
                add(QDateTime::currentDateTime(), "response", a.toString());
        }
        fetchSoon();
    }

private:
    void send(const QString &c)
    {
        QByteArray i = id.toUtf8(), g = c.toUtf8();
        if (!fromStore)
            add(QDateTime::currentDateTime(), "command", c);
        async(this, [i, g] { return take(nvm_gcode_json(i.constData(), g.constData())); }, [this](const QJsonObject &r) {
            if (!r["ok"].toBool() && !fromStore)
                add(QDateTime::currentDateTime(), "response", "!! " + r["error"].toString());
            fetchSoon();
        });
        fetchSoon();
    }
    void fetchSoon() { QTimer::singleShot(300, this, [this] { fetch(); }); }
    void fetch()
    {
        if (!active || asking || !window()->isVisible())
            return;
        asking = true;
        QByteArray i = id.toUtf8();
        const double since = last;
        async(this, [i, since] { return take(nvm_klipper_messages_json(i.constData(), since)); }, [this](const QJsonObject &r) {
            asking = false;
            if (!r["ok"].toBool()) {
                fromStore = false;
                note->setText(r["error"].toString());
                timer->setInterval(5000);       // (not up yet, or never: ask seldom)
                return;
            }
            const QString v = r["via"].toString();
            if (v != via) {
                // another way, another clock: from its start
                via = v;
                last = 0;
                note->setText(v == "moonraker" ? tr("From Moonraker's store of Klipper's console")
                              : v == "adb" ? tr("Live from Klipper's own socket, through adb (this printer has no Moonraker)")
                                           : tr("Klipper's log, followed through adb"));
            }
            fromStore = v == "moonraker";
            timer->setInterval(1500);
            for (const auto &v : r["messages"].toArray()) {
                const QJsonObject m = v.toObject();
                const double t = m["time"].toDouble();
                if (t <= last)
                    continue;
                last = t;
                add(QDateTime::fromMSecsSinceEpoch(qint64(t * 1000)), m["type"].toString(), m["message"].toString(), m["error"].toBool());
            }
        });
    }
    // one message: commands after "> " in blue, Klipper's errors in red, the rest as it came
    void add(const QDateTime &when, const QString &type, const QString &message, bool error = false)
    {
        QScrollBar *bar = text->verticalScrollBar();
        const bool atEnd = bar->value() >= bar->maximum() - 4;
        error = error || message.startsWith("!!");
        const QString colour = type == "command" ? "#5fa8ff" : error ? "#ff6b6b" : QString();
        // (web interfaces render a message's own little HTML, as AFC's "<span class=success--text>": here its text)
        QString plain = message;
        plain.remove(QRegularExpression("</?(span|b|i|a|strong|em)\\b[^>]*>"));
        QString body = plain.toHtmlEscaped().replace('\n', "<br>");
        if (type == "command")
            body = "&gt; " + body;
        if (!colour.isEmpty())
            body = QStringLiteral("<span style=\"color:%1;%2\">%3</span>").arg(colour, error ? "font-weight:bold" : "", body);
        text->appendHtml(QStringLiteral("<span style=\"color:#7d8590\">%1</span> %2").arg(when.toString("HH:mm:ss"), body));
        if (atEnd)
            bar->setValue(bar->maximum());
    }

    QString id;
    QPlainTextEdit *text;
    QLineEdit *line;
    QLabel *note;
    QTimer *timer;
    bool active = true, asking = false, fromStore = false;
    double last = 0;        // the time of the last message shown (Moonraker's, or this computer's on the adb way)
    QString via;            // which way they come: moonraker, adb, log
};
