// The AllPlayView loader checks for the configured x86-64 QtCar ABI.
// Use the host's locked, validity-aware variant() on the actual data type.
#include "qtcar_inputs.h"
#include <QtCore/QObject>
#include <dlfcn.h>

class DataValueManager {
public:
    static DataValueManager *instance();
    QObject *findValue(const QString &);
};
template<class T> class TypedDataValue {
public:
    QVariant variant() const;
};
class BoolDataValueHolder;
class ShiftStateDataValueDataHolder;
class AutopilotHandsOnStateDataValueDataHolder;
class ADDWSystemStatusDataValueDataHolder;
class DDAWSystemStatusDataValueDataHolder;
#ifdef ALLPLAY_QTCAR_NATIVE
namespace VehicleUtils { bool isGearValid(); }
#endif
class SteeringWheelControlsModeDataValueDataHolder;
class MessageDisplayStateDataValueDataHolder;
template<class T, QVariant::Type, T (QVariant::*)(bool *) const> class DataValueRealData;
template<class T, QVariant::Type, T (QVariant::*)(bool *) const> class DataValueNumericData;

namespace allplay {
namespace {
template<class Holder> QVariant read(QObject *object) {
    return reinterpret_cast<const TypedDataValue<Holder> *>(object)->variant();
}
}

QObject *findQtCarValue(const char *name) {
    // Callers only pass literal names of QtCar data values. Some builds
    // register a different internal path from the public symbol name.
    auto *value = DataValueManager::instance()->findValue(QString::fromLatin1(name));
    if (!value) value = static_cast<QObject *>(dlsym(RTLD_DEFAULT, name));
    return value;
}

QVariant readQtCarValue(const char *name, const char **issue) {
    auto *value = findQtCarValue(name);
    if (issue) *issue = value ? nullptr : "not_found";
    if (!value) return {};
    if (value->inherits("BoolDataValue")) return read<BoolDataValueHolder>(value);
    if (value->inherits("RealDataValue"))
        return read<DataValueRealData<double, QVariant::Double, &QVariant::toDouble>>(value);
    if (value->inherits("IntDataValue"))
        return read<DataValueNumericData<int, QVariant::Int, &QVariant::toInt>>(value);
    if (value->inherits("UintDataValue"))
        return read<DataValueNumericData<uint, QVariant::UInt, &QVariant::toUInt>>(value);
    if (value->inherits("ShiftStateDataValue")) {
#ifdef ALLPLAY_QTCAR_NATIVE
        if (!VehicleUtils::isGearValid()) return {};
#endif
        return read<ShiftStateDataValueDataHolder>(value);
    }
    if (value->inherits("SteeringWheelControlsModeDataValue"))
        return read<SteeringWheelControlsModeDataValueDataHolder>(value);
    if (value->inherits("MessageDisplayStateDataValue"))
        return read<MessageDisplayStateDataValueDataHolder>(value);
    if (value->inherits("AutopilotHandsOnStateDataValue"))
        return read<AutopilotHandsOnStateDataValueDataHolder>(value);
    if (value->inherits("ADDWSystemStatusDataValue"))
        return read<ADDWSystemStatusDataValueDataHolder>(value);
    if (value->inherits("DDAWSystemStatusDataValue"))
        return read<DDAWSystemStatusDataValueDataHolder>(value);
    if (issue) *issue = "unsupported_type";
    return {};
}
} // namespace allplay
