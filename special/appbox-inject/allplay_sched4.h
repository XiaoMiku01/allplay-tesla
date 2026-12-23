#ifndef ALLPLAY_SCHED_H
#define ALLPLAY_SCHED_H
#include <QObject>
class AllPlayWaker4 : public QObject {
    Q_OBJECT
public:
    explicit AllPlayWaker4(QObject *parent = 0) : QObject(parent) {}
public slots:
    void attempt();
};
#endif
