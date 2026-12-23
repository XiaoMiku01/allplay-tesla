#pragma once
#include <QtCore/QVariant>

class QObject;

namespace allplay {
QObject *findQtCarValue(const char *name);
QVariant readQtCarValue(const char *name, const char **issue = nullptr);
void installQtCarInputs(QObject *parent);
} // namespace allplay
