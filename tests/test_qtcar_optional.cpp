// Uses only QtCore. No display server, QtCar process or firmware data required.
#include "qtcar_optional.h"
#include <QtCore/QAbstractListModel>
#include <QtCore/QTimer>
#include <cassert>

using allplay::qtcar_optional::readBool;

class Model : public QAbstractListModel {
public:
    int rowCount(const QModelIndex &) const override { return 0; }
    QVariant data(const QModelIndex &, int) const override { return {}; }
    bool submit() override { ++called; return accepted; }
    void revert() override { assert(false); }
    unsigned called = 0;
    bool accepted = false;
};

int main() {
    Model model;
    assert(readBool(&model, "submit()", "missing") == false);
    model.accepted = true;
    assert(readBool(&model, "submit()", "missing") == true && model.called == 2);
    assert(!readBool(&model, "revert()", "missing"));
    assert(!readBool(nullptr, "submit()", "missing"));
    QTimer timer;
    assert(readBool(&timer, "unknown()", "singleShot") == false);
    timer.setSingleShot(true);
    assert(readBool(&timer, "unknown()", "singleShot") == true);
    assert(!readBool(&timer, "timeout()", "interval"));
    assert(!readBool(&timer, "voiceCardsVisible()", "voiceCardsVisible"));
    timer.setProperty("voiceCardsVisible", true);
    assert(!readBool(&timer, "voiceCardsVisible()", "voiceCardsVisible"));
    model.moveToThread(nullptr);
    assert(!readBool(&model, "submit()", "missing") && model.called == 2);
}
