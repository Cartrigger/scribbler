// The machine at work in 3D: the printer moving, the plastic it lays down strand by strand.
// Drawn with OpenGL 3.3 core (or OpenGL ES 3), everything as boxes; after tools/printer-view.py.
#pragma once
#include <QtWidgets>
#include <QOpenGLWidget>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QSurfaceFormat>
#include <QMatrix4x4>
#include <QVector3D>
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>
#include "nocry_vm.h"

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
        setMinimumSize(180, 180);
        setCursor(Qt::OpenHandCursor);
        setContextMenuPolicy(Qt::PreventContextMenu);       // the right button moves the picture
        setToolTip(tr("Drag: turn. Shift-drag or right button: move. Wheel: nearer, farther."));
        reshape();
        auto *t = new QTimer(this);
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
        if (boxes == cfsBoxes && unit == unitSetting)
            return;
        cfsBoxes = boxes;
        unitSetting = unit;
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
    // The machine with its moving bed, or only the bed with the part standing still.
    void setShowMachine(bool on) { showMachine = on; update(); }
    bool machineShown() const { return showMachine; }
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
            memcpy(&plastic.data[i * STRIDE + 8], rgb, sizeof rgb);
        plastic.sent = 0;
        update();
    }
    // called when the number of layers changed (for a slider of them)
    std::function<void(int)> layersChanged;

    QSize sizeHint() const override { return {300, 300}; }

protected:
    static constexpr int STRIDE = 12;       // floats for one box: a, b, width and height, colour and layer

    // A growing list of boxes, and its copy on the graphics card.
    struct Boxes {
        std::vector<float> data;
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
            layers.clear();
            lifted = false;
            nseg = 0;
            zmax = 0.4f;
        }
        if (n > nseg) {
            std::vector<float> fresh(size_t(n - nseg) * 7);
            uint64_t got = nvm_motion_strands(motion, nseg, n - nseg, fresh.data());
            for (uint64_t i = 0; i < got; i++)
                addStrand(plastic, fresh.data() + i * 7, false);
            nseg += got;
        }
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
    // One box for a strand: as high as its layer, as wide as the filament that went into it makes it.
    void addStrand(Boxes &to, const float *s, bool peek)
    {
        const float filamentArea = 3.14159265f * 0.875f * 0.875f;     // filament of 1.75 mm
        int l = layerOf(s, peek);
        float h = layers.empty() ? 0.2f : layers[size_t(qMin(l, int(layers.size()) - 1))].h;
        float len = std::hypot(s[2] - s[0], s[3] - s[1]);
        float w = qBound(0.15f, s[6] * filamentArea / (qMax(len, 0.05f) * h), 1.6f);
        to.add({s[0], s[1], s[4]}, {s[2], s[3], s[4]}, w, h, plasticColour, float(l));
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
        QVector3D lo, hi;           // what the frame takes up, for the camera
    } look;
    QHash<QString, float> vars;     // W, D, H, BX, BY, BZ ... while a look is read

    // looks.json: the one built in, or $NOCRY_VM_LOOKS (to try a look without building)
    static QJsonObject lookFile()
    {
        const QString name = qEnvironmentVariableIsSet("NOCRY_VM_LOOKS") ? qEnvironmentVariable("NOCRY_VM_LOOKS") : QStringLiteral(":/looks.json");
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
        const QColor col = pal.contains(name) ? pal[name] : QColor::isValidColorName(name) ? QColor(name) : QColor(110, 115, 125);
        const size_t first = out.size();
        const QString kind = p["kind"].toString("box");
        // a round thing as three boxes across each other: a cross and a square in its middle
        // (a twelve-cornered stair of a circle, r at its widest)
        auto disc = [&](const QVector3D &c, float r, float t, const QString &axis) {
            const float ext[3][2] = {{2 * r, 0.83f * r}, {0.83f * r, 2 * r}, {1.5f * r, 1.5f * r}};     // along the disc's two directions
            for (const auto &e : ext) {
                if (axis == "z")
                    out.push_back(centred(c, {1, 0, 0}, e[0], e[1], t));
                else if (axis == "y")
                    out.push_back(centred(c, {1, 0, 0}, e[0], t, e[1]));
                else
                    out.push_back(centred(c, {0, 1, 0}, e[0], t, e[1]));
            }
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
        for (size_t k = first; k < out.size(); k++) {
            QColor c = col;
            if (kind == "spool" && k >= first + 3)
                c = k >= out.size() - 3 ? hub : flange;
            out[k].rgb[0] = float(c.redF());
            out[k].rgb[1] = float(c.greenF());
            out[k].rgb[2] = float(c.blueF());
            out[k].on = on;
            out[k].toOn = toOn;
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
    // puts what stands still in `frameBoxes` once, keeps the moving parts for each picture.
    void reshape()
    {
        look = Look();
        for (Boxes *b : {&frameBoxes, &bedBoxes, &headBoxes})
            b->clear();
        const QJsonObject all = lookFile();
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
        look.rackY = num(ch["y"]);
        for (const auto &x : ch["x"].toArray())
            look.rackX.append(num(x));
        look.selector = vec(L["selector"]);

        std::vector<Bar> bars, above, onBed;
        const QJsonObject heads = all["heads"].toObject();
        std::function<void(const QJsonArray &, Anchor, int)> take = [&](const QJsonArray &parts, Anchor dflt, int depth) {
            for (const auto &v : parts) {
                const QJsonObject p = v.toObject();
                if (p.contains("use")) {        // the parts of a set in "heads" (a head, a hot end), here
                    if (depth < 4)
                        take(heads[p["use"].toString()].toArray(), dflt, depth + 1);
                    continue;
                }
                const QString when = p["when"].toString();      // "cfs", "!cfs", "unit", "!unit": as fitted
                const bool neg = when.startsWith('!');
                const QString what = neg ? when.mid(1) : when;
                if (!what.isEmpty() && ((what == "cfs" ? cfsBoxes > 0 : what == "unit" ? unit : true) == neg))
                    continue;
                addPart(p, dflt, pal, bars);
            }
        };
        take(L["parts"].toArray(), OnFrame, 0);
        const QJsonValue hd = L["head"];
        const QJsonArray headParts = hd.isString() ? heads[hd.toString()].toArray() : hd.toArray();
        look.ownHead = !headParts.isEmpty();
        take(headParts, OnHead, 0);
        // the frame into the world once; the rest kept for each picture
        look.lo = QVector3D(0, 0, 0);
        look.hi = QVector3D(BX, BY, 1);
        auto grow = [this](const QVector3D &p, float r) {
            look.lo = QVector3D(qMin(look.lo.x(), p.x() - r), qMin(look.lo.y(), p.y() - r), qMin(look.lo.z(), p.z() - r));
            look.hi = QVector3D(qMax(look.hi.x(), p.x() + r), qMax(look.hi.y(), p.y() + r), qMax(look.hi.z(), p.z() + r));
        };
        grow({BX / 2, BY / 2, BZ + 40}, 0);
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
                    frameBoxes.add(b.a, b.b, b.w, b.h, b.rgb, -1);
            } else if (b.on == OnBed && b.toOn == OnBed) {
                onBed.push_back(b);         // drawn where the bed is (the shift), after its plate
            } else if (b.on == OnHead && b.toOn == OnHead) {
                headBoxes.add(b.a, b.b, b.w, b.h, b.rgb, -1);       // drawn where the nozzle is
            } else {
                look.moving.push_back(b);
            }
        }
        frameSolid = frameBoxes.count();
        for (const Bar &b : above)
            frameBoxes.add(b.a, b.b, b.w, b.h, b.rgb, -1);
        // the bed: plate, and lines every 20 mm, drawn where the bed is; then the look's parts under it
        auto put = [this](QVector3D a, QVector3D b, float w, float h, std::initializer_list<float> c) { bedBoxes.add(a, b, w, h, c.begin(), -1); };
        const auto line = {0.27f, 0.30f, 0.35f};
        put({0, BY / 2, -0.06f}, {BX, BY / 2, -0.06f}, BY, 3, {0.17f, 0.19f, 0.22f});
        for (float v = 0; v <= BX; v += 20)
            put({v, 0, 0}, {v, BY, 0}, 0.5f, 0.05f, line);
        for (float v = 0; v <= BY; v += 20)
            put({0, v, 0}, {BX, v, 0}, 0.5f, 0.05f, line);
        put({0, -3, 0.2f}, {14, -3, 0.2f}, 2, 0.3f, {0.85f, 0.3f, 0.3f});     // X, at the origin
        put({-3, 0, 0.2f}, {-3, 14, 0.2f}, 2, 0.3f, {0.3f, 0.75f, 0.4f});       // Y
        plate = bedBoxes.count();
        for (const Bar &b : onBed)
            bedBoxes.add(b.a, b.b, b.w, b.h, b.rgb, -1);
        if (!turned)
            applyView(view);
        update();
    }

    // Rebuilt for every picture: the parts that move, which are few.
    void buildMachine()
    {
        Boxes &m = machine;
        m.clear();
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
        const bool changer = !rackX.isEmpty() || !look.rackX.isEmpty();
        lookHead = look.ownHead && !changer;
        for (const Bar &b : look.moving) {
            const bool onHead = b.on == OnHead || b.on == OnSelector;
            if ((!showMachine && !onHead) || (changer && onHead))
                continue;
            m.add(where(b.on, b.a), where(b.toOn, b.b), b.w, b.h, b.rgb, -1);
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
                const auto &tint = tints[n % 6];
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

    // ---- the camera: turns about a point ----
    // Looks from one of the presets at the whole machine (what its look's frame takes up),
    // from as near as lets all of it into the picture.
    void applyView(int which)
    {
        struct Preset { float az, el; };
        const Preset presets[] = {{-0.62f, 0.36f}, {0, 0.10f}, {0, 1.5607f}};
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
in vec3 vn; in vec4 vc; in vec3 vp; out vec4 o; uniform vec3 eye;
void main() {
  vec3 n = normalize(vn), l1 = normalize(vec3(0.35, -0.5, 0.8)), l2 = normalize(vec3(-0.6, 0.4, 0.3));
  float d = 0.36 + 0.52 * max(dot(n, l1), 0.) + 0.2 * max(dot(n, l2), 0.);
  float s = pow(max(dot(reflect(-l1, n), normalize(eye - vp)), 0.), 24.) * 0.18;
  o = vec4(vc.rgb * d + s, 1.);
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
        glGenBuffers(1, &cube);
        glBindBuffer(GL_ARRAY_BUFFER, cube);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(v.size() * sizeof(float)), v.data(), GL_STATIC_DRAW);
    }

    // Forgets what is on the graphics card; the boxes themselves stay.
    void dropGl()
    {
        for (Boxes *b : {&plastic, &tailBox, &machine, &frameBoxes, &bedBoxes, &headBoxes}) {
            if (b->buf)
                glDeleteBuffers(1, &b->buf);
            if (b->vao)
                glDeleteVertexArrays(1, &b->vao);
            b->buf = b->vao = 0;
            b->cap = b->sent = 0;
        }
        if (cube)
            glDeleteBuffers(1, &cube);
        cube = 0;
        delete prog;
        prog = nullptr;
        ready = false;
    }

    // Sends the boxes the card does not have yet, and draws them all, or the first `upTo`.
    void draw(Boxes &b, size_t upTo = size_t(-1))
    {
        size_t n = b.count();
        if (!n || !upTo)
            return;
        if (!b.vao) {
            glGenVertexArrays(1, &b.vao);
            glGenBuffers(1, &b.buf);
            glBindVertexArray(b.vao);
            glBindBuffer(GL_ARRAY_BUFFER, cube);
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
        glDrawArraysInstanced(GL_TRIANGLES, 0, 36, GLsizei(qMin(n, upTo)));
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
            addStrand(tailBox, tail, true);
        prog->setUniformValue("zmax", zmax);
        // the strand being laid may start a layer of its own
        const float top = float(layers.size()) - 1;
        prog->setUniformValue("now", hasTail ? qMax(top, tailBox.data[11]) : top);
        prog->setUniformValue("cut", cutAt);
        buildMachine();
        prog->setUniformValue("shift", QVector3D());
        if (showMachine)
            draw(frameBoxes, el < 1.2f ? frameBoxes.count() : frameSolid);     // from above: without what stands on top

        draw(machine);
        if (lookHead) {
            prog->setUniformValue("shift", nozzleAt);
            draw(headBoxes);
        }
        prog->setUniformValue("shift", bedShift());
        draw(bedBoxes, showMachine ? bedBoxes.count() : plate);
        draw(plastic);
        draw(tailBox);
        glBindVertexArray(0);
        prog->release();
        if (stats.on)
            stats.frame(this);
    }

    // NOCRY_VM_FRAME_STATS=1: the picture is drawn 25 times a second whether or not anything
    // moved, each frame waited for to its end on the card, and the time a frame took is written
    // to stderr every 250 frames (mean and worst, ms) - to measure the view beside running printers
    struct FrameStats {
        bool on = qEnvironmentVariableIsSet("NOCRY_VM_FRAME_STATS");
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
                fprintf(stderr, "Machine3D: %d frames, mean %.3f ms, worst %.3f ms, %llu boxes of machine\n", n, sum / n, worst,
                        static_cast<unsigned long long>(w->machineBoxes()));
                sum = worst = 0;
                n = 0;
            }
        }
    } stats;
    size_t machineBoxes() const { return machine.count() + frameBoxes.count() + bedBoxes.count() + headBoxes.count(); }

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
    QString lookId;                     // the model, whose look is drawn (setLook())
    int cfsBoxes = 0, unitSetting = -1; // what is fitted (setFitted())
    double selAngle = 0;                // a selector's disc (setSelector())
    float cutAt = 1e9f;             // layers above this one are not drawn
    float plasticColour[3] = {0.91f, 0.49f, 0.14f};

    std::vector<Layer> layers;
    float curLift = 0, zmax = 0.4f;
    bool lifted = false;            // curLift is that of a strand
    Boxes plastic, tailBox, machine;
    Boxes frameBoxes;               // the look's parts that stand still, those on top of the frame last (reshape())
    size_t frameSolid = 0;          // ... the boxes before those
    Boxes bedBoxes, headBoxes;      // the bed's plate and the look's parts on the bed; those on the head: each drawn shifted to where it is
    size_t plate = 0;               // the boxes of the plate alone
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
    GLuint cube = 0;
    bool ready = false;
};
