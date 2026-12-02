// Takes a picture of the 3D view of a machine, to look at:
//   view3d-test ID OUT.png [ke|k1] [VIEW] [bare] [height]
// VIEW is a number from Machine3D::viewNames(); bare hides the machine, height colours by height.
// The machine's record is read from $SCRIBBLER_WORK/machines/ID/run/motion.log.
#include <QApplication>
#include <QTimer>
#include "view3d.h"

int main(int argc, char **argv)
{
    Machine3D::setDefaultFormat();
    QApplication app(argc, argv);
    const QStringList a = app.arguments();
    if (a.size() < 3) {
        fprintf(stderr, "usage: view3d-test ID OUT.png [ke|k1] [VIEW] [bare] [height]\n");
        return 2;
    }
    Machine3D w(a[1]);
    const bool k1 = a.value(3) == "k1";
    w.setKind(k1);
    if (k1)
        w.setBed(220, 220, 250);
    else
        w.setBed(220, 220, 240);
    w.setShowMachine(!a.contains("bare"));
    w.setColourByHeight(a.contains("height"));
    w.resize(900, 700);
    w.show();
    // "the part" looks at the plastic, which has to be read first
    QTimer::singleShot(1500, &w, [&] { w.setView(a.value(4, "0").toInt()); });
    QTimer::singleShot(2000, &w, [&] {
        const bool ok = w.grabFramebuffer().save(a[2]);
        printf("%s: %llu strands, %d layers, %.1f mm of filament, %s\n", qPrintable(a[2]), static_cast<unsigned long long>(w.strandCount()),
               w.layerCount(), w.filamentUsed(), ok ? "saved" : "NOT saved");
        app.exit(ok ? 0 : 1);
    });
    return app.exec();
}
