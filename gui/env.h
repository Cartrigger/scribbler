// The window's settings from the environment: SCRIBBLER_<NAME>, else - for a release or two
// after the project was renamed - the old name NOCRY_VM_<NAME> (a compatibility shim of the
// rename: HANDOFF, "The rename").
#pragma once
#include <QByteArray>
#include <QString>
#include <QtGlobal>

inline QByteArray envName(const char *name)
{
    const QByteArray now = QByteArray("SCRIBBLER_") + name;
    return qEnvironmentVariableIsSet(now.constData()) ? now : QByteArray("NOCRY_VM_") + name;
}
inline bool envSet(const char *name) { return qEnvironmentVariableIsSet(envName(name).constData()); }
inline QString envValue(const char *name) { return qEnvironmentVariable(envName(name).constData()); }
inline int envInt(const char *name) { return qEnvironmentVariableIntValue(envName(name).constData()); }
