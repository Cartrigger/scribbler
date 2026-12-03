// The printers' sounds on this computer's sound card.
//
// The emulators make no sound: they note what a printer's buzzer does, scribbler-core makes
// samples of it (host/core/src/sound.rs: every printer in one mix, each with its own switch
// and volume), and SoundOut here hands those samples to the sound card with Qt Multimedia's
// QAudioSink - one stream for the whole program, opened when a printer first has something to
// play and closed again after a while of silence.
//
// Nothing here may break a window: a build without Qt Multimedia (SCRIBBLER_SOUND not
// defined), no sound card, a card that goes away or a stream that fails all end in silence
// and a word in the speaker button's tool tip; a card is looked for again later.
// SCRIBBLER_SOUND_DEVICE=none: no sound card is used (the printers' buzzers are followed all
// the same, so the button still shows a buzzer sounding) - for tests.
//
// SoundButton is a printer window's speaker: a click switches that printer's sound on and
// off, its menu has the volume. What it is set to is the printer's settings "sound" (on|off)
// and "sound_volume" (0..100); a printer that has none takes the launcher's Preferences
// ("Printer sounds", on at volume 40 unless changed: a printer in a window should be heard as
// the one on the desk is, but no louder than a quiet beep).
#pragma once
#include <QtWidgets>
#include <vector>
#include "env.h"
#include "scribbler.h"
#ifdef SCRIBBLER_SOUND
#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QMediaDevices>
#endif

inline bool soundDefaultOn() { return QSettings().value("preferences/printer-sounds", true).toBool(); }
inline int soundDefaultVolume() { return qBound(0, QSettings().value("preferences/printer-sounds-volume", 40).toInt(), 100); }

class SoundOut : public QObject
{
public:
    static SoundOut *get()
    {
        static SoundOut *one = new SoundOut(qApp);
        return one;
    }

    // A printer whose buzzers are to be heard from now on (or no longer); its switch and volume (0..100).
    void add(const QString &id, bool on, int volume)
    {
        if (!ids.contains(id)) {
            ids.insert(id);
            nvm_sound_add(id.toUtf8().constData(), on, volume / 100.0f);
        } else {
            nvm_sound_set(id.toUtf8().constData(), on, volume / 100.0f);
        }
        if (!timer.isActive()) {
            clock.start();
            done = 0;
            timer.start(20);
        }
    }
    void remove(const QString &id)
    {
        if (!ids.remove(id))
            return;
        nvm_sound_remove(id.toUtf8().constData());
        if (ids.isEmpty()) {
            timer.stop();
            close();
        }
    }
    // Whether a buzzer of the printer sounds now, and how many tones it has begun since it was added.
    bool sounding(const QString &id, quint64 *tones = nullptr) const
    {
        uint64_t n = 0;
        const bool on = ids.contains(id) && nvm_sound_heard(id.toUtf8().constData(), &n);
        if (tones)
            *tones = n;
        return on;
    }
    // Why nothing can be heard, or nothing if it can (or was not tried yet).
    QString trouble() const { return why; }

private:
    explicit SoundOut(QObject *parent) : QObject(parent)
    {
        connect(&timer, &QTimer::timeout, this, [this] { tick(); });
#ifndef SCRIBBLER_SOUND
        why = tr("This build of scribbler has no sound output (it was built without Qt Multimedia).");
#else
        if (envValue("SOUND_DEVICE") == "none")
            why = tr("No sound card is used (SCRIBBLER_SOUND_DEVICE=none).");
#endif
    }

    void tick()
    {
#ifdef SCRIBBLER_SOUND
        if (sink) {
            // (an underrun is no failure: nothing was played for a moment)
            if (sink->error() == QAudio::OpenError || sink->error() == QAudio::IOError || sink->error() == QAudio::FatalError) {
                why = tr("The sound card stopped taking sound; it is tried again in a while.");
                close();
                retry.start();
                return;
            }
            const int frame = format.bytesPerFrame();
            qint64 frames = frame > 0 ? sink->bytesFree() / frame : 0;
            frames = qMin<qint64>(frames, format.sampleRate() / 4);
            if (frames <= 0)
                return;
            mono.resize(size_t(frames));
            const bool any = nvm_sound_render(quint32(format.sampleRate()), mono.data(), quint64(frames));
            if (any)
                quiet.start();
            write(frames);
            if (!any && quiet.elapsed() > 10000)
                close();        // (the card may sleep; the next tone opens it again)
            return;
        }
#endif
        // no stream: the buzzers are followed in step with this computer's clock, and a stream is opened when one has something to say
        const int rate = 48000;
        const qint64 due = clock.elapsed() * rate / 1000 - done;
        if (due <= 0)
            return;
        const qint64 frames = qMin<qint64>(due, rate / 4);
        done += due;
        mono.resize(size_t(frames));
        const bool any = nvm_sound_render(rate, mono.data(), quint64(frames));
#ifdef SCRIBBLER_SOUND
        if (any && envValue("SOUND_DEVICE") != "none" && (!retry.isValid() || retry.elapsed() > 5000))
            open();
#else
        Q_UNUSED(any);
#endif
    }

#ifdef SCRIBBLER_SOUND
    void open()
    {
        retry.start();
        const QAudioDevice dev = QMediaDevices::defaultAudioOutput();
        if (dev.isNull()) {
            why = tr("This computer has no sound output.");
            return;
        }
        format = dev.preferredFormat();
        if (format.sampleFormat() == QAudioFormat::Unknown || format.sampleFormat() == QAudioFormat::UInt8)
            format.setSampleFormat(QAudioFormat::Int16);
        if (format.sampleRate() < 8000 || format.channelCount() < 1 || !dev.isFormatSupported(format)) {
            format = QAudioFormat();
            format.setSampleRate(48000);
            format.setChannelCount(2);
            format.setSampleFormat(QAudioFormat::Int16);
            if (!dev.isFormatSupported(format)) {
                why = tr("The sound output \"%1\" takes none of the sample formats scribbler can make.").arg(dev.description());
                return;
            }
        }
        sink = new QAudioSink(dev, format, this);
        sink->setBufferSize(format.bytesForDuration(80000));
        io = sink->start();
        if (!io || sink->error() == QAudio::OpenError || sink->error() == QAudio::FatalError) {
            why = tr("The sound output \"%1\" could not be opened.").arg(dev.description());
            close();
            return;
        }
        why.clear();
        quiet.start();
    }

    // the samples in `mono`, in the card's format, the same on its first two channels
    void write(qint64 frames)
    {
        const int ch = format.channelCount(), bytes = format.bytesPerSample();
        out.resize(frames * ch * bytes);
        out.fill(0);
        char *p = out.data();
        for (qint64 i = 0; i < frames; i++) {
            const float v = qBound(-1.0f, mono[size_t(i)], 1.0f);
            for (int c = 0; c < ch; c++, p += bytes) {
                if (c >= 2)
                    continue;
                switch (format.sampleFormat()) {
                case QAudioFormat::Int16: { const qint16 s = qint16(v * 32767); memcpy(p, &s, 2); break; }
                case QAudioFormat::Int32: { const qint32 s = qint32(v * 2147483000.0f); memcpy(p, &s, 4); break; }
                case QAudioFormat::Float: memcpy(p, &v, 4); break;
                default: break;
                }
            }
        }
        if (io)
            io->write(out);
    }
#endif

    void close()
    {
#ifdef SCRIBBLER_SOUND
        if (sink) {
            sink->stop();
            sink->deleteLater();
            sink = nullptr;
            io = nullptr;
        }
#endif
        clock.start();
        done = 0;
    }

    QSet<QString> ids;
    QTimer timer;
    QElapsedTimer clock, quiet, retry;
    qint64 done = 0;
    std::vector<float> mono;
    QByteArray out;
    QString why;
#ifdef SCRIBBLER_SOUND
    QAudioSink *sink = nullptr;
    QIODevice *io = nullptr;
    QAudioFormat format;
#endif
};

// A printer window's speaker.
class SoundButton : public QToolButton
{
public:
    // save: called with the settings to keep ({"sound": "on"|"off"} or {"sound_volume": n})
    SoundButton(const QString &id, std::function<void(const QJsonObject &)> save, QWidget *parent = nullptr) : QToolButton(parent), id(id), save(std::move(save))
    {
        setObjectName("sound");
        setAutoRaise(true);
        setCheckable(true);
        setPopupMode(QToolButton::MenuButtonPopup);
        auto *menu = new QMenu(this);
        auto *holder = new QWidget;
        auto *hl = new QHBoxLayout(holder);
        hl->setContentsMargins(8, 4, 8, 4);
        hl->addWidget(new QLabel(tr("Volume")));
        slider = new QSlider(Qt::Horizontal);
        slider->setObjectName("sound-volume");
        slider->setRange(0, 100);
        slider->setMinimumWidth(140);
        hl->addWidget(slider);
        auto *wa = new QWidgetAction(menu);
        wa->setDefaultWidget(holder);
        menu->addAction(wa);
        auto *asPrefs = menu->addAction(tr("As the Preferences say"));
        asPrefs->setToolTip(tr("Forgets this printer's own switch and volume: it follows the launcher's Preferences again"));
        setMenu(menu);
        connect(this, &QToolButton::clicked, this, [this](bool checked) {
            on = checked;
            own = true;
            this->save(QJsonObject{{"sound", on ? "on" : "off"}});
            apply();
        });
        connect(slider, &QSlider::valueChanged, this, [this](int v) {
            if (v == volume)
                return;
            volume = v;
            apply();
        });
        connect(slider, &QSlider::sliderReleased, this, [this] { this->save(QJsonObject{{"sound_volume", volume}}); });
        connect(asPrefs, &QAction::triggered, this, [this] {
            own = false;
            this->save(QJsonObject{{"sound", QJsonValue()}, {"sound_volume", QJsonValue()}});
            on = soundDefaultOn();
            volume = soundDefaultVolume();
            apply();
        });
        apply();
    }
    ~SoundButton() override { SoundOut::get()->remove(id); }

    // The printer's settings as its status has them, and whether it is to be heard now (it runs, its window is there).
    void follow(const QJsonObject &settings, bool audible)
    {
        const QJsonValue s = settings["sound"], v = settings["sound_volume"];
        const bool nowOn = s.isString() ? s.toString() == "on" : soundDefaultOn();
        const int nowVolume = v.isDouble() ? qBound(0, v.toInt(), 100) : soundDefaultVolume();
        own = s.isString();
        if (nowOn == on && nowVolume == volume && audible == heard && shown)
            return lamp();
        on = nowOn;
        if (!slider->isSliderDown())
            volume = nowVolume;
        heard = audible;
        apply();
    }

    // For the selftest: "click", "volume N", "say" (what it is at: one line on the standard output).
    void play(const QString &arg)
    {
        if (arg == "click") {
            click();
        } else if (arg.startsWith("volume ")) {
            slider->setValue(arg.mid(7).toInt());
            emit slider->sliderReleased();
        } else {
            quint64 tones = 0;
            const bool now = SoundOut::get()->sounding(id, &tones);
            printf("sound: %s volume %d %s followed=%d tones=%llu sounding=%d trouble=\"%s\"\n", on ? "on" : "off", volume, own ? "own" : "preferences",
                   int(heard), static_cast<unsigned long long>(tones), int(now), qPrintable(SoundOut::get()->trouble()));
            fflush(stdout);
        }
    }

private:
    void apply()
    {
        shown = true;
        auto *out = SoundOut::get();
        if (heard)
            out->add(id, on, volume);
        else
            out->remove(id);
        QSignalBlocker b(slider);
        slider->setValue(volume);
        setChecked(on);
        setIcon(style()->standardIcon(on ? QStyle::SP_MediaVolume : QStyle::SP_MediaVolumeMuted));
        lamp();
    }
    // the tool tip, and the button lit while a buzzer sounds
    void lamp()
    {
        auto *out = SoundOut::get();
        quint64 tones = 0;
        const bool now = heard && out->sounding(id, &tones);
        QString tip = on ? tr("The printer's sounds are on (volume %1): click to switch them off").arg(volume) : tr("The printer's sounds are off: click to hear its buzzer");
        if (!own)
            tip += tr("\nAs the launcher's Preferences say; a click sets it for this printer.");
        if (tones)
            tip += tr("\nIts buzzer has sounded %n time(s) since this window follows it.", nullptr, int(tones));
        if (!out->trouble().isEmpty())
            tip += "\n" + out->trouble();
        setToolTip(tip);
        // (a beep is shorter than the time between two looks: lit for a moment after each one)
        if (tones != counted) {
            counted = tones;
            flash.start();
        }
        const bool show = now || (flash.isValid() && flash.elapsed() < 900);
        if (show != lit) {
            lit = show;
            setStyleSheet(lit ? "QToolButton { background: #ffd24a; border-radius: 3px; }" : QString());
        }
    }

    QString id;
    std::function<void(const QJsonObject &)> save;
    QSlider *slider;
    bool on = soundDefaultOn(), own = false, heard = false, shown = false, lit = false;
    int volume = soundDefaultVolume();
    quint64 counted = 0;
    QElapsedTimer flash;
};
