#pragma once
#include <QtCore/QMetaMethod>
#include <QtCore/QObject>
#include <QtCore/QThread>
#include <QtCore/QVariant>
#include <cstring>
#include <optional>

namespace allplay::qtcar_optional {
// Call only a known, public, zero-argument bool getter on a live UI object.
// Qt 4 does not expose ordinary C++ members through its meta-object.
inline std::optional<bool> readBool(QObject *object, const char *signature, const char *property) {
    if (!object || object->thread() != QThread::currentThread()) return {};
    const auto *meta = object->metaObject();
    const int methodIndex = meta->indexOfMethod(signature);
    if (methodIndex >= 0) {
        const auto method = meta->method(methodIndex);
        if (method.access() == QMetaMethod::Public &&
            (method.methodType() == QMetaMethod::Method || method.methodType() == QMetaMethod::Slot) &&
            method.typeName() && !std::strcmp(method.typeName(), "bool") &&
            method.parameterTypes().isEmpty()) {
            bool value = false;
            if (method.invoke(object, Qt::DirectConnection, Q_RETURN_ARG(bool, value))) return value;
            return {};
        }
    }
    const int propertyIndex = meta->indexOfProperty(property);
    if (propertyIndex < 0) return {};
    const auto field = meta->property(propertyIndex);
    if (!field.isReadable() || field.type() != QVariant::Bool) return {};
    const QVariant result = field.read(object);
    if (result.type() != QVariant::Bool) return {};
    return result.toBool();
}
} // namespace allplay::qtcar_optional
