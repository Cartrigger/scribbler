// The window's settings from the environment: SCRIBBLER_<NAME>.
#pragma once
#include <QByteArray>
#include <QString>
#include <QtGlobal>

inline QByteArray envName(const char *name)
{
    return QByteArray("SCRIBBLER_") + name;
}
inline bool envSet(const char *name) { return qEnvironmentVariableIsSet(envName(name).constData()); }
inline QString envValue(const char *name) { return qEnvironmentVariable(envName(name).constData()); }
inline int envInt(const char *name) { return qEnvironmentVariableIntValue(envName(name).constData()); }
