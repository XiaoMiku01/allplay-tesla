#pragma once
#include <QtCore/QVariant>

class QObject;

namespace allplay {
class VehicleLink;
QObject *findQtCarValue(const char *name);
QVariant readQtCarValue(const char *name, const char **issue = nullptr);
// The input bridge and its link live with parent on the Qt thread.
const VehicleLink &installQtCarInputs(QObject *parent);
} // namespace allplay
