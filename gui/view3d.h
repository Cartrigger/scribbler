// The machine at work in 3D: the printer moving, the plastic it lays down strand by strand.
// Drawn with OpenGL 3.3 core (or OpenGL ES 3), everything as boxes; after tools/printer-view.py.
#pragma once
#include <QtWidgets>
#include <QOpenGLWidget>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QSurfaceFormat>
#include <QMatrix4x4>
#include <QVector2D>
#include <QVector3D>
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>
#include "scribbler.h"
#include "env.h"

class Machine3D : public QOpenGLWidget, protected QOpenGLExtraFunctions
{
public:
    enum View { Corner, Front, Top, Part };

    // Asks for the OpenGL this widget needs. Call before the QApplication is made: macOS gives
    // a core profile only when the default format asks for one.
    static void setDefaultFormat()
    {
        QSurfaceFormat f = QSurfaceFormat::defaultFormat();
        f.setRenderableType(QSurfaceFormat::OpenGL);
        f.setVersion(3, 3);
        f.setProfile(QSurfaceFormat::CoreProfile);
        f.setDepthBufferSize(24);
        f.setSamples(4);
        QSurfaceFormat::setDefaultFormat(f);
    }

    explicit Machine3D(const QString &id, QWidget *parent = nullptr) : QOpenGLWidget(parent)
    {
        motion = nvm_motion_open(id.toUtf8().constData());
        purgeClock.start();
        setMinimumSize(180, 180);
        setCursor(Qt::OpenHandCursor);
        setContextMenuPolicy(Qt::PreventContextMenu);       // the right button moves the picture
        setToolTip(tr("Drag: turn. Shift-drag or right button: move. Wheel: nearer, farther."));
        reshape();
        auto *t = new QTimer(this);
#ifdef Q_OS_WIN
        t->setTimerType(Qt::PreciseTimer);      // (by Windows' clock tick a 40 ms timer comes every 47 ms: widgets.h FineTimers)
#endif
        connect(t, &QTimer::timeout, this, [this] { poll(); });
        t->start(40);
    }
    ~Machine3D() override
    {
        disconnect(lost);
        if (context()) {
            makeCurrent();
            dropGl();
            doneCurrent();
        }
        nvm_motion_close(motion);
    }

    // the bed's size and the height of the build, mm
    void setBed(double x, double y, double z)
    {
        bedX = x > 0 ? x : 220;
        bedY = y > 0 ? y : 220;
        tall = z > 0 ? z : 250;
        reshape();
    }
    // how the machine is built: a box whose head moves in X and Y over a bed that goes down
    // (K1), or a bed moving in Y under a head that moves in X and Z (Ender-3 V3 KE)
    void setKind(bool corexy)
    {
        box = corexy;
        reshape();
    }
    // What the machine looks like: the model's entry in gui/looks.json (models.json's id), or,
    // for a model without one, the plain box or bed slinger its kind of machine gets.
    void setLook(const QString &model)
    {
        lookId = model;
        reshape();
    }
    // What is fitted to it, from the printer's settings: filament boxes (a CFS, "cfs": on or a
    // number) and the feed unit (a CFS nano, "feed_unit"), as the launcher's core counts them.
    void setFitted(const QJsonObject &settings)
    {
        int boxes = 0;
        const QJsonValue c = settings["cfs"];
        if (c.isBool())
            boxes = c.toBool() ? 1 : 0;
        else if (c.isDouble())
            boxes = c.toInt() <= 4 ? c.toInt() : 0;
        else if (c.isString())
            boxes = QStringList{"on", "true", "yes"}.contains(c.toString()) ? 1 : qBound(0, c.toString().toInt(), 4);
        const QJsonValue u = settings["feed_unit"];
        const int unit = u.isBool() ? u.toBool() : u.isString() ? QStringList{"on", "true", "yes", "1"}.contains(u.toString())
                       : u.isDouble() ? u.toInt() == 1 : -1;     // -1: as the model has it (the K3: fitted)
        // the K1 Series CFS Upgrade Kit (its chute and wiper at the back): "cfs_kit": on
        const QJsonValue k = settings["cfs_kit"];
        const bool kit = k.isBool() ? k.toBool() : k.isString() ? QStringList{"on", "true", "yes", "1"}.contains(k.toString()) : k.toInt() == 1;
        if (boxes == cfsBoxes && unit == unitSetting && kit == kitFitted)
            return;
        cfsBoxes = boxes;
        unitSetting = unit;
        kitFitted = kit;
        reshape();
    }
    // A filament selector on the tool head (the SPARKX i8): the angle its disc stands at, degrees.
    void setSelector(double degrees)
    {
        if (degrees == selAngle)
            return;
        selAngle = degrees;
        update();
    }
    // A gantry that hangs on four Z motors over a bed that stands still (the Sovol SV08, after
    // the Voron 2.4): the heights of its four corners, in Klipper's order - front left, back
    // left, back right, front right - as the simulator gives them for a printer whose
    // description has four Z motors.  None: not such a machine.
    void setGantry(const QVector<double> &corners)
    {
        if (corners == gantry)
            return;
        const bool was = flying();
        gantry = corners;
        if (was != flying())
            reshape();
        update();
    }
    // the gantry hangs on four Z motors: the simulator says so, or the look does (a printer that is off)
    bool flying() const { return gantry.size() == 4 || look.flying; }
    // A nozzle changer (the K3): a rack of places along the back, each for one hot end, and
    // where each hot end is now - the number of its place, or the number of places when the
    // head carries it.  No places: the machine has none, and the head is drawn with its own.
    void setChanger(double y, const QVector<double> &x, const QVector<int> &at, bool clampOpen)
    {
        if (y == rackY && x == rackX && at == hotendAt && clampOpen == clamp)
            return;
        rackY = y;
        rackX = x;
        hotendAt = at;
        clamp = clampOpen;
        update();
    }
    // The colour of each hot end's filament (a nozzle changer), 0xRRGGBB, -1 where not known:
    // from the printer's status (its tag board); what it prints says it too (nvm_motion_feeds).
    void setHotendColours(const QVector<qint64> &rgb)
    {
        bool changed = false;
        for (int i = 0; i < rgb.size() && i < 16; i++)
            if (rgb[i] >= 0 && rgb[i] != hotendRgb[i]) {
                hotendRgb[i] = rgb[i];
                changed = true;
            }
        if (changed)
            update();
    }
    // Tool heads that each have a dock (the Snapmaker U1; looks.json changer kind "heads"), from
    // the printer's status: where the carriage stands in each dock (y, x), where each head is
    // (0 in its dock, 1 on the carriage, 2 taken away), the head carried (-1: none).  Which head
    // is carried comes from the printer's record where that says it (its `head` lines, in step
    // with the moves); the status says it for a record that does not, and which heads are away.
    void setDocks(double y, const QVector<double> &x, const QVector<int> &at, int carried)
    {
        if (y == dockY && x == dockX && at == dockAt && carried == dockTool)
            return;
        dockY = y;
        dockX = x;
        dockAt = at;
        dockTool = carried;
        update();
    }
    // The build plate is on the bed, or was taken off by hand (the Snapmaker U1's status says
    // so): without it the bare bed shows, and the look's parts marked "plate" are gone.
    void setPlate(bool on)
    {
        if (on == plateOn)
            return;
        plateOn = on;
        reshape();
        update();
    }
    void clearPlastic()
    {
        nvm_motion_clear(motion);
        poll();
    }
    double filamentUsed() const { return used; }
    bool known() const { return pos[0] >= 0; }

    static QStringList viewNames() { return {tr("Corner"), tr("Front"), tr("Top"), tr("The part")}; }
    // Looks from one of viewNames(). "The part" needs plastic on the bed to look at.
    void setView(int which)
    {
        if (which < Corner || which > Part)
            return;
        if (which == Part) {
            if (!lookAtPart())
                return;
            turned = true;          // it depends on what was printed: not to be redone for a new bed size
        } else {
            applyView(which);
        }
        update();
    }
    // Looks at `point` from `distance` mm, turned `azimuth` about Z and `elevation` up (radians):
    // for pictures (the self-test's SCRIBBLER_CAMERA).
    void setCamera(const QVector3D &point, float distance, float azimuth, float elevation)
    {
        at = point + bedShift();
        dist = distance;
        az = azimuth;
        el = elevation;
        turned = true;
        update();
    }
    // The machine with its moving bed, or only the bed with the part standing still.
    void setShowMachine(bool on) { showMachine = on; update(); }
    bool machineShown() const { return showMachine; }
    // The machine's cosmetic parts (looks.json "faint": the frame, its panels, the screen, the
    // spools ...) drawn as faint shadows, so that nothing hides the print; the bed, the print,
    // the head and what moves stay solid.
    void setSeeThrough(bool on) { seeThrough = on; update(); }
    bool seesThrough() const { return seeThrough; }
    // Colours the plastic by height instead of by layer.
    void setColourByHeight(bool on) { byHeight = on; update(); }
    bool colourByHeight() const { return byHeight; }
    // Shows only the first n layers; all of them when n is negative.
    void showLayersUpTo(int n) { cutAt = n < 0 ? 1e9f : float(n) - 1; update(); }
    int layerCount() const { return int(layers.size()); }
    // the height and the top of the layer being printed, mm; false if there is none yet
    bool topLayer(double *height, double *z) const
    {
        if (layers.empty())
            return false;
        if (height)
            *height = layers.back().h;
        if (z)
            *z = layers.back().z;
        return true;
    }
    quint64 strandCount() const { return nseg + (hasTail ? 1 : 0); }
    // the plastic's colour, each part 0..1
    void setPlasticColour(const QColor &c)
    {
        const float rgb[3] = {float(c.redF()), float(c.greenF()), float(c.blueF())};
        memcpy(plasticColour, rgb, sizeof rgb);
        for (size_t i = 0; i < plastic.count(); i++)
            if (!strandFeed[i])     // (strands of a known filament keep its colour)
                memcpy(&plastic.data[i * STRIDE + 8], rgb, sizeof rgb);
        plastic.sent = 0;
        update();
    }
    // called when the number of layers changed (for a slider of them)
    std::function<void(int)> layersChanged;

    QSize sizeHint() const override { return {300, 300}; }

protected:
    static constexpr int STRIDE = 12;       // floats for one box: a, b, width and height, colour and layer

    // The shapes a box can be drawn as: a box; a cylinder; a purge's coil of filament, finely,
    // plainly or coarsely made (the unit coil: about 1 across in x and y, standing on z 0, about
    // 0.8 high; the coarse one for coils seen from far, where a fine one's many small triangles
    // cost the software renderer much and show nothing more).
    enum Mesh : quint8 { Cube, Cylinder, CoilFine, CoilPlain, CoilTiny, MESHES };
    // A growing list of boxes, and its copy on the graphics card. Round ones are drawn as
    // cylinders along a-b, as wide and as high as a box would be (a disc, a spool, a rod).
    // Coils: a to b is the coil's x (b - a turns it about Z), w its y, h its height; a is the
    // middle of its foot.
    struct Boxes {
        explicit Boxes(bool roundOnes = false) : round(roundOnes), mesh(roundOnes ? Cylinder : Cube) {}
        explicit Boxes(Mesh m) : round(m != Cube), mesh(m) {}
        std::vector<float> data;
        bool round;
        Mesh mesh;
        GLuint buf = 0, vao = 0;
        size_t cap = 0, sent = 0;           // boxes the card's buffer has room for; boxes it has
        size_t count() const { return data.size() / STRIDE; }
        void clear() { data.clear(); sent = 0; }
        // from a to b, so wide, so high, hanging below the line a-b; layer -1 for the machine
        void add(const QVector3D &a, const QVector3D &b, float w, float h, const float *rgb, float layer)
        {
            const float v[STRIDE] = {a.x(), a.y(), a.z(), b.x(), b.y(), b.z(), w, h, rgb[0], rgb[1], rgb[2], layer};
            data.insert(data.end(), v, v + STRIDE);
        }
    };
    struct Layer { float z, h; };

    // ---- what the printer did ----
    void poll()
    {
        quint32 e = 0;
        uint64_t n = 0;
        float t[7];
        double p[7];
        hasTail = nvm_motion_poll(motion, &e, &n, p, &used, t);
        bool changed = e != epoch || n != nseg || hasTail || memcmp(p, pos, sizeof p) != 0;
        memcpy(pos, p, sizeof p);
        memcpy(tail, t, sizeof t);
        size_t before = layers.size();
        if (e != epoch) {
            epoch = e;
            plastic.clear();
            strandFeed.clear();
            nPurges = 0;
            purgeAt.clear();
            purgeFeed.clear();
            purgeEnded.clear();
            placed = 0;
            layers.clear();
            lifted = false;
            nseg = 0;
            zmax = 0.4f;
        }
        if (n > nseg) {
            std::vector<float> fresh(size_t(n - nseg) * 7);
            std::vector<quint32> feeds(size_t(n - nseg), 0);
            uint64_t got = nvm_motion_strands(motion, nseg, n - nseg, fresh.data());
            nvm_motion_feeds(motion, nseg, got, feeds.data());
            for (uint64_t i = 0; i < got; i++) {
                addStrand(plastic, fresh.data() + i * 7, false, feeds[i]);
                strandFeed.push_back(feeds[i]);
                const quint32 f = (feeds[i] >> 24) & 0x7f;
                if (f >= 65 && f < 65 + 16 && (feeds[i] >> 31))
                    hotendRgb[f - 65] = feeds[i] & 0xffffff;
            }
            nseg += got;
        }
        tailFeed = nvm_motion_feed_now(motion);
        {   // a known colour of the filament in the nozzle is its hot end's or tool head's (before it prints, too)
            const quint32 f = (tailFeed >> 24) & 0x7f;
            if (f >= 65 && f < 65 + 16 && (tailFeed >> 31) && hotendRgb[f - 65] != qint64(tailFeed & 0xffffff)) {
                hotendRgb[f - 65] = tailFeed & 0xffffff;
                changed = true;
            }
        }
        {   // tool heads with docks: the head on the carriage, the dock it stands in, as the record has them
            int h[3] = {0, -1, -1};
            h[0] = nvm_motion_head(motion, &h[1], &h[2]);
            if (memcmp(h, recordHead, sizeof h) != 0) {
                memcpy(recordHead, h, sizeof h);
                changed = true;
            }
        }
        const quint64 np = nvm_motion_purge_count(motion);
        if (np > nPurges) {
            // purges that ended since: they come off the nozzle and fall now - unless many came
            // at once (a window opened on a printer that has purged, a replay): those lie already
            const size_t from = size_t(nPurges), n = size_t(np - nPurges);
            purgeAt.resize((from + n) * 4);
            purgeFeed.resize(from + n);
            nvm_motion_purges(motion, from, n, purgeAt.data() + from * 4, purgeFeed.data() + from);
            const qint64 now = purgesSeen && n <= 8 ? purgeClock.elapsed() : -1;
            purgeEnded.resize(from + n, now);
            nPurges = np;
            changed = true;
        }
        purgesSeen = true;
        // the purge going on now, hanging from the nozzle
        float lp[4] = {};
        const bool lv = nvm_motion_purge_now(motion, lp) != 0;
        if (lv != live || (lv && memcmp(lp, liveAt, sizeof lp) != 0))
            changed = true;
        live = lv;
        memcpy(liveAt, lp, sizeof lp);
        if (falling)
            changed = true;
        if (layers.size() != before && layersChanged)
            layersChanged(int(layers.size()));
        if (changed || stats.on)
            update();
    }

    // the layer a strand belongs to; a new one when the nozzle was lifted
    int layerOf(const float *s, bool peek)
    {
        if (!lifted || std::fabs(s[5] - curLift) > 0.08f) {
            if (peek)
                return int(layers.size());      // the strand being laid starts a layer that is not counted yet
            float h = layers.empty() ? s[4] : s[4] - layers.back().z;
            if (!(h > 0.04f && h < 0.8f))
                h = layers.empty() ? 0.2f : layers.back().h;
            layers.push_back({s[4], h});
            curLift = s[5];
            lifted = true;
        }
        return int(layers.size()) - 1;
    }
    // The colour of a filament (nvm_motion_feeds' word): its own where known; else a filament
    // box's slot's or a hot end's usual one; else the plastic's.
    void feedColour(quint32 w, float *rgb) const
    {
        static const float slot[4][3] = {{0.90f, 0.22f, 0.21f}, {0.12f, 0.53f, 0.90f}, {0.99f, 0.85f, 0.21f}, {0.93f, 0.93f, 0.93f}};
        static const float hotend[6][3] = {{0.85f, 0.70f, 0.15f}, {0.86f, 0.86f, 0.88f}, {0.55f, 0.56f, 0.60f},
                                           {0.45f, 0.30f, 0.85f}, {0.30f, 0.70f, 0.40f}, {0.80f, 0.25f, 0.22f}};
        const quint32 feed = (w >> 24) & 0x7f;
        if (w >> 31) {
            rgb[0] = float((w >> 16) & 0xff) / 255, rgb[1] = float((w >> 8) & 0xff) / 255, rgb[2] = float(w & 0xff) / 255;
            // (a white filament a little grey, so that its layers and edges still show under the light)
            const float m = qMax(rgb[0], qMax(rgb[1], rgb[2]));
            if (m > 0.9f)
                for (int k = 0; k < 3; k++)
                    rgb[k] *= 0.9f / m;
        } else if (feed >= 65 && int(feed - 65) < look.tools.rgb.size()) {
            const QColor &c = look.tools.rgb[int(feed - 65)];      // a tool head's usual filament (the look's)
            rgb[0] = float(c.redF()), rgb[1] = float(c.greenF()), rgb[2] = float(c.blueF());
        } else if (feed >= 65) {
            memcpy(rgb, hotend[(feed - 65) % 6], 3 * sizeof(float));
        } else if (feed >= 1) {
            memcpy(rgb, slot[(feed - 1) % 4], 3 * sizeof(float));
        } else {
            memcpy(rgb, plasticColour, 3 * sizeof(float));
        }
    }
    // One box for a strand: as high as its layer, as wide as the filament that went into it makes
    // it, in its filament's colour.
    void addStrand(Boxes &to, const float *s, bool peek, quint32 feed)
    {
        const float filamentArea = 3.14159265f * 0.875f * 0.875f;     // filament of 1.75 mm
        int l = layerOf(s, peek);
        float h = layers.empty() ? 0.2f : layers[size_t(qMin(l, int(layers.size()) - 1))].h;
        float len = std::hypot(s[2] - s[0], s[3] - s[1]);
        float w = qBound(0.15f, s[6] * filamentArea / (qMax(len, 0.05f) * h), 1.6f);
        float rgb[3];
        feedColour(feed, rgb);
        to.add({s[0], s[1], s[4]}, {s[2], s[3], s[4]}, w, h, rgb, float(l));
        zmax = qMax(zmax, s[4]);
    }

    // ---- the machine ----
    // how far the bed, and the plastic on it, is from where the firmware counts it: the KE's bed
    // moves in Y under the head, the K1's comes up to a nozzle that stays at the top
    QVector3D bedShift() const
    {
        if (!showMachine)
            return {};
        const QVector3D p = head();
        if (flying())
            return {};              // the bed stands still: the head comes to it
        return box ? QVector3D(0, 0, float(tall) - p.z()) : QVector3D(0, float(bedY) / 2 - p.y(), 0);
    }
    // where the firmware has the nozzle; before anything is known: over the middle, a little up
    QVector3D head() const
    {
        return known() ? QVector3D(float(pos[1]), float(pos[2]), float(pos[3])) : QVector3D(float(bedX) / 2, float(bedY) / 2, 20);
    }

    // ---- what the machine looks like: gui/looks.json (its head says how a look is written) ----
    // What a part is fixed to: the frame, the bed, the gantry (the bridge that carries the head
    // in Y on a box, the X beam that rides up and down on a bed slinger), the head, or a
    // selector disc on the head that turns.
    enum Anchor : quint8 { OnFrame, OnBed, OnGantry, OnHead, OnSelector };
    // one box of a look, as Boxes::add takes it (from a to b, so wide, so high), its ends in
    // their anchors' coordinates
    struct Bar {
        QVector3D a, b;
        float w, h;
        float rgb[3];
        quint8 on, toOn;
        bool round = false;         // a cylinder (discs, spools), not a box
        bool faint = false;         // a cosmetic part: drawn see-through when the window asks for it
        bool tint = false;          // col "filament": in the colour of its tool head's filament (a changer of kind "heads")
        bool plate = false;         // "plate": true - a part of the build plate, gone when that is taken off (setPlate)
    };
    // the parts of a look that stand still: boxes and round ones, those on top of the frame last
    struct Still {
        Boxes box, round{true};
        size_t boxLow = 0, roundLow = 0;    // the parts before those on top
        void clear() { box.clear(); round.clear(); boxLow = roundLow = 0; }
        void add(const Bar &b) { (b.round ? round : box).add(b.a, b.b, b.w, b.h, b.rgb, -1); }
        void markLow() { boxLow = box.count(); roundLow = round.count(); }
    };
    struct Look {
        bool flying = false, unitDefault = false;
        float floor = -70, top = 370;
        QVector3D origin;           // the frame's front left corner in the world (its z: the world's)
        QVector3D selector;         // the selector disc's middle, from the nozzle
        float railX[2] = {0, 0}, railY[2] = {0, 0}, up = 62;  // a flying gantry: where its corners ride, how high over the nozzle
        QVector<double> rackX;      // a nozzle changer's rack, while the simulator gives none
        double rackY = 0;
        std::vector<Bar> moving;    // the parts on the bed, the gantry and the head
        bool ownHead = false;       // the look draws the head (else: the plain block)
        // the chutes purges go into: where the nozzle stands over each (the firmware's X and Y),
        // the middle of the pile's foot under it (the world's); how wide a pile spreads; whether
        // the waste shows (false: it goes where it cannot be seen)
        struct Chute { QVector2D at; QVector3D pile; };
        QVector<Chute> chutes;
        float spread = 12;
        bool pileShown = true;
        QVector3D lo, hi;           // what the frame takes up, for the camera
        // Tool heads that each have a dock (changer kind "heads", the Snapmaker U1): the docks
        // (the carriage's X in each and their Y, the firmware's), how far sideways of that the
        // carriage holds the head (latched: where a docked head's nozzle is), each head's parts
        // from its nozzle, its usual filament colour, and the tubes that follow each head: from
        // a point of the frame (the world's) up `rise` and down to a point of the head (from
        // its nozzle), one of each for each head.
        struct Tube { QVector<QVector3D> from, to; float rise, w; float rgb[3]; bool tint; };
        struct Tools {
            bool on = false;
            QVector<double> x;
            double y = 0;
            QVector<float> latch;
            std::vector<std::vector<Bar>> parts;
            QVector<QColor> rgb;
            std::vector<Tube> tubes;
        } tools;
        float plate[3] = {0.17f, 0.19f, 0.22f}, plateLine[3] = {0.27f, 0.30f, 0.35f};    // the bed's plate and the lines on it
        float corner[2] = {-0.62f, 0.36f};  // the corner view: turned about Z, looking down (radians)
    } look;
    QHash<QString, float> vars;     // W, D, H, BX, BY, BZ ... while a look is read

    // looks.json: the one built in, or $SCRIBBLER_LOOKS (to try a look without building)
    static QJsonObject lookFile()
    {
        const QString name = envSet("LOOKS") ? envValue("LOOKS") : QStringLiteral(":/looks.json");
        QFile f(name);
        QJsonParseError e{};
        const QJsonDocument d = f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll(), &e) : QJsonDocument();
        if (!d.isObject())
            qWarning("Machine3D: %s: %s", qPrintable(name), qPrintable(f.isOpen() ? e.errorString() : f.errorString()));
        return d.object();
    }
    // A look with what it is "like" filled in: "parts" replaces the parts it is like, "more"
    // adds to them, "drop" takes those of these names away, "colours" are merged, every other
    // key replaces.
    static QJsonObject resolve(const QJsonObject &looks, const QString &id, int depth)
    {
        const QJsonObject me = looks[id].toObject();
        QJsonObject out = depth < 8 && me.contains("like") ? resolve(looks, me["like"].toString(), depth + 1) : QJsonObject();
        QJsonArray parts = me.contains("parts") ? me["parts"].toArray() : out["parts"].toArray();
        for (const auto &p : me["more"].toArray())
            parts.append(p);
        const QJsonArray drop = me["drop"].toArray();
        if (!drop.isEmpty()) {
            QJsonArray kept;
            for (const auto &p : parts)
                if (!drop.contains(p.toObject()["name"]))
                    kept.append(p);
            parts = kept;
        }
        QJsonObject colours = out["colours"].toObject();
        const QJsonObject mine = me["colours"].toObject();
        for (auto i = mine.begin(); i != mine.end(); ++i)
            colours[i.key()] = i.value();
        for (auto i = me.begin(); i != me.end(); ++i)
            if (!QStringList{"like", "parts", "more", "drop", "colours"}.contains(i.key()))
                out[i.key()] = i.value();
        out["parts"] = parts;
        out["colours"] = colours;
        return out;
    }
    // A number of a look: a number, or a little sum of numbers and names ("W-20", "BZ+62",
    // "(D-BY)/2"): + - * / and brackets.
    struct Calc {
        const QHash<QString, float> &v;
        const QString s;
        int i = 0;
        QChar at()
        {
            while (i < s.size() && s[i].isSpace())
                i++;
            return i < s.size() ? s[i] : QChar();
        }
        float sum()
        {
            float x = product();
            for (QChar c = at(); c == '+' || c == '-'; c = at()) {
                i++;
                x += c == '+' ? product() : -product();
            }
            return x;
        }
        float product()
        {
            float x = unit();
            for (QChar c = at(); c == '*' || c == '/'; c = at()) {
                i++;
                const float y = unit();
                x = c == '*' ? x * y : y != 0 ? x / y : 0;
            }
            return x;
        }
        float unit()
        {
            const QChar c = at();
            if (c == '-') {
                i++;
                return -unit();
            }
            if (c == '(') {
                i++;
                const float x = sum();
                if (at() == ')')
                    i++;
                return x;
            }
            int j = i;
            if (c.isDigit() || c == '.') {
                while (j < s.size() && (s[j].isDigit() || s[j] == '.'))
                    j++;
                const float x = s.mid(i, j - i).toFloat();
                i = j;
                return x;
            }
            while (j < s.size() && (s[j].isLetterOrNumber() || s[j] == '_'))
                j++;
            const QString name = s.mid(i, j - i);
            i = j > i ? j : i + 1;          // (a character it does not know is passed over)
            return v.value(name);
        }
    };
    float num(const QJsonValue &x, float otherwise = 0) const
    {
        if (x.isDouble())
            return float(x.toDouble());
        if (x.isString()) {
            Calc c{vars, x.toString()};
            return c.sum();
        }
        return otherwise;
    }
    QVector3D vec(const QJsonValue &x) const
    {
        const QJsonArray a = x.toArray();
        return {num(a.at(0)), num(a.at(1)), num(a.at(2))};
    }
    // The sides of a box along `along` as the drawing program makes them (see the vertex shader).
    static void sidesOf(const QVector3D &along, QVector3D &side, QVector3D &up)
    {
        const QVector3D u = std::fabs(along.z()) > 0.99f ? QVector3D(0, 1, 0) : QVector3D(0, 0, 1);
        side = QVector3D::crossProduct(u, along).normalized();
        up = QVector3D::crossProduct(along, side);
    }
    // a box with its middle at c, len long along `along`, across wide and high high across it
    static Bar centred(const QVector3D &c, const QVector3D &along, float len, float across, float high)
    {
        QVector3D side, up;
        sidesOf(along, side, up);
        const QVector3D o = c + up * (high / 2);
        return {o - along * (len / 2), o + along * (len / 2), across, high, {}, 0, 0};
    }

    // One part of a look, as boxes: see looks.json's head for the kinds.
    void addPart(const QJsonObject &p, Anchor dflt, const QHash<QString, QColor> &pal, std::vector<Bar> &out) const
    {
        static const QHash<QString, Anchor> anchors = {{"frame", OnFrame}, {"bed", OnBed}, {"gantry", OnGantry}, {"head", OnHead}, {"selector", OnSelector}};
        const Anchor on = anchors.value(p["on"].toString(), dflt);
        const Anchor toOn = anchors.value(p["to_on"].toString(), on);
        const QString name = p["col"].toString("frame");
        const bool tint = name == "filament";       // (until its head's filament is known: a clear tube's pale grey)
        const QColor col = tint ? QColor(201, 204, 208) : pal.contains(name) ? pal[name] : QColor(name).isValid() ? QColor(name) : QColor(110, 115, 125);
        const size_t first = out.size();
        const QString kind = p["kind"].toString("box");
        // a round thing: a cylinder r in radius, t thick, about the axis through c
        auto disc = [&](const QVector3D &c, float r, float t, const QString &axis) {
            const QVector3D n = axis == "z" ? QVector3D(0, 0, 1) : axis == "y" ? QVector3D(0, 1, 0) : QVector3D(1, 0, 0);
            QVector3D side, up;
            sidesOf(n, side, up);
            Bar b{c + up * r - n * (t / 2), c + up * r + n * (t / 2), 2 * r, 2 * r, {}, 0, 0};
            b.round = true;
            out.push_back(b);
        };
        if (kind == "box") {
            const QVector3D c = vec(p["c"]), s = vec(p["s"]);
            const float tilt = qDegreesToRadians(num(p["tilt"])), turn = qDegreesToRadians(num(p["turn"]));
            const float ct = std::cos(turn), st = std::sin(turn);
            if (std::fabs(tilt) < 0.001f) {
                out.push_back(centred(c, {ct, st, 0}, s.x(), s.y(), s.z()));
            } else {        // leaning back by tilt (its top towards +Y), then turned about Z
                const QVector3D upAxis(-st * std::sin(tilt), ct * std::sin(tilt), std::cos(tilt));
                out.push_back(centred(c, upAxis, s.z(), s.x(), s.y()));
            }
        } else if (kind == "tray") {
            // a box open at the top (a waste bin; without its floor, a chute's mouth): walls t thick
            const QVector3D c = vec(p["c"]), s = vec(p["s"]);
            const float t = num(p["t"], 2);
            if (p["floor"].toBool(true))
                out.push_back(centred({c.x(), c.y(), c.z() - s.z() / 2 + t / 2}, {1, 0, 0}, s.x(), s.y(), t));
            for (float sgn : {-1.f, 1.f}) {
                out.push_back(centred({c.x(), c.y() + sgn * (s.y() - t) / 2, c.z()}, {1, 0, 0}, s.x(), t, s.z()));
                out.push_back(centred({c.x() + sgn * (s.x() - t) / 2, c.y(), c.z()}, {0, 1, 0}, s.y() - 2 * t, t, s.z()));
            }
        } else if (kind == "bar") {
            out.push_back({vec(p["from"]), vec(p["to"]), num(p["w"], 10), num(p["h"], 10), {}, 0, 0});
        } else if (kind == "edges") {
            // the twelve edges of a box from one corner to the other, each pr square, inside it
            const QVector3D lo = vec(p["from"]), hi = vec(p["to"]);
            const float pr = num(p["p"], 20), h = pr / 2;
            const float xs[2] = {lo.x() + h, hi.x() - h}, ys[2] = {lo.y() + h, hi.y() - h}, zs[2] = {lo.z() + h, hi.z() - h};
            const bool verticals = p["verticals"].toBool(true), levels[2] = {p["bottom"].toBool(true), p["top"].toBool(true)};
            for (float x : xs)
                for (float y : ys)
                    if (verticals)
                        out.push_back(centred({x, y, (lo.z() + hi.z()) / 2}, {0, 0, 1}, hi.z() - lo.z(), pr, pr));
            for (int k = 0; k < 2; k++) {
                if (!levels[k])
                    continue;
                for (float y : ys)
                    out.push_back(centred({(lo.x() + hi.x()) / 2, y, zs[k]}, {1, 0, 0}, hi.x() - lo.x(), pr, pr));
                for (float x : xs)
                    out.push_back(centred({x, (lo.y() + hi.y()) / 2, zs[k]}, {0, 1, 0}, hi.y() - lo.y() - 2 * pr, pr, pr));
            }
        } else if (kind == "disc") {
            disc(vec(p["c"]), num(p["r"], 10), num(p["t"], 4), p["axis"].toString("x"));
        } else if (kind == "spool") {
            // a spool of filament seen side on: the filament, the flanges either side, the hub
            const QVector3D c = vec(p["c"]);
            const float r = num(p["r"], 100), t = num(p["t"], 65);
            const QString axis = p["axis"].toString("x");
            const QVector3D n = axis == "z" ? QVector3D(0, 0, 1) : axis == "y" ? QVector3D(0, 1, 0) : QVector3D(1, 0, 0);
            disc(c, r * 0.86f, t - 4, axis);     // the filament: in the part's colour
            for (float sgn : {-1.f, 1.f})
                disc(c + n * (sgn * (t / 2 - 1)), r, 2, axis);
            disc(c, r * 0.32f, t + 6, axis);
        } else {
            qWarning("Machine3D: a part of a kind not known: %s", qPrintable(kind));
            return;
        }
        // the parts of a spool other than its filament are the spool's own grey; everything else the part's colour
        const QColor flange = pal.value("spool", QColor(40, 42, 46)), hub = pal.value("hub", QColor(25, 26, 28));
        // cosmetic or not: as the part says, else as the look file says of what it is fixed to
        const bool faint = p.contains("faint") ? p["faint"].toBool() : faintOn.contains(on);
        for (size_t k = first; k < out.size(); k++) {
            QColor c = col;
            if (kind == "spool" && k > first)
                c = k == out.size() - 1 ? hub : flange;
            out[k].rgb[0] = float(c.redF());
            out[k].rgb[1] = float(c.greenF());
            out[k].rgb[2] = float(c.blueF());
            out[k].on = on;
            out[k].toOn = toOn;
            out[k].faint = faint;
            out[k].plate = p["plate"].toBool();
            out[k].tint = tint && !(kind == "spool" && k > first);
        }
        // "mirror": the same again the other way round in X, about the bed's middle (the head's
        // for a part on the head); "repeat": n times, each "step" on from the last
        const size_t made = out.size();
        if (p["mirror"].toBool()) {
            const float m = on == OnBed ? float(bedX) : on == OnFrame || on == OnGantry ? 2 * vars.value("X0") + float(bedX) : 0;
            for (size_t k = first; k < made; k++) {
                Bar b = out[k];
                b.a.setX(m - b.a.x());
                b.b.setX(m - b.b.x());
                out.push_back(b);
            }
        }
        const int n = qBound(1, p["repeat"].toInt(1), 64);
        const QVector3D step = vec(p["step"]);
        const size_t one = out.size();
        for (int r = 1; r < n; r++)
            for (size_t k = first; k < one; k++) {
                Bar b = out[k];
                b.a += step * float(r);
                b.b += step * float(r);
                out.push_back(b);
            }
    }

    // Reads the look again (the model, the bed, the kind of machine or what is fitted changed),
    // puts what stands still in `frameStill` and `faintStill` once, keeps the moving parts for each picture.
    void reshape()
    {
        look = Look();
        placed = 0;         // purges go where this look has its chutes
        for (Still *s : {&frameStill, &faintStill, &bedStill, &headStill})
            s->clear();
        const QJsonObject all = lookFile();
        // which parts are cosmetic (see-through on request): those fixed to what the file's
        // "faint" names, unless a part says "faint" itself
        static const QHash<QString, quint8> anchorNames = {{"frame", OnFrame}, {"bed", OnBed}, {"gantry", OnGantry}, {"head", OnHead}, {"selector", OnSelector}};
        faintOn.clear();
        for (const auto &v : all["faint"].toObject()["on"].toArray())
            if (anchorNames.contains(v.toString()))
                faintOn.insert(anchorNames[v.toString()]);
        const QJsonObject looks = all["looks"].toObject();
        const QString id = looks.contains(lookId) ? lookId : gantry.size() == 4 ? "_flying" : box ? "_box" : "_slinger";
        const QJsonObject L = resolve(looks, id, 0);
        QHash<QString, QColor> pal;
        for (const QJsonObject &cs : {all["colours"].toObject(), L["colours"].toObject()})
            for (auto i = cs.begin(); i != cs.end(); ++i) {
                const QString c = i.value().toString();
                pal[i.key()] = pal.contains(c) ? pal[c] : QColor(c);      // a colour may name another
            }
        const float BX = float(bedX), BY = float(bedY), BZ = float(tall);
        vars = {{"BX", BX}, {"BY", BY}, {"BZ", BZ}};
        const QJsonObject est = L["est"].toObject();      // the look's own names (its estimated figures)
        for (auto i = est.begin(); i != est.end(); ++i)
            if (i.value().isDouble())
                vars[i.key()] = float(i.value().toDouble());
        const QJsonArray o = L["outer"].toArray(), off = L["offset"].toArray();
        const float W = num(o.at(0), BX + 110), D = num(o.at(1), BY + 110), H = num(o.at(2), BZ + 190);
        vars["W"] = W, vars["D"] = D, vars["H"] = H;
        const float base = num(L["base"], 70), dx = num(off.at(0)), dy = num(off.at(1));
        vars["FLOOR"] = -base, vars["TOP"] = H - base, vars["X0"] = W / 2 - dx - BX / 2, vars["Y0"] = D / 2 - dy - BY / 2;
        look.origin = QVector3D(BX / 2 + dx - W / 2, BY / 2 + dy - D / 2, 0);
        look.floor = -base;
        look.top = H - base;
        look.flying = L["frame"].toString() == "flying";
        look.unitDefault = L["unit_default"].toBool();
        const bool unit = cfsBoxes == 0 && (unitSetting < 0 ? look.unitDefault : unitSetting == 1);
        vars["CFS"] = float(cfsBoxes);
        vars["UNIT"] = unit ? 1.f : 0.f;
        const QJsonObject fl = L["flying"].toObject();
        const QJsonArray rails = fl["rails"].toArray();       // in the bed's coordinates: x left, x right, y front, y back
        look.railX[0] = num(rails.at(0), -27), look.railX[1] = num(rails.at(1), BX + 27);
        look.railY[0] = num(rails.at(2), -31), look.railY[1] = num(rails.at(3), BY + 31);
        look.up = num(fl["up"], 62);
        const QJsonObject ch = L["changer"].toObject();
        look.tools.on = ch["kind"].toString() == "heads";       // whole tool heads in docks; else a rack of hot ends
        if (look.tools.on) {
            look.tools.y = num(ch["y"]);
            const QJsonArray latch = ch["latch_x"].toArray();
            for (const auto &x : ch["x"].toArray()) {
                look.tools.latch.append(num(latch.at(look.tools.x.size())));
                look.tools.x.append(num(x));
            }
        } else {
            look.rackY = num(ch["y"]);
            for (const auto &x : ch["x"].toArray())
                look.rackX.append(num(x));
        }
        look.selector = vec(L["selector"]);
        const QJsonObject plate = L["plate"].toObject();      // the bed's plate: its colour, its lines'
        const QPair<const char *, float *> plateCols[] = {{"col", look.plate}, {"lines", look.plateLine}};
        for (const auto &pc : plateCols)
            if (QColor(plate[pc.first].toString()).isValid()) {
                const QColor c(plate[pc.first].toString());
                pc.second[0] = float(c.redF()), pc.second[1] = float(c.greenF()), pc.second[2] = float(c.blueF());
            }
        const QJsonArray corner = L["camera"].toObject()["corner"].toArray();
        if (corner.size() == 2)
            look.corner[0] = num(corner.at(0)), look.corner[1] = num(corner.at(1));

        std::vector<Bar> bars, above, onBed;
        const QJsonObject heads = all["heads"].toObject();
        // "cfs", "!cfs", "unit", "!unit", "kit", "!kit": as fitted (filament boxes, a feed unit, the K1's CFS kit)
        auto fits = [&](const QString &when) {
            const bool neg = when.startsWith('!');
            const QString what = neg ? when.mid(1) : when;
            return what.isEmpty() || (what == "cfs" ? cfsBoxes > 0 : what == "unit" ? unit : what == "kit" ? kitFitted : true) != neg;
        };
        std::function<void(const QJsonArray &, Anchor, int, const QVector3D &, std::vector<Bar> &)> take =
            [&](const QJsonArray &parts, Anchor dflt, int depth, const QVector3D &shift, std::vector<Bar> &to) {
            for (const auto &v : parts) {
                const QJsonObject p = v.toObject();
                if (p.contains("use")) {        // the parts of a set in "heads" (a head, a hot end), here - "shift": moved by that
                    if (depth < 4)
                        take(heads[p["use"].toString()].toArray(), dflt, depth + 1, shift + vec(p["shift"]), to);
                    continue;
                }
                if (!fits(p["when"].toString()))
                    continue;
                const size_t first = to.size();
                addPart(p, dflt, pal, to);
                for (size_t k = first; k < to.size() && !shift.isNull(); k++)
                    to[k].a += shift, to[k].b += shift;
            }
        };
        // where purges go: the chutes the nozzle purges over (the firmware's coordinates) and the
        // pile under each, in the frame's (see looks.json's head)
        const QJsonObject waste = L["waste"].toObject();
        if (!waste.isEmpty() && fits(waste["when"].toString())) {
            const QJsonArray cs = waste["chutes"].toArray(), piles = waste["pile"].toArray();
            const bool onePile = !piles.isEmpty() && !piles.at(0).isArray();
            vars["CX"] = num(cs.at(0).toArray().at(0));     // the first chute, for the parts
            vars["CY"] = num(cs.at(0).toArray().at(1));
            for (int i = 0; i < cs.size(); i++) {
                const QJsonArray c = cs.at(i).toArray();
                const QVector3D pile = vec(onePile ? QJsonValue(piles) : piles.at(qMin(i, int(piles.size()) - 1))) + look.origin;
                look.chutes.append({QVector2D(num(c.at(0)), num(c.at(1))), pile});
            }
            look.spread = num(waste["spread"], 12);
            look.pileShown = waste["shown"].toBool(true);
        }
        take(L["parts"].toArray(), OnFrame, 0, {}, bars);
        const QJsonValue hd = L["head"];
        const QJsonArray headParts = hd.isString() ? heads[hd.toString()].toArray() : hd.toArray();
        look.ownHead = !headParts.isEmpty();
        take(headParts, OnHead, 0, {}, bars);
        if (look.tools.on) {
            // Each dock's own parts ("each": its pin, wiper, brush - on the frame) and each head's
            // ("heads": a set's name for each, or one for all; from its nozzle), its tubes' feet;
            // for these DX is where the docked head's nozzle is, PX where the empty carriage stands
            // in the dock, SIDE which way the carriage goes from there to latch (1 right, -1 left),
            // N the dock's number from 0.
            Look::Tools &T = look.tools;
            const QJsonArray sets = ch["heads"].toArray(), cols = ch["colours"].toArray();
            const QJsonValue tv = ch["tube"];
            const QJsonArray tubes = tv.isArray() ? tv.toArray() : tv.isObject() ? QJsonArray{tv} : QJsonArray();
            for (const auto &t : tubes) {
                const QJsonObject o = t.toObject();
                std::vector<Bar> one;
                addPart(QJsonObject{{"kind", "bar"}, {"col", o["col"].toString("white")}}, OnHead, pal, one);       // (for its colour)
                Look::Tube tube{{}, {}, num(o["rise"], 300), num(o["w"], 4), {one[0].rgb[0], one[0].rgb[1], one[0].rgb[2]}, one[0].tint};
                T.tubes.push_back(tube);
            }
            T.parts.resize(size_t(T.x.size()));
            for (int i = 0; i < T.x.size(); i++) {
                vars["PX"] = float(T.x[i]);
                vars["DX"] = float(T.x[i]) + T.latch[i];
                vars["SIDE"] = T.latch[i] < 0 ? -1.f : 1.f;
                vars["N"] = float(i);
                take(ch["each"].toArray(), OnFrame, 0, {}, bars);
                const QString set = sets.isEmpty() ? ch["head"].toString() : sets.at(qMin(i, int(sets.size()) - 1)).toString();
                take(heads[set].toArray(), OnHead, 0, {}, T.parts[size_t(i)]);
                if (i < cols.size() && QColor(cols.at(i).toString()).isValid())
                    T.rgb.append(QColor(cols.at(i).toString()));
                for (size_t k = 0; k < T.tubes.size(); k++) {
                    T.tubes[k].from.append(vec(tubes.at(int(k)).toObject()["from"]) + look.origin);
                    T.tubes[k].to.append(vec(tubes.at(int(k)).toObject()["to"]));
                }
            }
            for (const char *v : {"PX", "DX", "SIDE", "N"})
                vars.remove(v);
        }
        // the frame into the world once; the rest kept for each picture
        look.lo = QVector3D(0, 0, 0);
        look.hi = QVector3D(BX, BY, 1);
        auto grow = [this](const QVector3D &p, float r) {
            look.lo = QVector3D(qMin(look.lo.x(), p.x() - r), qMin(look.lo.y(), p.y() - r), qMin(look.lo.z(), p.z() - r));
            look.hi = QVector3D(qMax(look.hi.x(), p.x() + r), qMax(look.hi.y(), p.y() + r), qMax(look.hi.z(), p.z() + r));
        };
        grow({BX / 2, BY / 2, BZ + 40}, 0);
        for (const Look::Tube &t : look.tools.tubes)          // the tubes' loops over the docks
            for (const QVector3D &f : t.from)
                grow(f + QVector3D(0, 0, t.rise * 0.75f), 0);
        for (Bar &b : bars) {
            if (b.on == OnFrame && b.toOn == OnFrame) {
                b.a += look.origin;
                b.b += look.origin;
                QVector3D side, up;
                sidesOf((b.b - b.a).normalized(), side, up);
                float bottom = 1e9f;
                for (const QVector3D &e : {b.a, b.b})
                    for (float sw : {-0.5f, 0.5f})
                        for (float uh : {0.f, -1.f}) {
                            const QVector3D c = e + side * (sw * b.w) + up * (uh * b.h);
                            grow(c, 0);
                            bottom = qMin(bottom, c.z());
                        }
                // what stands on top of the frame (a spool, a filament box) would hide the bed from
                // above: it goes after the rest, to be left out then
                if (bottom >= look.top - 1)
                    above.push_back(b);
                else
                    (b.faint ? faintStill : frameStill).add(b);
            } else if (b.on == OnBed && b.toOn == OnBed) {
                if (b.plate && !plateOn)
                    continue;               // (taken off with the plate)
                onBed.push_back(b);         // drawn where the bed is (the shift), after its plate
            } else if (b.on == OnHead && b.toOn == OnHead) {
                headStill.add(b);           // drawn where the nozzle is
            } else {
                look.moving.push_back(b);
            }
        }
        frameStill.markLow();
        faintStill.markLow();
        for (const Bar &b : above)
            (b.faint ? faintStill : frameStill).add(b);
        // the bed: plate, and lines every 20 mm, drawn where the bed is; then the look's parts under it
        Boxes &bedBoxes = bedStill.box;
        auto put = [&bedBoxes](QVector3D a, QVector3D b, float w, float h, std::initializer_list<float> c) { bedBoxes.add(a, b, w, h, c.begin(), -1); };
        const auto line = {look.plateLine[0], look.plateLine[1], look.plateLine[2]};
        if (plateOn) {
            put({0, BY / 2, -0.06f}, {BX, BY / 2, -0.06f}, BY, 3, {look.plate[0], look.plate[1], look.plate[2]});
            for (float v = 0; v <= BX; v += 20)
                put({v, 0, 0}, {v, BY, 0}, 0.5f, 0.05f, line);
            for (float v = 0; v <= BY; v += 20)
                put({0, v, 0}, {BX, v, 0}, 0.5f, 0.05f, line);
        } else {
            // the plate taken off: the bare bed, a plate's thickness lower, without the plate's lines
            put({0, BY / 2, -0.7f}, {BX, BY / 2, -0.7f}, BY, 2.4f, {0.13f, 0.14f, 0.16f});
        }
        put({0, -3, 0.2f}, {14, -3, 0.2f}, 2, 0.3f, {0.85f, 0.3f, 0.3f});     // X, at the origin
        put({-3, 0, 0.2f}, {-3, 14, 0.2f}, 2, 0.3f, {0.3f, 0.75f, 0.4f});       // Y
        bedStill.markLow();         // (the plate alone: what is drawn without the machine)
        for (const Bar &b : onBed)
            bedStill.add(b);
        // strands of a tool head whose filament's colour the record does not say: in this look's usual one
        if (!look.tools.rgb.isEmpty()) {
            for (size_t i = 0; i < plastic.count() && i < strandFeed.size(); i++)
                if (!(strandFeed[i] >> 31) && ((strandFeed[i] >> 24) & 0x7f) >= 65)
                    feedColour(strandFeed[i], &plastic.data[i * STRIDE + 8]);
            plastic.sent = 0;
        }
        if (!turned)
            applyView(view);
        update();
    }

    // The colour of tool head n's filament: as its filament's tag, the printer or what it printed
    // says; else the look's usual one for that head; else pale grey.
    void toolColour(int n, float *rgb) const
    {
        if (n >= 0 && n < 16 && hotendRgb[n] >= 0)
            feedColour((1u << 31) | quint32(hotendRgb[n]), rgb);
        else if (n >= 0 && n < look.tools.rgb.size())
            feedColour(quint32(65 + n) << 24, rgb);
        else
            rgb[0] = 0.79f, rgb[1] = 0.80f, rgb[2] = 0.82f;
    }

    // Rebuilt for every picture: the parts that move, which are few.
    void buildMachine()
    {
        Boxes &m = machine;
        m.clear();
        machineRound.clear();
        machineFaint.clear();
        machineFaintRound.clear();
        const float BX = float(bedX), BY = float(bedY), TOP = float(tall), YF = BY / 2;    // YF: the nozzle's line on a KE
        const float x = head().x(), y = head().y(), z = head().z();
        const QVector3D off = bedShift();
        const float nx = x, ny = showMachine && !box ? YF : y, nz = showMachine && box && !flying() ? TOP : z;
        const float by = off.y(), bz = off.z();
        auto put = [&m](QVector3D a, QVector3D b, float w, float h, std::initializer_list<float> c) { m.add(a, b, w, h, c.begin(), -1); };
        const auto dark = {0.13f, 0.14f, 0.16f}, alu = {0.55f, 0.57f, 0.61f};
        nozzleAt = QVector3D(nx, ny, nz);
        // the look's moving parts where they are now
        const float sa = std::sin(float(qDegreesToRadians(selAngle))), ca = std::cos(float(qDegreesToRadians(selAngle)));
        auto where = [&](quint8 on, const QVector3D &p) -> QVector3D {
            switch (on) {
            case OnBed: return p + QVector3D(0, by, bz);
            case OnGantry: return {look.origin.x() + p.x(), ny + p.y(), nz + p.z()};
            case OnHead: return p + QVector3D(nx, ny, nz);
            case OnSelector: return QVector3D(nx, ny, nz) + look.selector + QVector3D(ca * p.x() - sa * p.y(), sa * p.x() + ca * p.y(), p.z());
            default: return p + look.origin;
            }
        };
        const bool changer = !look.tools.on && (!rackX.isEmpty() || !look.rackX.isEmpty());
        lookHead = look.ownHead && !changer;
        for (const Bar &b : look.moving) {
            const bool onHead = b.on == OnHead || b.on == OnSelector;
            if ((!showMachine && !onHead) || (changer && onHead))
                continue;
            Boxes &to = b.faint ? (b.round ? machineFaintRound : machineFaint) : (b.round ? machineRound : m);    // (a cosmetic part that moves: the Hi's chute)
            to.add(where(b.on, b.a), where(b.toOn, b.b), b.w, b.h, b.rgb, -1);
        }
        if (showMachine && flying()) {
            // The gantry at its height: a rail along each side between its two corners, the
            // bridge across between them where the head is in Y, a belt up each corner.  How far
            // the corners are out of level is drawn forty times over (a millimetre shows as four
            // centimetres; a levelled gantry is flat).  A printer that is off: level.
            const float floor = look.floor, roof = look.top, up = look.up, MORE = 40;
            const double g[4] = {gantry.value(0), gantry.value(1), gantry.value(2), gantry.value(3)};
            const float mean = float(g[0] + g[1] + g[2] + g[3]) / 4;
            auto corner = [&](int i) { return z + up + MORE * (float(g[i]) - mean); };
            const float lx = look.railX[0], hx = look.railX[1], ly = look.railY[0], hy = look.railY[1];
            const float cx[4] = {lx, lx, hx, hx}, cy[4] = {ly, hy, hy, ly};
            for (int i = 0; i < 4; i++) {
                put({cx[i], cy[i], roof - 20}, {cx[i], cy[i], floor + 6}, 3, 3, {0.10f, 0.10f, 0.11f});   // its belt
                put({cx[i] - 9, cy[i], corner(i) + 14}, {cx[i] + 9, cy[i], corner(i) + 14}, 22, 30, dark);  // the block that rides on it
            }
            put({cx[0], cy[0], corner(0)}, {cx[1], cy[1], corner(1)}, 14, 14, alu);            // the rail on the left
            put({cx[3], cy[3], corner(3)}, {cx[2], cy[2], corner(2)}, 14, 14, alu);            // ... on the right
            put({cx[1], cy[1], corner(1)}, {cx[2], cy[2], corner(2)}, 14, 14, alu);            // the bar at the back
            const float t = qBound(0.f, (ny + 22 - cy[0]) / (cy[1] - cy[0]), 1.f);
            put({cx[0], ny + 22, corner(0) + (corner(1) - corner(0)) * t}, {cx[3], ny + 22, corner(3) + (corner(2) - corner(3)) * t}, 16, 22, alu);   // the bridge
        }
        if (look.tools.on) {
            // Tool heads that each have a dock: the look's head is the carriage, always there;
            // each tool head hangs in its dock - where the carriage held it when it let go - or
            // on the carriage, as the record (or, failing that, the status) says; one taken
            // away is not drawn.  Its tubes follow it: a loop from the frame up and down to it.
            const Look::Tools &T = look.tools;
            const int n = int(T.parts.size());
            const bool told = dockX.size() == n;        // the simulator's docks; else the look's
            const int carried = recordHead[0] ? recordHead[1] : dockTool;
            const bool above = el >= 1.2f;              // (from above the loops would hide the docks)
            for (int i = 0; i < n; i++) {
                const bool on = i == carried;
                if ((i < dockAt.size() && dockAt[i] == 2 && !on) || (!on && !showMachine))
                    continue;
                const QVector3D at = on ? nozzleAt : QVector3D(float(told ? dockX[i] : T.x[i]) + T.latch[i], float(told ? dockY : T.y), nz);
                float own[3];
                toolColour(i, own);
                for (const Bar &b : T.parts[size_t(i)])
                    (b.round ? machineRound : m).add(at + b.a, at + b.b, b.w, b.h, b.tint ? own : b.rgb, -1);
                if (!showMachine || above)
                    continue;
                for (const Look::Tube &t : T.tubes) {
                    // a curve from the frame straight up, over, and straight down into the head
                    const QVector3D p0 = t.from[i], p3 = at + t.to[i], p1 = p0 + QVector3D(0, 0, t.rise), p2 = p3 + QVector3D(0, 0, t.rise);
                    const int pieces = 14;
                    QVector3D last = p0;
                    for (int k = 1; k <= pieces; k++) {
                        const float u = float(k) / pieces, v = 1 - u;
                        const QVector3D p = p0 * (v * v * v) + p1 * (3 * v * v * u) + p2 * (3 * v * u * u) + p3 * (u * u * u);
                        machineRound.add(last, p, t.w, t.w, t.tint ? own : t.rgb, -1);
                        last = p;
                    }
                }
            }
            return;
        }
        const auto brass = {0.85f, 0.68f, 0.3f};
        // the hot end of an ordinary head: heater block and nozzle, its tip at (hx, hy, hz)
        auto hotend = [&](float hx, float hy, float hz, std::initializer_list<float> c) {
            put({hx - 7, hy, hz + 18}, {hx + 7, hy, hz + 18}, 12, 12, c);
            put({hx, hy, hz + 6}, {hx, hy, hz}, 1.2f, 1.2f, brass);
            put({hx, hy, hz + 6.5f}, {hx, hy, hz + 6}, 5, 5, brass);
        };
        // A changer's hot end, as on the K3: a bright metal body with its two round windows near
        // the top and a band in the colour of its filament across the front, a small heater
        // block under it, the nozzle.  Its tip at (hx, hy, hz); the front is towards -Y.
        auto cartridge = [&](float hx, float hy, float hz, std::initializer_list<float> tint) {
            const auto silver = {0.78f, 0.79f, 0.81f}, shade = {0.60f, 0.61f, 0.64f}, hole = {0.08f, 0.08f, 0.09f};
            put({hx - 8, hy, hz + 36}, {hx + 8, hy, hz + 36}, 13, 9, shade);             // the lugs at the top
            put({hx - 7, hy, hz + 27}, {hx + 7, hy, hz + 27}, 12, 14, silver);           // the body
            for (float ex : {-4.5f, 4.5f})
                put({hx + ex - 1.6f, hy - 6.6f, hz + 34}, {hx + ex + 1.6f, hy - 6.6f, hz + 34}, 0.5f, 3.2f, hole);
            put({hx - 7, hy - 6.2f, hz + 22}, {hx + 7, hy - 6.2f, hz + 22}, 0.6f, 4, tint);   // whose it is
            put({hx - 4, hy, hz + 13}, {hx + 4, hy, hz + 13}, 8, 6, {0.42f, 0.40f, 0.38f});   // the heater
            put({hx, hy, hz + 7}, {hx, hy, hz}, 1.2f, 1.2f, brass);
            put({hx, hy, hz + 7.5f}, {hx, hy, hz + 7}, 4, 4, brass);
        };
        static const std::initializer_list<float> tints[] = {{0.85f, 0.70f, 0.15f}, {0.86f, 0.86f, 0.88f}, {0.55f, 0.56f, 0.60f},
                                                             {0.45f, 0.30f, 0.85f}, {0.30f, 0.70f, 0.40f}, {0.80f, 0.25f, 0.22f}};
        // a changer's rack: as the simulator gives it, or, before it does, as the look has it with every hot end in its place
        const bool live = !rackX.isEmpty();
        const QVector<double> &rackX = live ? this->rackX : look.rackX;
        const double rackY = live ? this->rackY : look.rackY;
        QVector<int> hotendAt = this->hotendAt;
        if (!live)
            for (int i = 0; i < rackX.size(); i++)
                hotendAt.append(i);
        const int places = int(rackX.size());
        bool carried = places == 0;                 // a head of the ordinary kind always has its hot end
        if (places) {
            // The rack, as on the K3: a dark plate across the back; for each place a black arm
            // hanging down it that holds a hot end by its top, over the arm a white coupling on
            // a little bracket, and the filament's tube going up out of it - a tube for each
            // place, in that place's filament's colour, since every hot end keeps its own
            // filament.  The hot ends hang at the height the head travels at; the head stands
            // at a place's X and the rack's Y to take one off its arm or hang it back.
            const float ry = float(rackY), rz = nz;
            const float lo = float(*std::min_element(rackX.begin(), rackX.end())) - 34, hi = float(*std::max_element(rackX.begin(), rackX.end())) + 34;
            const auto plate = {0.09f, 0.095f, 0.105f}, arm = {0.045f, 0.045f, 0.05f}, white = {0.90f, 0.90f, 0.91f};
            put({lo, ry + 27, rz + 150}, {hi, ry + 27, rz + 150}, 5, 168, plate);
            for (int i = 0; i < places; i++) {
                const float px = float(rackX[i]);
                put({px - 12, ry + 24, rz + 96}, {px + 12, ry + 24, rz + 96}, 2, 70, {0.12f, 0.125f, 0.135f});  // its field on the plate
                put({px - 6, ry + 12, rz + 92}, {px + 6, ry + 12, rz + 92}, 14, 54, arm);     // the arm
                put({px - 5, ry + 4, rz + 40}, {px + 5, ry + 4, rz + 40}, 6, 3, arm);         // the hook the hot end hangs on
            }
            // A hot end's filament guide - the white coupling on its bracket and the tube out
            // of it - belongs to the hot end, not to the place: it goes with the hot end when
            // the head takes it, and an emptied place keeps only its arm.  At (gx, gy), its
            // foot at height gz.
            auto guide = [&](float gx, float gy, float gz, std::initializer_list<float> tint) {
                const std::initializer_list<float> tube = {0.55f + 0.45f * tint.begin()[0], 0.55f + 0.45f * tint.begin()[1], 0.55f + 0.45f * tint.begin()[2]};
                put({gx - 11, gy, gz + 5}, {gx + 11, gy, gz + 5}, 14, 5, white);              // the bracket
                put({gx, gy, gz + 22}, {gx, gy, gz + 5}, 8, 8, white);                        // the coupling
                put({gx, gy, gz + 30}, {gx, gy, gz + 22}, 5, 5, white);
                put({gx, gy, rz + 215}, {gx, gy, gz + 30}, 3, 3, tube);                       // the tube, up and out
            };
            for (int n = 0; n < hotendAt.size(); n++) {
                // the hot end's band and tube in its filament's colour where it is known (the
                // printer's tags, or what it printed), else in the usual colour of its place
                float own[3];
                if (n < 16 && hotendRgb[n] >= 0)
                    own[0] = float((hotendRgb[n] >> 16) & 0xff) / 255, own[1] = float((hotendRgb[n] >> 8) & 0xff) / 255, own[2] = float(hotendRgb[n] & 0xff) / 255;
                else
                    std::copy(tints[n % 6].begin(), tints[n % 6].end(), own);
                const std::initializer_list<float> tint = {own[0], own[1], own[2]};
                if (hotendAt[n] >= 0 && hotendAt[n] < places) {
                    cartridge(float(rackX[hotendAt[n]]), ry, rz, tint);
                    guide(float(rackX[hotendAt[n]]), ry + 12, rz + 94, tint);
                } else if (hotendAt[n] == places) {
                    cartridge(nx, ny, nz, tint);
                    guide(nx, ny - 6, nz + 92, tint);       // on the head's top, in front of its cable
                    carried = true;
                }
            }
            // its head: black above, a light shroud with the fan's round opening below, the
            // cable out of the top; the hot end it carries shows under the shroud
            put({nx - 21, ny + 4, nz + 92}, {nx + 21, ny + 4, nz + 92}, 40, 40, {0.07f, 0.07f, 0.08f});
            put({nx - 21, ny + 4, nz + 52}, {nx + 21, ny + 4, nz + 52}, 40, 22, {0.66f, 0.67f, 0.70f});
            put({nx - 8, ny - 16.3f, nz + 47}, {nx + 8, ny - 16.3f, nz + 47}, 0.6f, 12, {0.16f, 0.16f, 0.18f});
            put({nx, ny + 6, nz + 150}, {nx, ny + 6, nz + 92}, 7, 7, {0.05f, 0.05f, 0.055f});
            if (clamp)      // the clamp open: a light strip
                put({nx - 21, ny - 16.5f, nz + 33}, {nx + 21, ny - 16.5f, nz + 33}, 1, 3, {0.95f, 0.75f, 0.2f});
            return;
        }
        if (look.ownHead)
            return;
        // the plain head: block, and under it its hot end
        put({nx - 21, ny + 4, nz + 70}, {nx + 21, ny + 4, nz + 70}, 40, 52, {0.20f, 0.22f, 0.26f});
        if (carried)
            hotend(nx, ny, nz, {0.62f, 0.45f, 0.25f});
    }

    // ---- purges: where they go ----
    // A purge is filament pushed out with the nozzle standing (nvm_motion_purges). Over a chute
    // (looks.json "waste": the nozzle off the bed where the look has chutes) it hangs from the
    // nozzle as a coil while it comes out, comes off when the head moves on (a cut, a wipe) and
    // falls into the chute, onto the pile under it, in its filament's colour - a multi-colour
    // print's waste shows its colours. Elsewhere (a printer without a chute, or a purge over the
    // bed) it comes out onto the bed and stays there, flattened when the nozzle was low over it.
    static constexpr float COIL_MM = 40;        // the filament (mm) in a whole unit coil ...
    static constexpr float COIL_SIZE = 9;       // ... which is then this wide (mm)
    static constexpr float HANG = 1.5f;         // the strand between the nozzle and a hanging coil, mm
    static constexpr size_t PILED = 32;         // the newest purges drawn on each pile and on the bed
    struct Blob {
        QVector3D from, to;     // its foot where it came off the nozzle and where it lies: the world's; on the bed the bed's
        float size, flat, widen, turn;  // how wide (mm), how squashed (1: not), how much wider for it, turned about Z
        float rgb[3];
        int pile;               // the pile it lies on (a chute's), -1: on the bed
        qint64 ended;           // when it came off (purgeClock, ms); -1: before the window looked
    };
    struct Lump { QVector2D at; float r, top; };    // a coil lying on a pile: what the next one lands on
    // the unit coil's strand end after each of the fine coil's pieces, and how high it is by then
    static const std::vector<QVector3D> &coilPath()
    {
        static const std::vector<QVector3D> path = [] {
            std::vector<QVector3D> v;
            for (int i = 1; i <= COIL_LOOPS * COIL_SEGMENTS + COIL_SEGMENTS / 2; i++)
                v.push_back(coilAt(float(i) / float(COIL_SEGMENTS)));
            return v;
        }();
        return path;
    }
    static const std::vector<float> &coilTops()
    {
        static const std::vector<float> tops = [] {
            std::vector<float> t;
            float m = 0;
            for (const QVector3D &p : coilPath())
                t.push_back(m = qMax(m, p.z() + COIL_TUBE));
            return t;
        }();
        return tops;
    }
    // a coil of `mm` of filament: how wide, and how many of the fine coil's pieces are laid
    static void coilOf(float mm, float &size, size_t &pieces)
    {
        const size_t n = coilPath().size();
        pieces = qBound(size_t(1), size_t(std::ceil(double(mm / COIL_MM) * double(n))), n);
        size = COIL_SIZE * (mm <= COIL_MM ? 1.f : qMin(std::cbrt(mm / COIL_MM), 2.4f));
    }
    // a point of the unit coil, as a coil of this size, squash and turn has it, from its foot
    static QVector3D coilPoint(const QVector3D &u, float size, float flat, float widen, float turn)
    {
        const float c = std::cos(turn), s = std::sin(turn), w = size * widen;
        return {(c * u.x() - s * u.y()) * w, (s * u.x() + c * u.y()) * w, u.z() * size * flat};
    }
    static void addCoil(Boxes &to, const QVector3D &foot, float size, float flat, float widen, float turn, const float *rgb)
    {
        const float w = size * widen;
        to.add(foot, foot + QVector3D(std::cos(turn), std::sin(turn), 0) * w, w, size * flat, rgb, -1);
    }
    // where the nozzle's tip is drawn for the firmware's x, y, z (as buildMachine has it)
    QVector3D tipOf(float x, float y, float z) const
    {
        return {x, !box && !flying() ? float(bedY) / 2 : y, box && !flying() ? float(tall) : z};
    }
    bool overBed(float x, float y) const { return x >= -1 && x <= float(bedX) + 1 && y >= -1 && y <= float(bedY) + 1; }
    // the chute a purge with the nozzle at the firmware's (x, y) goes into: the nearest, if the
    // nozzle is off the bed and the look has chutes; -1: none
    int chuteOf(float x, float y) const
    {
        if (look.chutes.isEmpty() || overBed(x, y))
            return -1;
        int best = 0;
        float d = 1e30f;
        for (int i = 0; i < look.chutes.size(); i++) {
            const float e = (look.chutes[i].at - QVector2D(x, y)).lengthSquared();
            if (e < d)
                d = e, best = i;
        }
        return best;
    }
    // Where each purge came off and where it lies: worked out once for each, in turn, each
    // landing on those before it (only the newest PILED of a pile count).
    void placePurges()
    {
        if (placed > size_t(nPurges) || placed == 0) {
            placed = 0;
            blobs.clear();
            lumps.clear();
            pileCount.clear();
            restSig = size_t(-1);
        }
        for (size_t i = placed; i < size_t(nPurges); i++) {
            const float *q = &purgeAt[i * 4];
            Blob b{};
            size_t pieces;
            coilOf(q[3], b.size, pieces);
            const float high = coilTops().back() * b.size;      // a whole coil's height
            feedColour(purgeFeed[i], b.rgb);
            b.ended = purgeEnded[i];
            b.turn = float(i) * 2.1f;
            b.flat = b.widen = 1;
            QVector3D middle;
            float cap;
            const int c = chuteOf(q[0], q[1]);
            if (c >= 0) {
                b.pile = c;
                for (int j = 0; j < c; j++)         // chutes over one pile share it
                    if (look.chutes[j].pile == look.chutes[c].pile) {
                        b.pile = j;
                        break;
                    }
                b.from = tipOf(q[0], q[1], q[2]) - QVector3D(0, 0, HANG + high);
                b.flat = 0.85f;                     // (a coil that fell sags a little)
                middle = look.chutes[c].pile;
                cap = look.spread * 1.2f;
            } else {
                // onto the bed under the nozzle (at its edge, if the nozzle was off it), squashed
                // by a nozzle lower over it than the coil is high
                b.pile = -1;
                const float gap = q[2];
                b.flat = qBound(0.3f, (gap - 0.2f) / high, 1.f);
                b.widen = qMin(1 / std::sqrt(b.flat), 1.7f);
                middle = QVector3D(qBound(0.f, q[0], float(bedX)), qBound(0.f, q[1], float(bedY)), 0);
                b.from = middle + QVector3D(0, 0, qMax(0.f, gap - high * b.flat));
                cap = 12;
            }
            // where on the pile: around its middle, a little further out each time (and on the
            // bed just where it came out), on top of what lies there already
            QVector2D at(middle.x(), middle.y());
            const int n = pileCount[b.pile]++;
            if (b.pile >= 0) {
                const float ang = float(n) * 2.39996f + float(b.pile), r = look.spread * std::sqrt((float((n * 7) % 19) + 0.5f) / 19);
                at += QVector2D(std::cos(ang), std::sin(ang)) * r;
            }
            const float radius = 0.42f * b.size * b.widen, height = high * b.flat;
            float z = middle.z();
            std::vector<Lump> &ls = lumps[b.pile];
            for (const Lump &l : ls)
                if ((l.at - at).length() < (l.r + radius) * 0.8f)
                    z = qMax(z, l.top - 0.35f * height);
            z = qMin(z, middle.z() + cap);
            ls.push_back({at, radius, z + height});
            if (ls.size() > PILED)
                ls.erase(ls.begin());
            b.to = QVector3D(at.x(), at.y(), z);
            blobs.push_back(b);
        }
        placed = size_t(nPurges);
    }
    // how long a coil takes from the nozzle to where it lies, s: down a chute, sliding
    static float fallTime(const Blob &b) { return qBound(0.35f, std::sqrt(2 * std::fabs(b.from.z() - b.to.z()) / 1500.f), 1.2f); }

    // The purges for this picture: the one coming out, those falling, those lying.
    void buildPurges()
    {
        placePurges();
        purgeLive.clear();
        purgeFall.clear();
        purgeRound.clear();
        liveVerts = 0;
        const qint64 now = purgeClock.elapsed();
        const QVector3D onBed = bedShift();
        size_t lying = 0;
        bool anyFalling = false;
        for (const Blob &b : blobs) {
            const float t = b.ended < 0 ? 1e9f : float(now - b.ended) / 1000, T = fallTime(b);
            if (t >= T) {
                lying++;
                continue;
            }
            anyFalling = true;
            const float u = t / T, sm = u * u * (3 - 2 * u);
            QVector3D p(b.from.x() + (b.to.x() - b.from.x()) * sm, b.from.y() + (b.to.y() - b.from.y()) * sm, b.from.z() + (b.to.z() - b.from.z()) * u * u);
            if (b.pile < 0)
                p += onBed;
            if (b.pile >= 0 || showMachine)
                addCoil(purgeFall, p, b.size, b.pile >= 0 ? 1 + (b.flat - 1) * u : b.flat, b.widen, b.turn + 4 * u * (b.pile >= 0), b.rgb);
        }
        falling = anyFalling;
        // seen from far (the whole machine), the coarse coils
        const bool farAway = dist > 450;
        if (lying != restSig || farAway != purgesFar) {
            // those lying: the newest PILED of each pile and of the bed
            restSig = lying;
            purgesFar = farAway;
            Boxes &pile = farAway ? purgePileFar : purgePile, &bed = farAway ? purgeBedFar : purgeBed;
            for (Boxes *b : {&purgePile, &purgeBed, &purgePileFar, &purgeBedFar})
                b->clear();
            QHash<int, size_t> shown;
            for (size_t i = blobs.size(); i-- > 0;) {
                const Blob &b = blobs[i];
                if ((b.ended >= 0 && float(now - b.ended) / 1000 < fallTime(b)) || shown[b.pile]++ >= PILED)
                    continue;
                if (b.pile < 0)
                    addCoil(bed, b.to, b.size, b.flat, b.widen, b.turn, b.rgb);
                else if (look.pileShown)
                    addCoil(pile, b.to, b.size, b.flat, b.widen, b.turn, b.rgb);
            }
        }
        if (!live || !showMachine)
            return;
        // the one coming out: a coil as far as it is laid, under the nozzle, the strand down to it
        float size;
        size_t pieces;
        coilOf(liveAt[3], size, pieces);
        const QVector3D tip = nozzleAt, end = coilPath()[pieces - 1];
        const float turn = float(nPurges) * 2.1f;       // (as it will lie)
        float rgb[3];
        feedColour(tailFeed, rgb);
        QVector3D foot, strand;
        float flat = 1, widen = 1;
        if (chuteOf(liveAt[0], liveAt[1]) >= 0 || !overBed(liveAt[0], liveAt[1])) {
            // hanging: the strand's end a little under the nozzle, the coil below it
            strand = tip - QVector3D(0, 0, HANG);
            foot = strand - coilPoint(end, size, 1, 1, turn);
        } else {
            // on the bed under the nozzle, squashed if the nozzle is lower than the coil is high
            const float gap = qMax(0.f, liveAt[2]), high = coilTops()[pieces - 1] * size;
            flat = qBound(0.3f, (gap - 0.2f) / high, 1.f);
            widen = qMin(1 / std::sqrt(flat), 1.7f);
            foot = tip - QVector3D(0, 0, gap);
            strand = foot + coilPoint(end, size, flat, widen, turn);
        }
        addCoil(purgeLive, foot, size, flat, widen, turn, rgb);
        liveVerts = GLsizei(pieces) * 6 * 6;
        if ((tip - strand).length() > 0.2f)
            purgeRound.add(tip, strand, 0.9f, 0.9f, rgb, -1);
    }

    // ---- the camera: turns about a point ----
    // Looks from one of the presets at the whole machine (what its look's frame takes up),
    // from as near as lets all of it into the picture.
    void applyView(int which)
    {
        struct Preset { float az, el; };
        const Preset presets[] = {{look.corner[0], look.corner[1]}, {0, 0.10f}, {0, 1.5607f}};
        const Preset &p = presets[qBound(0, which, 2)];
        az = p.az, el = p.el;
        const QVector3D lo = look.lo, hi = look.hi;
        at = (lo + hi) / 2;
        const QVector3D back = eyeDir(), f = -back, s = QVector3D::crossProduct(f, {0, 0, 1}).normalized(), u = QVector3D::crossProduct(s, f);
        const float t = std::tan(0.3f), aspect = width() > 50 && height() > 50 ? float(width()) / float(height()) : 1.3f;
        float d = 100;
        for (int k = 0; k < 8; k++) {
            const QVector3D c(k & 1 ? hi.x() : lo.x(), k & 2 ? hi.y() : lo.y(), k & 4 ? hi.z() : lo.z()), r = c - at;
            const float depth = QVector3D::dotProduct(r, f);
            d = qMax(d, std::fabs(QVector3D::dotProduct(r, u)) / t - depth);
            d = qMax(d, std::fabs(QVector3D::dotProduct(r, s)) / (t * aspect) - depth);
        }
        dist = d * 1.06f;
        view = which;
        turned = false;
    }
    void resizeGL(int, int) override
    {
        if (!turned && view != Part)
            applyView(view);
    }
    // Looks at what has been printed. False if nothing has.
    bool lookAtPart()
    {
        size_t n = plastic.count();
        if (!n)
            return false;
        // where the bulk of the strands is: a purge line at the bed's edge must not count
        std::vector<float> xs(n), ys(n);
        for (size_t i = 0; i < n; i++) {
            const float *d = &plastic.data[i * STRIDE];
            xs[i] = (d[0] + d[3]) / 2;
            ys[i] = (d[1] + d[4]) / 2;
        }
        std::sort(xs.begin(), xs.end());
        std::sort(ys.begin(), ys.end());
        const double trim = n > 80 ? 0.025 : 0;
        auto q = [n](const std::vector<float> &v, double f) { return v[qMin(n - 1, size_t(double(n) * f))]; };
        const float lx = q(xs, trim), hx = q(xs, 1 - trim), ly = q(ys, trim), hy = q(ys, 1 - trim);
        const QVector3D off = bedShift();
        at = QVector3D((lx + hx) / 2, (ly + hy) / 2 + off.y(), zmax / 2 + off.z());
        dist = qMax(qMax(hx - lx, hy - ly), qMax(zmax, 10.f)) * 3.4f;
        az = -0.7f;
        el = 0.42f;
        return true;
    }
    QVector3D eyeDir() const
    {
        const float c = std::cos(el);
        return {c * std::sin(az), -c * std::cos(az), std::sin(el)};
    }
    QVector3D eye() const { return at + dist * eyeDir(); }

    void mousePressEvent(QMouseEvent *e) override
    {
        dragging = true;
        panning = (e->modifiers() & Qt::ShiftModifier) || e->button() != Qt::LeftButton;
        last = e->position();
        setCursor(Qt::ClosedHandCursor);
    }
    void mouseReleaseEvent(QMouseEvent *) override
    {
        dragging = false;
        setCursor(Qt::OpenHandCursor);
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!dragging)
            return;
        const float dx = float(e->position().x() - last.x()), dy = float(e->position().y() - last.y());
        last = e->position();
        if (panning) {
            const QVector3D f = (at - eye()).normalized(), s = QVector3D::crossProduct(f, {0, 0, 1}).normalized(), u = QVector3D::crossProduct(s, f);
            const float k = dist / 900;
            at += -s * dx * k + u * dy * k;
        } else {
            az -= dx * 0.006f;
            el = qBound(-0.2f, el + dy * 0.006f, 1.5607f);
        }
        turned = true;
        update();
    }
    void wheelEvent(QWheelEvent *e) override
    {
        // a notch of the wheel (120) brings the picture about an eighth nearer
        dist = qBound(15.f, dist * std::exp(-float(e->angleDelta().y()) * 0.001f), 5000.f);
        turned = true;
        e->accept();
        update();
    }

    // ---- drawing ----
    void initializeGL() override
    {
        initializeOpenGLFunctions();
        // the context can go and another come (the widget moved to another window): then
        // everything on the card is made again from what is kept here
        lost = connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, [this] {
            makeCurrent();
            dropGl();
            doneCurrent();
        });
        // everything is drawn as boxes: from a to b, so wide, so high, hanging below the line a-b
        static const char *vs = R"(
layout(location=0) in vec3 corner;      // of a unit cube: x along (0..1), y across (-.5...5), z down (0..-1)
layout(location=1) in vec3 normal;
layout(location=2) in vec3 a;
layout(location=3) in vec3 b;
layout(location=4) in vec2 wh;
layout(location=5) in vec4 colour;      // a = layer number, or -1 for the machine
uniform mat4 view; uniform vec3 shift; uniform float cut, now, byheight, zmax;
out vec3 vn; out vec4 vc; out vec3 vp;
vec3 hue(float h) { return clamp(abs(fract(h + vec3(0., 2./3., 1./3.)) * 6. - 3.) - 1., 0., 1.); }
void main() {
  vec3 d = b - a; float len = length(d);
  vec3 along = len > 1e-6 ? d / len : vec3(1., 0., 0.);
  vec3 up = abs(along.z) > 0.99 ? vec3(0., 1., 0.) : vec3(0., 0., 1.);
  vec3 side = normalize(cross(up, along)); up = cross(along, side);
  float grow = colour.a >= 0. ? wh.x * 0.5 : 0.;            // strands overlap at their ends
  vec3 p = a + along * (corner.x * (len + 2. * grow) - grow) + side * corner.y * wh.x + up * corner.z * wh.y + shift;
  vn = along * normal.x + side * normal.y + up * normal.z; vp = p;
  vec3 c = colour.rgb;
  if (colour.a >= 0.) {
    if (byheight > 0.5) c = mix(vec3(.2), hue(0.66 - 0.66 * clamp((a.z) / max(zmax, 0.4), 0., 1.)), 0.85);
    else if (colour.a == now) c = mix(c, vec3(1.), 0.3);                              // the layer being printed
    else c = mix(c, c * 0.82, mod(colour.a, 2.));                                     // layers told apart
  }
  vc = vec4(c, 1.);
  gl_Position = (colour.a >= 0. && colour.a > cut) ? vec4(2., 2., 2., 1.) : view * vec4(p, 1.);
})";
        static const char *fs = R"(
in vec3 vn; in vec4 vc; in vec3 vp; out vec4 o; uniform vec3 eye; uniform float alpha;
void main() {
  vec3 n = normalize(vn), l1 = normalize(vec3(0.35, -0.5, 0.8)), l2 = normalize(vec3(-0.6, 0.4, 0.3));
  float d = 0.36 + 0.52 * max(dot(n, l1), 0.) + 0.2 * max(dot(n, l2), 0.);
  float s = pow(max(dot(reflect(-l1, n), normalize(eye - vp)), 0.), 24.) * 0.18;
  o = vec4(vc.rgb * d + s, alpha);
})";
        // the same text serves OpenGL 3.3 and OpenGL ES 3 (ANGLE, where Windows has no OpenGL)
        const QByteArray head = context()->isOpenGLES() ? "#version 300 es\nprecision highp float;\n" : "#version 330 core\n";
        prog = new QOpenGLShaderProgram;
        ready = prog->addShaderFromSourceCode(QOpenGLShader::Vertex, head + vs)
             && prog->addShaderFromSourceCode(QOpenGLShader::Fragment, head + fs) && prog->link();
        if (!ready) {
            qWarning("Machine3D: %s", qPrintable(prog->log()));
            return;
        }
        // the unit cube, six faces of two triangles, each corner with its face's normal
        static const int faces[6][3][3] = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {{-1, 0, 0}, {0, -1, 0}, {0, 0, 1}}, {{0, 1, 0}, {-1, 0, 0}, {0, 0, 1}},
                                           {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}, {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}}, {{0, 0, -1}, {0, 1, 0}, {1, 0, 0}}};
        static const int corners[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
        std::vector<float> v;
        for (auto &f : faces) {
            for (auto &c : corners) {
                float p[3];
                for (int k = 0; k < 3; k++)
                    p[k] = float(f[0][k] + f[1][k] * c[0] + f[2][k] * c[1]) / 2;        // -0.5..0.5
                v.insert(v.end(), {p[0] + 0.5f, p[1], p[2] - 0.5f, float(f[0][0]), float(f[0][1]), float(f[0][2])});
            }
        }
        meshData(Cube, v);
        // the unit cylinder, the round boxes' shape: along x from 0 to 1, a circle 1 across with
        // its middle at y 0, z -0.5 (it hangs below the line as a box does); the side's normals
        // point out from the axis (smooth), the ends' along it; wound counter-clockwise from outside
        std::vector<float> r;
        auto vert = [&r](float x, float a, float nx, float ny, float nz) {
            r.insert(r.end(), {x, 0.5f * std::cos(a), -0.5f + 0.5f * std::sin(a), nx, ny, nz});
        };
        for (int i = 0; i < ROUND_SIDES; i++) {
            const float a0 = float(2 * 3.14159265358979 * i / ROUND_SIDES), a1 = float(2 * 3.14159265358979 * (i + 1) / ROUND_SIDES);
            const float c0 = std::cos(a0), s0 = std::sin(a0), c1 = std::cos(a1), s1 = std::sin(a1);
            vert(0, a0, 0, c0, s0), vert(0, a1, 0, c1, s1), vert(1, a0, 0, c0, s0);     // the side
            vert(1, a0, 0, c0, s0), vert(0, a1, 0, c1, s1), vert(1, a1, 0, c1, s1);
            r.insert(r.end(), {1, 0, -0.5f, 1, 0, 0}), vert(1, a0, 1, 0, 0), vert(1, a1, 1, 0, 0);     // the end at b
            r.insert(r.end(), {0, 0, -0.5f, -1, 0, 0}), vert(0, a1, -1, 0, 0), vert(0, a0, -1, 0, 0);  // the end at a
        }
        meshData(Cylinder, r);
        std::vector<quint16> idx;
        const std::vector<float> fine = coilMesh(COIL_SEGMENTS, 6, idx);     // (buildPurges counts 6 sides)
        meshData(CoilFine, fine, idx);
        const std::vector<float> plain = coilMesh(10, 5, idx);
        meshData(CoilPlain, plain, idx);
        const std::vector<float> tiny = coilMesh(6, 4, idx);
        meshData(CoilTiny, tiny, idx);
    }
    // a shape's corners (position, normal) onto the card; with `idx`, its triangles as indices
    // of them (the coils: each corner is shared by six triangles)
    void meshData(Mesh m, const std::vector<float> &v, const std::vector<quint16> &idx = {})
    {
        glGenBuffers(1, &meshBuf[m]);
        glBindBuffer(GL_ARRAY_BUFFER, meshBuf[m]);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(v.size() * sizeof(float)), v.data(), GL_STATIC_DRAW);
        meshVerts[m] = GLsizei(idx.empty() ? v.size() / 6 : idx.size());
        if (!idx.empty()) {
            glGenBuffers(1, &meshIdx[m]);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, meshIdx[m]);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(quint16)), idx.data(), GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
    }

    // ---- purges: filament pushed out with the nozzle standing ----
    // A purge as it looks: a strand of filament about a millimetre thick that coils and piles up
    // as it comes out - loops that wander and lean, wide at the foot and narrower going up,
    // laid from the bottom. The unit coil, made of `per` pieces a loop, a tube of `sides` sides
    // with smooth normals; its corners in the order the strand is laid, so that the first k
    // pieces' triangles are the coil as far as it got.
    static constexpr int COIL_LOOPS = 9, COIL_SEGMENTS = 20;
    static constexpr float COIL_TUBE = 0.05f;      // the strand's radius, of the coil's width (a 10 mm coil: a 1 mm strand)
    static QVector3D coilAt(float s)      // s: loops laid, 0 .. COIL_LOOPS (then up to the top)
    {
        const float L = float(COIL_LOOPS);
        s = qMax(s, 0.f);
        if (s > L) {        // the last bit: from the top loop up to the middle, where it hangs from the nozzle
            const QVector3D from = coilAt(L), to(0, 0, from.z() + 0.12f);
            const float t = qMin(s - L, 1.f);
            return from + (to - from) * (t * t * (3 - 2 * t));
        }
        // each loop a little off the last: its middle wanders, it is not round, it leans, and
        // some sag into the loop below
        const float f = s / L, phi = 6.2831853f * s;
        const float r = 0.40f * (1 - 0.45f * f) * (1 + 0.16f * std::sin(2 * phi + 1.9f * s) + 0.07f * std::sin(5 * phi + 0.7f * s));
        const QVector3D c(0.11f * std::cos(1.3f * s) + 0.04f * std::sin(3.1f * s), 0.11f * std::sin(1.9f * s) + 0.04f * std::cos(2.7f * s), 0);
        const float lean = 0.22f * std::sin(0.9f * s + 0.5f);
        const float z = COIL_TUBE + 0.60f * f + lean * r * std::sin(phi + 1.1f * s) + 0.03f * std::sin(3 * phi + 2.3f * s);
        return c + QVector3D(r * std::cos(phi), r * std::sin(phi), qMax(z, COIL_TUBE * 0.9f));
    }
    static std::vector<float> coilMesh(int per, int sides, std::vector<quint16> &idx)
    {
        const int n = COIL_LOOPS * per + per / 2;     // pieces: the loops, then the bit up to the top
        auto at = [per](int i) { return coilAt(float(i) / float(per)); };
        auto makeRing = [&](int i, std::vector<QVector3D> &pos, std::vector<QVector3D> &nrm) {
            const QVector3D p = at(i), t = (at(i + 1) - at(i - 1)).normalized();
            QVector3D a = QVector3D::crossProduct(t, {0, 0, 1});
            a = a.length() < 0.2f ? QVector3D(1, 0, 0) : a.normalized();
            const QVector3D b = QVector3D::crossProduct(t, a);     // (t, a, b) right-handed
            pos.clear();
            nrm.clear();
            for (int j = 0; j <= sides; j++) {
                const float ang = 6.2831853f * float(j) / float(sides);
                const QVector3D d = a * std::cos(ang) + b * std::sin(ang);
                nrm.push_back(d);
                pos.push_back(p + d * COIL_TUBE);
            }
        };
        std::vector<float> v;
        std::vector<QVector3D> pos, nrm;
        for (int i = 0; i <= n; i++) {          // the rings, sides + 1 corners each
            makeRing(i, pos, nrm);
            for (size_t j = 0; j < pos.size(); j++)
                v.insert(v.end(), {pos[j].x(), pos[j].y(), pos[j].z(), nrm[j].x(), nrm[j].y(), nrm[j].z()});
        }
        idx.clear();
        const int r = sides + 1;
        for (int i = 0; i < n; i++)
            for (int j = 0; j < sides; j++) {
                // counter-clockwise from outside: (i, j), (i, j+1), (i+1, j); (i+1, j), (i, j+1), (i+1, j+1)
                const int a = i * r + j, b = a + 1, c = a + r, d = c + 1;
                idx.insert(idx.end(), {quint16(a), quint16(b), quint16(c), quint16(c), quint16(b), quint16(d)});
            }
        return v;
    }

    // Forgets what is on the graphics card; the boxes themselves stay.
    void dropGl()
    {
        for (Boxes *b : {&plastic, &tailBox, &machine, &machineRound, &machineFaint, &machineFaintRound, &purgeRound, &purgeLive, &purgeFall, &purgePile, &purgeBed, &purgePileFar, &purgeBedFar, &frameStill.box, &frameStill.round, &faintStill.box, &faintStill.round,
                         &bedStill.box, &bedStill.round, &headStill.box, &headStill.round}) {
            if (b->buf)
                glDeleteBuffers(1, &b->buf);
            if (b->vao)
                glDeleteVertexArrays(1, &b->vao);
            b->buf = b->vao = 0;
            b->cap = b->sent = 0;
        }
        for (GLuint *ms : {meshBuf, meshIdx})
            for (int k = 0; k < MESHES; k++) {
                if (ms[k])
                    glDeleteBuffers(1, &ms[k]);
                ms[k] = 0;
            }
        delete prog;
        prog = nullptr;
        ready = false;
    }

    // Sends the boxes the card does not have yet, and draws them all, or the first `upTo`; of
    // their shape all of it, or its first `verts` corners (a coil laid so far).
    void draw(Boxes &b, size_t upTo = size_t(-1), GLsizei verts = -1)
    {
        size_t n = b.count();
        if (!n || !upTo || !verts || !meshBuf[b.mesh])
            return;
        if (!b.vao) {
            glGenVertexArrays(1, &b.vao);
            glGenBuffers(1, &b.buf);
            glBindVertexArray(b.vao);
            glBindBuffer(GL_ARRAY_BUFFER, meshBuf[b.mesh]);
            if (meshIdx[b.mesh])
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, meshIdx[b.mesh]);     // (kept by the vertex array)
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, nullptr);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<void *>(12));
            glBindBuffer(GL_ARRAY_BUFFER, b.buf);
            const int parts[4][3] = {{2, 3, 0}, {3, 3, 12}, {4, 2, 24}, {5, 4, 32}};        // a, b, wh, colour: one of each for a box
            for (auto &p : parts) {
                glEnableVertexAttribArray(GLuint(p[0]));
                glVertexAttribPointer(GLuint(p[0]), p[1], GL_FLOAT, GL_FALSE, STRIDE * 4, reinterpret_cast<void *>(quintptr(p[2])));
                glVertexAttribDivisor(GLuint(p[0]), 1);
            }
        }
        glBindBuffer(GL_ARRAY_BUFFER, b.buf);
        if (n > b.cap) {
            // no room: a buffer twice as big, and everything is sent again
            b.cap = qMax(qMax(n, b.cap * 2), size_t(256));
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(b.cap * STRIDE * 4), nullptr, GL_DYNAMIC_DRAW);
            b.sent = 0;
        }
        if (b.sent < n) {
            glBufferSubData(GL_ARRAY_BUFFER, GLintptr(b.sent * STRIDE * 4), GLsizeiptr((n - b.sent) * STRIDE * 4), &b.data[b.sent * STRIDE]);
            b.sent = n;
        }
        glBindVertexArray(b.vao);
        const GLsizei all = meshVerts[b.mesh], count = verts < 0 ? all : qMin(verts, all);
        if (meshIdx[b.mesh])
            glDrawElementsInstanced(GL_TRIANGLES, count, GL_UNSIGNED_SHORT, nullptr, GLsizei(qMin(n, upTo)));
        else
            glDrawArraysInstanced(GL_TRIANGLES, 0, count, GLsizei(qMin(n, upTo)));
    }
    // both kinds of a still set, all of it or only what is not on top of the frame
    void draw(Still &s, bool all)
    {
        draw(s.box, all ? s.box.count() : s.boxLow);
        draw(s.round, all ? s.round.count() : s.roundLow);
    }

    void paintGL() override
    {
        stats.start();
        glClearColor(0.078f, 0.086f, 0.102f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (!ready)
            return;
        glEnable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        // every box is closed and its faces wound counter-clockwise from outside (the unit cube's,
        // turned by a right-handed frame): the faces turned away need not be drawn
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);
        const QVector3D from = eye();
        QMatrix4x4 m;
        m.perspective(float(qRadiansToDegrees(0.6)), float(width()) / float(qMax(1, height())), qMax(1.f, dist / 50), dist * 6 + 2000);
        m.lookAt(from, at, {0, 0, 1});
        prog->bind();
        prog->setUniformValue("view", m);
        prog->setUniformValue("eye", from);
        prog->setUniformValue("byheight", byHeight ? 1.f : 0.f);
        tailBox.clear();
        if (hasTail)
            addStrand(tailBox, tail, true, tailFeed);
        prog->setUniformValue("zmax", zmax);
        // the strand being laid may start a layer of its own
        const float top = float(layers.size()) - 1;
        prog->setUniformValue("now", hasTail ? qMax(top, tailBox.data[11]) : top);
        prog->setUniformValue("cut", cutAt);
        buildMachine();
        prog->setUniformValue("alpha", 1.f);
        prog->setUniformValue("shift", QVector3D());
        const bool fromSide = el < 1.2f;        // from above: without what stands on top of the frame
        if (showMachine) {
            draw(frameStill, fromSide);
            if (!seeThrough)
                draw(faintStill, fromSide);
        }
        draw(machine);
        draw(machineRound);
        if (!seeThrough || !showMachine) {
            draw(machineFaint);
            draw(machineFaintRound);
        }
        if (lookHead) {
            prog->setUniformValue("shift", nozzleAt);
            draw(headStill, true);
        }
        prog->setUniformValue("shift", bedShift());
        draw(bedStill, showMachine);
        draw(plastic);
        draw(tailBox);
        buildPurges();
        draw(purgeBed);
        draw(purgeBedFar);
        if (showMachine) {
            prog->setUniformValue("shift", QVector3D());
            draw(purgePile);
            draw(purgePileFar);
            draw(purgeFall);
            draw(purgeRound);
            draw(purgeLive, size_t(-1), liveVerts);
        }
        if (showMachine && seeThrough) {
            // the cosmetic parts last, faint, over what is solid: they hide nothing (no depth
            // written), and the picture's own alpha stays as it was
            prog->setUniformValue("shift", QVector3D());
            prog->setUniformValue("alpha", 0.16f);
            glEnable(GL_BLEND);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            glDepthMask(GL_FALSE);
            draw(faintStill, fromSide);
            draw(machineFaint);
            draw(machineFaintRound);
            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }
        glBindVertexArray(0);
        prog->release();
        if (stats.on)
            stats.frame(this);
    }

    // SCRIBBLER_FRAME_STATS=1: the picture is drawn 25 times a second whether or not anything
    // moved, each frame waited for to its end on the card, and the time a frame took is written
    // to stderr every 250 frames (mean and worst, ms) - to measure the view beside running printers
    struct FrameStats {
        bool on = envSet("FRAME_STATS");
        QElapsedTimer t;
        double sum = 0, worst = 0;
        int n = 0;
        void start() { if (on) t.start(); }
        void frame(Machine3D *w)
        {
            w->glFinish();
            const double ms = double(t.nsecsElapsed()) / 1e6;
            sum += ms;
            worst = qMax(worst, ms);
            if (++n == 250) {
                fprintf(stderr, "Machine3D: %d frames, mean %.3f ms, worst %.3f ms, %llu boxes of machine, %llu strands\n", n, sum / n, worst,
                        static_cast<unsigned long long>(w->machineBoxes()), static_cast<unsigned long long>(w->plastic.count()));
                sum = worst = 0;
                n = 0;
            }
        }
    } stats;
    size_t machineBoxes() const
    {
        size_t n = machine.count() + machineRound.count();
        for (const Still *s : {&frameStill, &faintStill, &bedStill, &headStill})
            n += s->box.count() + s->round.count();
        return n;
    }

private:
    nvm_motion *motion;
    quint32 epoch = 0;
    quint64 nseg = 0;               // finished strands taken in
    double pos[7] = {-1, 0, 0, 0, 0, 0, 0}, used = 0;
    float tail[7] = {};
    bool hasTail = false;
    double bedX = 220, bedY = 220, tall = 250;
    bool box = false, showMachine = true, byHeight = false;
    QVector<double> gantry;                 // a gantry on four Z motors: its corners' heights (setGantry())
    double rackY = 0;                   // a nozzle changer's rack: see setChanger()
    QVector<double> rackX;
    QVector<int> hotendAt;
    bool clamp = false;
    double dockY = 0;                   // tool heads with docks: see setDocks()
    QVector<double> dockX;
    QVector<int> dockAt;
    int dockTool = -1;
    int recordHead[3] = {0, -1, -1};    // ... as the record has it (nvm_motion_head): said at all, the head carried, the dock stood in
    QString lookId;                     // the model, whose look is drawn (setLook())
    int cfsBoxes = 0, unitSetting = -1; // what is fitted (setFitted())
    bool kitFitted = false;             // ... the K1's CFS kit
    double selAngle = 0;                // a selector's disc (setSelector())
    float cutAt = 1e9f;             // layers above this one are not drawn
    float plasticColour[3] = {0.91f, 0.49f, 0.14f};

    std::vector<quint32> strandFeed;            // each finished strand's filament (nvm_motion_feeds)
    quint32 tailFeed = 0;                       // ... the strand's being laid
    std::vector<float> purgeAt;                 // purges: x, y, z, filament mm each (nvm_motion_purges)
    std::vector<quint32> purgeFeed;
    std::vector<qint64> purgeEnded;             // ... when each came off (purgeClock, ms; -1: before the window looked)
    quint64 nPurges = 0;
    QElapsedTimer purgeClock;
    bool purgesSeen = false;                    // the first purges were taken in (those lie already)
    bool live = false, falling = false;         // a purge is coming out now (liveAt: x, y, z, mm); one is falling
    float liveAt[4] = {};
    size_t placed = 0;                          // purges placed (placePurges), and where
    std::vector<Blob> blobs;
    QHash<int, std::vector<Lump>> lumps;        // the newest coils on each pile (-1: the bed)
    QHash<int, int> pileCount;
    size_t restSig = size_t(-1);                // the purges lying when purgePile and purgeBed were made
    GLsizei liveVerts = 0;                      // the coil coming out: its triangles' indices laid so far
    qint64 hotendRgb[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};     // setHotendColours()
    std::vector<Layer> layers;
    float curLift = 0, zmax = 0.4f;
    bool lifted = false;            // curLift is that of a strand
    Boxes plastic, tailBox, machine, machineRound{true}, purgeRound{true};
    Boxes machineFaint, machineFaintRound{true};    // the moving parts that are cosmetic (drawn faint on "See through")
    // purges: coming out, falling; lying on a pile, on the bed - near, and seen from far (coarser)
    Boxes purgeLive{CoilFine}, purgeFall{CoilFine}, purgePile{CoilPlain}, purgeBed{CoilFine}, purgePileFar{CoilTiny}, purgeBedFar{CoilTiny};
    bool purgesFar = false;                     // purgePileFar and purgeBedFar are the ones drawn
    Still frameStill, faintStill;   // the look's parts that stand still: solid ones, cosmetic ones (reshape())
    Still bedStill, headStill;      // the bed's plate (its low part) and the look's parts on the bed; those on the head: each drawn shifted to where it is
    bool plateOn = true;            // the build plate is on the bed (setPlate)
    QSet<quint8> faintOn;           // the anchors whose parts are cosmetic (looks.json "faint")
    bool seeThrough = false;        // the cosmetic parts drawn faint (setSeeThrough())
    QVector3D nozzleAt;             // where the head is drawn (buildMachine())
    bool lookHead = false;          // the look's head is drawn (not the plain one, not a changer's)

    QVector3D at;
    float dist = 760, az = -0.62f, el = 0.42f;
    int view = Corner;
    bool turned = false;            // the camera was moved by hand: a new bed size leaves it alone
    bool dragging = false, panning = false;
    QPointF last;

    QOpenGLShaderProgram *prog = nullptr;
    QMetaObject::Connection lost;
    static constexpr int ROUND_SIDES = 24;      // a cylinder's sides (smooth normals: 24 look round)
    GLuint meshBuf[MESHES] = {};        // the shapes on the card (Mesh), and how many corners each has
    GLsizei meshVerts[MESHES] = {};     // (corners, or indices where meshIdx has them)
    GLuint meshIdx[MESHES] = {};
    bool ready = false;
};
