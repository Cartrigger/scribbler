// "Measure this computer's timing": runs `scribbler timing --emulators` as the window runs a
// printer - a program of its own, started by this one - and shows what it writes, to copy or
// save. What a program is given for its waits depends on who started it (on macOS above all:
// a program started from a terminal and one started by an application are timed differently),
// so the numbers that count for a printer are the ones measured from here.
#pragma once
#include <QtWidgets>
#include <QProcess>

// The command line tool: beside this program (in a macOS bundle and in the packages), or in the
// source tree's host/target/release when this is a build from source.
inline QString timingTool()
{
    const QString dir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_WIN
    const QString file = QStringLiteral("scribbler.exe");
#else
    const QString file = QStringLiteral("scribbler");
#endif
    for (const QString &p : { dir + "/scribbler-cli", dir + "/" + file, dir + "/../../host/target/release/" + file, dir + "/../../../../../host/target/release/" + file }) {
        if (QFileInfo(p).isFile() && QFileInfo(p).canonicalFilePath() != QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath())
            return p;
    }
    return QString();
}

class TimingDialog : public QDialog
{
public:
    // saveTo: write the table there when done and close (the window started with --timing FILE)
    explicit TimingDialog(QWidget *parent = nullptr, const QString &saveTo = QString()) : QDialog(parent), saveTo(saveTo)
    {
        setWindowTitle(tr("This computer's timing"));
        resize(1100, 640);
        auto *l = new QVBoxLayout(this);
        note = new QLabel(tr("Measuring: how exact this computer's waits are, and two controller chips' emulators at rest. A minute or two (longer on macOS)…"));
        note->setWordWrap(true);
        l->addWidget(note);
        text = new QPlainTextEdit;
        text->setReadOnly(true);
        text->setLineWrapMode(QPlainTextEdit::NoWrap);
        text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        l->addWidget(text, 1);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        auto *copy = buttons->addButton(tr("Copy"), QDialogButtonBox::ActionRole);
        auto *save = buttons->addButton(tr("Save…"), QDialogButtonBox::ActionRole);
        l->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(copy, &QPushButton::clicked, this, [this] { QGuiApplication::clipboard()->setText(text->toPlainText()); });
        connect(save, &QPushButton::clicked, this, [this] {
            const QString f = QFileDialog::getSaveFileName(this, tr("Save the timing table"), QDir::homePath() + "/scribbler-timing.txt");
            if (!f.isEmpty())
                write(f);
        });

        const QString tool = timingTool();
        if (tool.isEmpty()) {
            finish(tr("The command line tool was not found beside this program."));
            return;
        }
        run = new QProcess(this);
        run->setProcessChannelMode(QProcess::MergedChannels);
        connect(run, &QProcess::readyRead, this, [this] {
            text->moveCursor(QTextCursor::End);
            text->insertPlainText(QString::fromUtf8(run->readAll()));
            text->moveCursor(QTextCursor::End);
        });
        connect(run, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart)
                finish(tr("The command line tool did not start."));
        });
        connect(run, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) {
            finish(code == 0 ? tr("Done. Started by this window, as a printer's emulators are; when reporting a slow printer, send this table.")
                             : tr("The measurement ended with an error (see the last lines)."));
        });
        text->appendPlainText(tr("(started by the window: %1, in front: %2)\n").arg(QCoreApplication::applicationFilePath(), QGuiApplication::applicationState() == Qt::ApplicationActive ? "yes" : "no"));
        run->start(tool, { "timing", "--emulators", "--seconds", "6" });
    }
    ~TimingDialog() override
    {
        if (run && run->state() != QProcess::NotRunning) {
            run->kill();
            run->waitForFinished(3000);
        }
    }

private:
    void write(const QString &file)
    {
        QFile f(file);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            f.write(text->toPlainText().toUtf8());
    }
    void finish(const QString &said)
    {
        note->setText(said);
        if (!saveTo.isEmpty()) {
            text->appendPlainText(tr("(in front at the end: %1)").arg(QGuiApplication::applicationState() == Qt::ApplicationActive ? "yes" : "no"));
            write(saveTo);
            QTimer::singleShot(0, this, [this] { done(0); });
        }
    }

    QString saveTo;
    QLabel *note;
    QPlainTextEdit *text;
    QProcess *run = nullptr;
};
