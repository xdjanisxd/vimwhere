#include "../src/PortalClicker.h"

#include <QCoreApplication>
#include <QDBusAbstractAdaptor>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QGuiApplication>
#include <QScreen>
#include <QTimer>
#include <QVariantMap>
#include <QDebug>

// Compile the real decoder into this test translation unit so the socket-free
// check below exercises precisely the code used by the portal response slot.
#include "../src/PortalClicker.cpp"

struct IntPair { int x; int y; };
struct StreamTuple { uint node; QVariantMap properties; };
using StreamList = QList<StreamTuple>;
Q_DECLARE_METATYPE(IntPair)
Q_DECLARE_METATYPE(StreamTuple)
Q_DECLARE_METATYPE(StreamList)

QDBusArgument &operator<<(QDBusArgument &arg, const IntPair &pair) {
    arg.beginStructure(); arg << pair.x << pair.y; arg.endStructure(); return arg;
}
const QDBusArgument &operator>>(const QDBusArgument &arg, IntPair &pair) {
    arg.beginStructure(); arg >> pair.x >> pair.y; arg.endStructure(); return arg;
}
QDBusArgument &operator<<(QDBusArgument &arg, const StreamTuple &stream) {
    arg.beginStructure(); arg << stream.node << stream.properties; arg.endStructure(); return arg;
}
const QDBusArgument &operator>>(const QDBusArgument &arg, StreamTuple &stream) {
    arg.beginStructure(); arg >> stream.node >> stream.properties; arg.endStructure(); return arg;
}

class FakePortal : public QObject, public QDBusContext {
    Q_OBJECT
public:
    using QObject::QObject;
    int selectDevicesCalls = 0;
    int selectSourcesCalls = 0;
    int startCalls = 0;
    int motionCalls = 0;
    int absoluteMotionCalls = 0;
    int buttonCalls = 0;
    QVector<QPair<int, uint>> buttonEvents;
    QPointF pointer{20, 20};
    bool unpositioned = false;
    bool shortMotion = false;
    bool blocked = false;
    QVector<QPointF> presses;

    QDBusObjectPath responsePath(const QString &sender, const QVariantMap &options,
                                 const QVariantMap &results) {
        QString normalized = sender;
        normalized.remove(QLatin1Char(':'));
        normalized.replace(QLatin1Char('.'), QLatin1Char('_'));
        const QString path = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2")
                                 .arg(normalized, options.value(QStringLiteral("handle_token")).toString());
        QTimer::singleShot(0, this, [path, results] {
            auto signal = QDBusMessage::createSignal(path, QStringLiteral("org.freedesktop.portal.Request"),
                                                     QStringLiteral("Response"));
            signal.setArguments({uint(0), results});
            QDBusConnection::sessionBus().send(signal);
        });
        return QDBusObjectPath(path);
    }
};

class RemoteDesktop : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.RemoteDesktop")
public:
    explicit RemoteDesktop(FakePortal *portal) : QDBusAbstractAdaptor(portal), portal_(portal) {}
public slots:
    QDBusObjectPath CreateSession(const QVariantMap &options) {
        QString sender = portal_->message().service();
        QString normalized = sender;
        normalized.remove(QLatin1Char(':'));
        normalized.replace(QLatin1Char('.'), QLatin1Char('_'));
        // The success dictionary deliberately carries a D-Bus *string* (`s`),
        // whereas the method reply itself is an object path (`o`).
        const QString session = QStringLiteral("/org/freedesktop/portal/desktop/session/%1/%2")
                                    .arg(normalized,
                                         options.value(QStringLiteral("session_handle_token")).toString());
        return portal_->responsePath(sender, options,
                                     {{QStringLiteral("session_handle"), session}});
    }
    QDBusObjectPath SelectDevices(const QDBusObjectPath &, const QVariantMap &options) {
        ++portal_->selectDevicesCalls;
        return portal_->responsePath(portal_->message().service(), options, {});
    }
    QDBusObjectPath Start(const QDBusObjectPath &, const QString &, const QVariantMap &options) {
        ++portal_->startCalls;
        const QRect geometry = QGuiApplication::primaryScreen()->geometry();
        QVariantMap properties{{QStringLiteral("source_type"), uint(1)},
                               {QStringLiteral("size"), QVariant::fromValue(IntPair{geometry.width(), geometry.height()})}};
        if (!portal_->unpositioned)
            properties.insert(QStringLiteral("position"),
                              QVariant::fromValue(IntPair{geometry.x(), geometry.y()}));
        StreamTuple stream{42, properties};
        return portal_->responsePath(portal_->message().service(), options,
            {{QStringLiteral("devices"), uint(2)},
             {QStringLiteral("streams"), QVariant::fromValue(StreamList{stream})}});
    }
    void NotifyPointerMotion(const QDBusObjectPath &, const QVariantMap &, double dx, double dy) {
        ++portal_->motionCalls;
        if (portal_->blocked) return;
        portal_->pointer += QPointF(dx, dy);
        // Model a monitor crossing consuming 100 logical pixels.
        if (portal_->shortMotion && portal_->motionCalls == 1)
            portal_->pointer.ry() -= 100;
        if (portal_->shortMotion && portal_->motionCalls == 3)
            portal_->pointer.rx() += 100;
    }
    void NotifyPointerMotionAbsolute(const QDBusObjectPath &, const QVariantMap &, uint,
                                     double x, double y) {
        ++portal_->absoluteMotionCalls;
        const QRect geometry = QGuiApplication::primaryScreen()->geometry();
        portal_->pointer = QPointF(geometry.x() + x, geometry.y() + y);
    }
    void NotifyPointerButton(const QDBusObjectPath &, const QVariantMap &, int button, uint state) {
        ++portal_->buttonCalls;
        if (state) portal_->presses.append(portal_->pointer);
        portal_->buttonEvents.push_back({button, state});
    }
private:
    FakePortal *portal_;
};

class ScreenCast : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.portal.ScreenCast")
public:
    explicit ScreenCast(FakePortal *portal) : QDBusAbstractAdaptor(portal), portal_(portal) {}
public slots:
    QDBusObjectPath SelectSources(const QDBusObjectPath &, const QVariantMap &options) {
        ++portal_->selectSourcesCalls;
        return portal_->responsePath(portal_->message().service(), options, {});
    }
private:
    FakePortal *portal_;
};

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    if (app.arguments().contains(QStringLiteral("--decode-only"))) {
        const QString path = QStringLiteral("/org/freedesktop/portal/desktop/session/1_42/vimwhere_abc");
        const QVariantMap wireResults{{QStringLiteral("session_handle"), path}};
        if (sessionPathFromVariant(wireResults.value(QStringLiteral("session_handle"))) != path ||
            sessionPathFromVariant(QVariant::fromValue(QDBusVariant(path))) != path ||
            sessionPathFromVariant(QVariant::fromValue(QDBusObjectPath(path))) != path ||
            !sessionPathFromVariant(QStringLiteral("not/an/object/path")).isEmpty()) {
            qCritical() << "Portal session handle decode regression failed";
            return 1;
        }
        qInfo() << "portal session handle decode checks passed";
        return 0;
    }
    qDBusRegisterMetaType<IntPair>();
    qDBusRegisterMetaType<StreamTuple>();
    qDBusRegisterMetaType<StreamList>();
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.registerService(QStringLiteral("org.freedesktop.portal.Desktop"))) {
        qCritical() << "Cannot start private test portal:" << bus.lastError().message();
        return 1;
    }
    FakePortal portal;
    portal.unpositioned = app.arguments().contains(QStringLiteral("--unpositioned"));
    portal.shortMotion = app.arguments().contains(QStringLiteral("--short-motion"));
    portal.blocked = app.arguments().contains(QStringLiteral("--blocked"));
    const QPointF first(320, 280), second(120, 80);
    const bool restartPortal = app.arguments().contains(QStringLiteral("--restart-portal"));
    RemoteDesktop remote(&portal);
    ScreenCast screen(&portal);
    if (!bus.registerObject(QStringLiteral("/org/freedesktop/portal/desktop"), &portal,
                            QDBusConnection::ExportAdaptors)) {
        qCritical() << "Cannot export test portal:" << bus.lastError().message();
        return 1;
    }
    PortalClicker clicker;
    int readyCount = 0;
    int completedClicks = 0;
    bool lostPortal = false;
    QString error;
    QObject::connect(&clicker, &PortalClicker::readyChanged, &app, [&](bool value) {
        if (value) {
            ++readyCount;
            if (restartPortal && readyCount == 1) {
                QTimer::singleShot(0, &app, [&] {
                    if (!bus.unregisterService(QStringLiteral("org.freedesktop.portal.Desktop"))) {
                        error = QStringLiteral("could not stop test portal");
                        app.quit();
                    }
                });
            } else
                clicker.clickGlobal(first, [&] { return std::optional<QPointF>(portal.pointer); });
        }
    });
    QObject::connect(&clicker, &PortalClicker::clickFinished, &app,
                     [&](bool success, const QString &message) {
        if (!success) {
            error = message;
            app.quit();
            return;
        }
        if (completedClicks++ == 0)
            clicker.clickGlobal(second, [&] { return std::optional<QPointF>(portal.pointer); },
                                PortalClicker::Button::Right);
        else
            app.quit();
    });
    QObject::connect(&clicker, &PortalClicker::sessionFailed, &app, [&](const QString &value) {
        if (restartPortal && readyCount == 1 && !lostPortal && !clicker.isReady()) {
            lostPortal = true;
            if (bus.registerService(QStringLiteral("org.freedesktop.portal.Desktop"))) {
                clicker.prepare();
                return;
            }
        }
        error = value; app.quit();
    });
    QTimer::singleShot(5000, &app, [&] { error = QStringLiteral("timed out"); app.quit(); });
    clicker.prepare();
    app.exec();
    if (portal.blocked)
        return error == QStringLiteral("Portal pointer did not reach the selected target") &&
               portal.motionCalls == 1 && portal.buttonCalls == 0 ? 0 : 1;
    const int expectedSessions = restartPortal ? 2 : 1;
    if (!error.isEmpty() || readyCount != expectedSessions || !clicker.isReady() ||
        lostPortal != restartPortal || portal.selectDevicesCalls != expectedSessions ||
        portal.selectSourcesCalls != expectedSessions || portal.startCalls != expectedSessions ||
        portal.presses != QVector<QPointF>{first, second} ||
        completedClicks != 2 || portal.buttonCalls != 4 ||
        portal.buttonEvents != QVector<QPair<int, uint>>{{0x110, 1}, {0x110, 0},
                                                        {0x111, 1}, {0x111, 0}} ||
        (portal.unpositioned && (portal.motionCalls != (portal.shortMotion ? 4 : 2) || portal.absoluteMotionCalls != 0 ||
                                 portal.pointer != second)) ||
        (!portal.unpositioned && (portal.motionCalls != 0 || portal.absoluteMotionCalls != 2))) {
        qCritical() << "Portal session regression failed:" << error
                    << "ready sessions:" << readyCount << "lost portal:" << lostPortal
                    << "setup calls:" << portal.selectDevicesCalls << portal.selectSourcesCalls << portal.startCalls;
        return 1;
    }
    qInfo() << "portal session regression passed";
    return 0;
}

#include "portal_session.moc"
