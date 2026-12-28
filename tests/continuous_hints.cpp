#include "../src/AppController.h"
#include "../src/OverlayView.h"
#include <LayerShellQt/window.h>

#include <QApplication>
#include <QKeyEvent>
#include <QWidget>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScreen>
#include <QThread>
#include <cstdio>
#include <cstdlib>

namespace {
QVector<QPointF> clicks;
int scans = 0;
QVector<PortalClicker::Button> buttons;

void check(bool condition, const char *message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::abort();
    }
}

template<typename Predicate>
bool waitFor(Predicate predicate, int timeoutMs = 1800) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (predicate()) return true;
        QThread::msleep(2);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return predicate();
}

QJsonObject snapshot() {
    QJsonObject window;
    window.insert(QStringLiteral("id"), QStringLiteral("target-window"));
    window.insert(QStringLiteral("client"), QJsonArray{100, 100, 400, 300});
    window.insert(QStringLiteral("frame"), QJsonArray{90, 90, 420, 330});
    window.insert(QStringLiteral("desktop"), false);
    window.insert(QStringLiteral("opacity"), 1.0);

    QJsonObject result;
    result.insert(QStringLiteral("windows"), QJsonArray{window});
    result.insert(QStringLiteral("screens"), QJsonArray{});
    result.insert(QStringLiteral("activeScreen"), QGuiApplication::primaryScreen()->name());
    result.insert(QStringLiteral("cursor"), QJsonArray{10, 10});
    return result;
}
}

// The controller is the production implementation. These two collaborators
// are deterministic fakes so the test never starts AT-SPI or a desktop portal.
PortalClicker::PortalClicker(QObject *parent) : QObject(parent) {}
PortalClicker::~PortalClicker() = default;
void PortalClicker::prepare() { emit readyChanged(true); }
void PortalClicker::clickGlobal(const QPointF &point,
        std::function<std::optional<QPointF>()>, Button button) {
    clicks.push_back(point);
    buttons.push_back(button);
}
bool PortalClicker::isReady() const { return true; }
QString PortalClicker::errorString() const { return {}; }
void PortalClicker::onRequestResponse(uint, const QVariantMap &) {}
void PortalClicker::onSessionClosed() {}

HintScanWorker::HintScanWorker(QObject *parent) : QObject(parent) {}
HintScanWorker::HintScanWorker(QString, QStringList, QObject *parent) : QObject(parent) {}
HintScanWorker::~HintScanWorker() = default;
void HintScanWorker::warmUp(std::function<void(QString)> done) { if (done) done({}); }
void HintScanWorker::prepare(std::function<void(QString)> done) { if (done) done({}); }
void HintScanWorker::probe(QJsonObject, std::function<void(TargetScanner::ProbeResult)> done) {
    TargetScanner::ProbeResult result;
    result.status = TargetScanner::ProbeStatus::Ready;
    done(std::move(result));
}
void HintScanWorker::scan(QJsonObject, std::function<void(TargetScanner::Result)> done) {
    TargetScanner::Result result;
    HintTarget target;
    target.windowId = QStringLiteral("target-window");
    target.clientRect = QRectF(100, 100, 400, 300);
    target.objectId = QStringLiteral("button");
    target.globalPoint = QPointF(150 + ++scans, 150);
    if (scans > 1) {
        HintTarget inserted = target;
        inserted.objectId = QStringLiteral("new-button");
        inserted.globalPoint = QPointF(250, 150);
        result.targets.push_back(inserted);
    }
    result.targets.push_back(target);
    done(std::move(result));
}
void HintScanWorker::cancel() {}

class ContinuousHintsTest {
public:
    static void run() {
        AppController controller;
        controller.m_kwin.Snapshot(QString::fromUtf8(QJsonDocument(snapshot()).toJson(QJsonDocument::Compact)));

        const bool wayland = QGuiApplication::platformName() == QStringLiteral("wayland");
        controller.ensureOverlays();
        auto *overlay = controller.m_overlays.first();
        const auto press = [&](int key, const QString &text) {
            if (wayland)
                check(waitFor([&] { return QGuiApplication::focusWindow() == overlay; }),
                      "The compositor did not return keyboard focus to the hints");
            QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier, text);
            QApplication::sendEvent(overlay, &event);
        };
        controller.openHints();
        auto ticking = snapshot();
        auto window = ticking.value("windows").toArray().first().toObject();
        window.insert("title", "Progress 42%");
        ticking.insert("windows", QJsonArray{window});
        controller.m_kwin.Snapshot(QString::fromUtf8(QJsonDocument(ticking).toJson()));
        check(controller.isHintScanCurrent() && !controller.m_refreshTimer.isActive(),
              "Changing a caption during hydration must not restart the scan");
        check(waitFor([&] { return controller.m_mode == AppController::Mode::Hints; }),
              "Initial hint scan should publish the target");

        using Layer = LayerShellQt::Window;
        auto *layer = Layer::get(overlay);
        check(layer->keyboardInteractivity() == Layer::KeyboardInteractivityExclusive,
              "Hints should initially own the keyboard");

        // AN selects with the forward/left button. A successful click should
        // start a fresh scan and show the reappeared target again.
        press(Qt::Key_A, QStringLiteral("A"));
        press(Qt::Key_N, QStringLiteral("N"));
        check(waitFor([] { return clicks.size() == 1; }), "AN should dispatch one click");
        check(buttons.last() == PortalClicker::Button::Left, "AN should use the left button");
        // In a Wayland test session, reproduce a target taking keyboard
        // focus independently of the layer's requested interactivity.
        QWidget targetWindow;
        if (wayland) {
            targetWindow.show();
            targetWindow.activateWindow();
            check(waitFor([&] { return QGuiApplication::focusWindow() == targetWindow.windowHandle(); }),
                  "Test window must take focus before simulating portal completion");
        }
        emit controller.m_portal.clickFinished(true, {});
        check(layer->keyboardInteractivity() == Layer::KeyboardInteractivityNone,
              "Reset the previous keyboard request after clicking");
        check(waitFor([&] { return controller.m_mode == AppController::Mode::Hints; }),
              "Successful hint click should reopen hints after rescanning");

        check(layer->keyboardInteractivity() == Layer::KeyboardInteractivityExclusive,
              "Request exclusive keyboard focus again for the next hint");
        check(scans == 2 && controller.m_hints.last().label == QStringLiteral("AN"),
              "A moved button keeps its label when another target appears before it");

        // NA walks the same target from the opposite end and uses right click.
        press(Qt::Key_N, QStringLiteral("N"));
        press(Qt::Key_A, QStringLiteral("A"));
        check(waitFor([] { return clicks.size() == 2; }), "NA should dispatch a second click");
        check(clicks.last() == QPointF(152, 150), "Use fresh coordinates with the retained code");
        check(buttons.last() == PortalClicker::Button::Right, "NA should use the right button");
        emit controller.m_portal.clickFinished(true, {});
        check(waitFor([&] { return controller.m_mode == AppController::Mode::Hints; }),
              "A second successful hint click should reopen hints");

        press(Qt::Key_A, QStringLiteral("A"));
        press(Qt::Key_Space, QStringLiteral(" "));
        auto changed = snapshot();
        changed.insert(QStringLiteral("activeWindow"), QStringLiteral("target-window"));
        controller.m_kwin.Snapshot(QString::fromUtf8(QJsonDocument(changed).toJson()));
        check(waitFor([&] { return controller.m_mode == AppController::Mode::Hints; }) &&
                  controller.m_hintInput.isEmpty() && scans == 4 && clicks.size() == 2,
              "Refresh survives a focus change and does not select a stale partial hint");

        // Escape during the 90 ms dispatch delay invalidates the queued click.
        press(Qt::Key_A, QStringLiteral("A"));
        press(Qt::Key_N, QStringLiteral("N"));
        press(Qt::Key_Escape, {});
        QThread::msleep(115);
        QCoreApplication::processEvents();
        check(clicks.size() == 2 && controller.m_mode == AppController::Mode::Idle,
              "Escape before dispatch should cancel the click and remain closed");

        controller.openHints();
        check(waitFor([&] { return controller.m_mode == AppController::Mode::Hints; }),
              "Hints should open again after cancellation");
        press(Qt::Key_A, QStringLiteral("A"));
        press(Qt::Key_N, QStringLiteral("N"));
        check(waitFor([] { return clicks.size() == 3; }), "The next selection should dispatch");
        press(Qt::Key_Escape, {});
        emit controller.m_portal.clickFinished(true, {});
        QThread::msleep(115);
        QCoreApplication::processEvents();
        check(controller.m_mode == AppController::Mode::Idle,
              "Escape after dispatch should suppress automatic reopening");

        // Grid clicks share the portal but never enter the continuous hint loop.
        controller.openGrid();
        check(controller.m_mode == AppController::Mode::Grid, "Grid should open");
        press(Qt::Key_1, QStringLiteral("1"));
        press(Qt::Key_Return, {});
        check(waitFor([] { return clicks.size() == 4; }), "Grid selection should dispatch");
        emit controller.m_portal.clickFinished(true, {});
        QThread::msleep(115);
        QCoreApplication::processEvents();
        check(controller.m_mode == AppController::Mode::Idle,
              "Successful grid click must not auto-open hints");
    }
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    ContinuousHintsTest::run();
    std::puts("Continuous hint keyboard checks passed");
    return 0;
}
