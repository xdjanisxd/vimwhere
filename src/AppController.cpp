#include "AppController.h"
#include "OverlayView.h"
#include "NavigationMath.h"

#include <QAction>
#include <QApplication>
#include <QIcon>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeySequence>
#include <QLoggingCategory>
#include <QQuickItem>
#include <QScreen>
#include <QSettings>
#include <QStyle>
#include <QTimer>
#include <QVariantMap>
#include <QDebug>
#include <KGlobalAccel>
#include <algorithm>
#include <utility>

namespace {
Q_LOGGING_CATEGORY(hintPerformance, "vimwhere.hints.performance", QtWarningMsg)

QElapsedTimer startedTimer() {
    QElapsedTimer timer;
    timer.start();
    return timer;
}

QJsonObject hintLayout(QJsonObject snapshot) {
    snapshot.remove(QStringLiteral("cursor"));
    snapshot.remove(QStringLiteral("activeWindow"));
    snapshot.remove(QStringLiteral("activeScreen"));
    // Live captions can change faster than hydration finishes. The worker
    // still receives the latest titles for matching on every probe and scan.
    QJsonArray windows;
    for (const auto &value : snapshot.value(QStringLiteral("windows")).toArray()) {
        auto window = value.toObject();
        window.remove(QStringLiteral("title"));
        windows.append(window);
    }
    snapshot.insert(QStringLiteral("windows"), windows);
    return snapshot;
}

const char *probeStatusName(TargetScanner::ProbeStatus status) {
    switch (status) {
    case TargetScanner::ProbeStatus::Ready: return "ready";
    case TargetScanner::ProbeStatus::NeedsHydration: return "needs-hydration";
    case TargetScanner::ProbeStatus::Failed: return "failed";
    }
    return "unknown";
}

void logHintScan(quint64 invocation, const char *phase, int attempt, const QElapsedTimer &timer,
                 const TargetScanner::Metrics &metrics, int matched, int unmatched,
                 int targets, const char *status) {
    qCDebug(hintPerformance).nospace() << "hint=" << invocation << " phase=" << phase
        << " attempt=" << attempt << " elapsed_ms=" << timer.elapsed()
        << " status=" << status << " matching_ms=" << metrics.matchingMs
        << " activation_ms=" << metrics.activationMs << " traversal_ms=" << metrics.traversalMs
        << " matched_windows=" << matched << " unmatched_windows=" << unmatched
        << " probed_windows=" << metrics.probedWindows << " visited_nodes=" << metrics.visitedNodes
        << " targets=" << targets << " depth_limit=" << metrics.depthLimitReached
        << " node_limit=" << metrics.nodeLimitReached << " child_limit=" << metrics.childLimitReached;
}
}

AppController::AppController(QObject *parent)
    : QObject(parent), m_kwin(this), m_portal(this) {
    connect(&m_portal, &PortalClicker::readyChanged, this, [this](bool ready) {
        if (ready && m_prepareAfterConsent && m_kwin.isReady()) {
            m_prepareAfterConsent = false;
            prepareHints(true);
        }
    });
    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(60);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] {
        render();
        prepareHints(false);
    });
    m_restoreFocusTimer.setSingleShot(true);
    m_restoreFocusTimer.setInterval(50);
    connect(&m_restoreFocusTimer, &QTimer::timeout, this, [this] {
        if (m_mode != Mode::Idle) return;
        const QString windowId = std::exchange(m_pendingRestoreWindowId, QString());
        if (!windowId.isEmpty()) m_kwin.activateWindow(windowId);
    });
    connect(&m_portal, &PortalClicker::clickFinished, this,
        [this](bool success, const QString &error) {
            const auto pending = std::exchange(m_pendingClick, std::nullopt);
            if (!pending) return;
            if (*pending == 0) {
                if (!success && m_mode == Mode::Idle) showError(error);
                return;
            }
            if (m_mode != Mode::ClickingHint || *pending != m_hintInvocation) return;
            if (!success) { showError(error); return; }
            // KWin may have focused the clicked window while the layer still
            // reports Exclusive. Commit None before requesting it again on
            // the next frame, otherwise repeating Exclusive has no effect.
            for (OverlayView *view : m_overlays) view->setKeyboardOwner(false);
            refreshHints(true);
        });
    connect(&m_portal, &PortalClicker::sessionFailed, this,
        [this](const QString &error) { showError(QStringLiteral("Pointer permission failed: %1").arg(error)); });
    connect(qApp, &QGuiApplication::screenAdded, this, [this] {
        if (m_mode != Mode::Idle) { closeMode(); showError(QStringLiteral("Display layout changed; invoke the command again")); }
        else cancelHintScan();
        QTimer::singleShot(0, this, [this] {
            ensureOverlays();
            if (m_mode != Mode::Idle) render();
        });
    });
    connect(qApp, &QGuiApplication::screenRemoved, this, [this] {
        if (m_mode != Mode::Idle) { closeMode(); showError(QStringLiteral("Display layout changed; invoke the command again")); }
        else cancelHintScan();
        QTimer::singleShot(0, this, [this] {
            ensureOverlays();
            if (m_mode != Mode::Idle) render();
        });
    });
    connect(&m_kwin, &KWinBridge::snapshotChanged, this, [this] {
        if (!m_hintLayout || isHintScanCurrent()) return;
        if (m_mode == Mode::RefreshingHints) refreshHints(true);
        else cancelHintScan();
    });
}

bool AppController::start() {
    if (QGuiApplication::platformName() != QStringLiteral("wayland")) {
        qCritical() << "Vimwhere requires a native Wayland Qt session";
        return false;
    }
    if (!m_kwin.start()) {
        qCritical().noquote() << m_kwin.errorString();
        return false;
    }
    ensureOverlays();
    m_hintScanWorker.warmUp([timer = startedTimer()](const QString &error) {
        qCDebug(hintPerformance).nospace() << "phase=accessibility-startup elapsed_ms="
            << timer.elapsed() << " ok=" << error.isEmpty();
        if (!error.isEmpty()) qWarning().noquote() << "AT-SPI startup:" << error;
    });
    QSettings settings;
    const QKeySequence hintKey(settings.value(QStringLiteral("shortcuts/hints"),
        QStringLiteral("Ctrl+Alt+F")).toString());
    const QKeySequence gridKey(settings.value(QStringLiteral("shortcuts/grid"),
        QStringLiteral("Ctrl+Alt+G")).toString());
    m_hintAction = new QAction(QStringLiteral("Show Hints"), this);
    m_hintAction->setObjectName(QStringLiteral("show-hints"));
    m_gridAction = new QAction(QStringLiteral("Open Grid"), this);
    m_gridAction->setObjectName(QStringLiteral("show-grid"));
    const bool hintsRegistered = KGlobalAccel::setGlobalShortcut(m_hintAction, {hintKey});
    const bool gridRegistered = KGlobalAccel::setGlobalShortcut(m_gridAction, {gridKey});
    connect(m_hintAction, &QAction::triggered, this, &AppController::openHints);
    connect(m_gridAction, &QAction::triggered, this, &AppController::openGrid);
    qInfo() << "Vimwhere running; hints:" << KGlobalAccel::self()->shortcut(m_hintAction)
            << "grid:" << KGlobalAccel::self()->shortcut(m_gridAction);
    if (!hintsRegistered || !gridRegistered) {
        qWarning() << "Could not register both Vimwhere shortcuts";
#ifdef VIMWHERE_LIVE_RELOAD
        return false;
#endif
    }
    setupTray();
#ifdef VIMWHERE_LIVE_RELOAD
    if (m_kwin.isReady()) emit startupReady();
    else connect(&m_kwin, &KWinBridge::readyChanged, this, [this](bool ready) {
        if (ready) emit startupReady();
    }, Qt::SingleShotConnection);
#endif
    return true;
}

void AppController::setupTray() {
    m_trayMenu.addAction(m_hintAction);
    m_trayMenu.addAction(m_gridAction);
    m_trayMenu.addSeparator();
    m_trayMenu.addAction(QStringLiteral("Quit"), qApp, &QCoreApplication::quit);
    m_trayIcon.setIcon(QIcon::fromTheme(QStringLiteral("preferences-desktop-accessibility"),
        QApplication::style()->standardIcon(QStyle::SP_ComputerIcon)));
    m_trayIcon.setToolTip(QStringLiteral("Vimwhere"));
    m_trayIcon.setContextMenu(&m_trayMenu);
    m_trayIcon.show();
}

void AppController::ensureOverlays() {
    const auto screens = QGuiApplication::screens();
    if (m_overlays.size() == screens.size()) {
        bool same = true;
        for (int i = 0; i < screens.size(); ++i)
            if (m_overlays[i]->screen() != screens[i]) same = false;
        if (same) return;
    }
    qDeleteAll(m_overlays);
    m_overlays.clear();
    for (QScreen *screen : screens) {
        auto *view = new OverlayView(screen);
        connect(view, &OverlayView::keyInput, this, &AppController::handleKey);
        view->setPresentation(QString(), {}, {});
        view->setKeyboardOwner(false);
        view->show();
        m_overlays.push_back(view);
    }
}

void AppController::openHints() {
    m_hintOpenedAt = startedTimer();
    QString returnWindowId = m_kwin.snapshot().value(QStringLiteral("activeWindow")).toString();
    if (returnWindowId.isEmpty())
        returnWindowId = m_mode == Mode::Idle ? m_pendingRestoreWindowId : m_hintReturnWindowId;
    if (m_preparingHints && m_portal.isReady() && isHintScanCurrent() &&
        (!m_hintScanRetry.isActive() || m_hintScanRetry.resumeCollection())) {
        m_restoreFocusTimer.stop();
        m_pendingRestoreWindowId.clear();
        m_hintReturnWindowId = returnWindowId;
        m_preparingHints = false;
        m_mode = Mode::RefreshingHints;
        render();
        return;
    }
    closeMode();
    if (!m_portal.isReady()) {
        m_prepareAfterConsent = true;
        m_portal.prepare();
        qInfo() << "Complete the portal permission dialog, then invoke hints again";
        return;
    }
    if (!m_kwin.isReady()) {
        showError(QStringLiteral("KWin geometry bridge is not ready: %1").arg(m_kwin.errorString()));
        return;
    }
    m_hintReturnWindowId = returnWindowId;
    m_mode = Mode::RefreshingHints;
    render();
    prepareHints(false);
}

void AppController::refreshHints(bool waitForLayout) {
    // Retire old labels immediately. Space keeps the current keyboard owner.
    m_hintOpenedAt = startedTimer();
    cancelHintScan();
    m_mode = Mode::RefreshingHints;
    m_hints.clear();
    m_hintInput.clear();
    for (OverlayView *view : m_overlays)
        view->setPresentation(QStringLiteral("Refreshing hints…"), {}, {});
    // A click can activate a window or open a menu after the button release.
    if (waitForLayout) m_refreshTimer.start();
    else prepareHints(false);
}

void AppController::prepareHints(bool deferCollection) {
    m_preparingHints = deferCollection;
    const quint64 invocation = ++m_hintInvocation;
    m_hintProbeNumber = 0;
    m_hintScanNumber = 0;
    m_hintLayout = hintLayout(m_kwin.snapshot());
    m_hintScanWorker.prepare([this, invocation, timer = startedTimer()](const QString &error) {
        if (!isHintScanCurrent()) {
            if (m_mode == Mode::RefreshingHints) refreshHints(true);
            else cancelHintScan();
            return;
        }
        qCDebug(hintPerformance).nospace() << "hint=" << invocation << " phase=accessibility elapsed_ms="
            << timer.elapsed() << " ok=" << error.isEmpty();
        if (!error.isEmpty()) {
            if (m_preparingHints) cancelHintScan();
            else showError(error);
            return;
        }
        startHintScan();
    });
}

void AppController::startHintScan() {
    const quint64 invocation = m_hintInvocation;
    m_hintScanRetry.start(
        [this, invocation](HintScanRetry::ProbeDone done) {
            const int attempt = ++m_hintProbeNumber;
            m_hintScanWorker.probe(m_kwin.snapshot(),
                [invocation, attempt, timer = startedTimer(), done = std::move(done)](TargetScanner::ProbeResult result) {
                    logHintScan(invocation, "probe", attempt, timer, result.metrics,
                        result.matchedWindows, result.unmatchedWindows, 0, probeStatusName(result.status));
                    done(std::move(result));
                });
        },
        [this, invocation](HintScanRetry::Done done) {
            m_hintScanWorker.scan(m_kwin.snapshot(),
                [invocation, attempt = ++m_hintScanNumber, timer = startedTimer(), done = std::move(done)](TargetScanner::Result result) {
                    logHintScan(invocation, "final-scan", attempt, timer, result.metrics, result.matchedWindows,
                        result.unmatchedWindows, result.targets.size(), result.error.isEmpty() ? "ok" : "failed");
                    done(std::move(result));
                });
        },
        [this](TargetScanner::Result result) {
            if (!result.error.isEmpty()) {
                if (m_mode != Mode::RefreshingHints) { showError(result.error); return; }
                m_hintLayout.reset();
                m_mode = Mode::Hints;
                for (OverlayView *view : m_overlays)
                    view->setPresentation(result.error + QStringLiteral("  [Space / Esc]"), {}, {});
                return;
            }
            m_hintLayout.reset();
            m_hints = std::move(result.targets);
            m_hintLabels.assign(m_hints);
            m_hintInput.clear();
            m_mode = Mode::Hints;
            render(hintPerformance().isDebugEnabled());
        },
        [this] { return isHintScanCurrent(); }, *m_hintLayout, m_preparingHints);
}

bool AppController::isHintScanCurrent() const {
    return m_hintLayout && *m_hintLayout == hintLayout(m_kwin.snapshot());
}

void AppController::cancelHintScan() {
    m_refreshTimer.stop();
    m_preparingHints = false;
    m_hintScanRetry.cancel();
    m_hintScanWorker.cancel();
    m_hintLayout.reset();
    disconnect(m_hintFrameConnection);
    m_hintFrameConnection = {};
}

void AppController::openGrid() {
    closeMode();
    if (!m_portal.isReady()) {
        m_portal.prepare();
        qInfo() << "Complete the portal permission dialog, then open the grid again";
        return;
    }
    m_screenLayout = screenLayout();
    if (m_screenLayout.isEmpty()) { showError(QStringLiteral("No display geometry is available")); return; }
    if (m_screenLayout.size() > 9) { showError(QStringLiteral("Grid supports at most nine displays")); return; }
    m_gridScreenSelect = true;
    m_gridHistory.clear();
    m_gridMessage.clear();
    m_mode = Mode::Grid;
    render();
}

void AppController::showError(const QString &error) {
    cancelHintScan();
    qWarning().noquote() << "Vimwhere:" << error;
    m_error = error;
    m_mode = Mode::Error;
    render();
}

void AppController::closeMode() {
    m_prepareAfterConsent = false;
    m_restoreFocusTimer.stop();
    m_pendingRestoreWindowId.clear();
    m_hintReturnWindowId.clear();
    cancelHintScan();
    for (OverlayView *view : m_overlays) {
        view->setKeyboardOwner(false);
        view->setPresentation(QString(), {}, {});
    }
    m_mode = Mode::Idle;
    m_hints.clear();
    m_gridHistory.clear();
    m_gridMessage.clear();
    m_gridScreenSelect = false;
    m_hintInput.clear();
    m_error.clear();
}

void AppController::scheduleWindowFocus(const QString &windowId) {
    if (windowId.isEmpty()) return;
    m_pendingRestoreWindowId = windowId;
    m_restoreFocusTimer.start();
}

QVector<QRect> AppController::screenLayout() const {
    QVector<QRect> layout;
    for (QScreen *screen : QGuiApplication::screens()) layout.push_back(screen->geometry());
    return layout;
}

bool AppController::hintStillValid(const HintTarget &target) const {
    const auto windows = m_kwin.snapshot().value(QStringLiteral("windows")).toArray();
    int targetIndex = -1;
    for (int i = 0; i < windows.size(); ++i) {
        const auto w = windows[i].toObject();
        if (w.value(QStringLiteral("id")).toString() == target.windowId) {
            const auto a = w.value(QStringLiteral("client")).toArray();
            if (a.size() != 4 || QRectF(a[0].toDouble(), a[1].toDouble(),
                a[2].toDouble(), a[3].toDouble()) != target.clientRect) return false;
            targetIndex = i;
            break;
        }
    }
    if (targetIndex < 0) return false;
    for (int i = targetIndex + 1; i < windows.size(); ++i) {
        const auto w = windows[i].toObject();
        if (w.value(QStringLiteral("desktop")).toBool() || w.value(QStringLiteral("opacity")).toDouble(1.0) <= 0.01)
            continue;
        const auto a = w.value(QStringLiteral("frame")).toArray();
        if (a.size() == 4 && QRectF(a[0].toDouble(), a[1].toDouble(),
            a[2].toDouble(), a[3].toDouble()).contains(target.globalPoint)) return false;
    }
    return true;
}

void AppController::render(bool measureHintPresentation) {
    if (m_mode == Mode::Idle) return;
    ensureOverlays();
    if (m_overlays.isEmpty()) { qWarning() << "No overlay screen"; return; }
    QString prompt;
    if (m_mode == Mode::Error) prompt = QStringLiteral("Vimwhere: %1").arg(m_error);
    else if (m_mode == Mode::Grid) prompt = m_gridMessage;
    else if (m_mode == Mode::RefreshingHints) prompt = QStringLiteral("Searching for hints…");
    int focusIndex = 0;
    const QString active = m_kwin.snapshot().value(QStringLiteral("activeScreen")).toString();
    for (int i = 0; i < m_overlays.size(); ++i)
        if (m_overlays[i]->screen()->name() == active) focusIndex = i;
    if (measureHintPresentation) {
        const quint64 invocation = m_hintInvocation;
        qCDebug(hintPerformance).nospace() << "hint=" << invocation << " phase=overlay-request elapsed_ms="
            << m_hintOpenedAt.elapsed() << " targets=" << m_hints.size();
        m_hintFrameConnection = connect(m_overlays[focusIndex], &QQuickWindow::frameSwapped, this,
            [this, invocation] {
                if (m_mode != Mode::Hints || invocation != m_hintInvocation) return;
                qCDebug(hintPerformance).nospace() << "hint=" << invocation << " phase=first-frame elapsed_ms="
                    << m_hintOpenedAt.elapsed() << " targets=" << m_hints.size();
            }, Qt::ConnectionType(Qt::QueuedConnection | Qt::SingleShotConnection));
    }
    for (int i = 0; i < m_overlays.size(); ++i) {
        OverlayView *view = m_overlays[i];
        const QRectF screen = view->screen()->geometry();
        QVariantList hints, grid;
        if (m_mode == Mode::Hints) {
            for (const auto &hint : m_hints) {
                if (!NavigationMath::containsGlobalPoint(view->screen()->geometry(), hint.globalPoint)) continue;
                const auto remaining = NavigationMath::remainingHintLabel(hint.label, m_hintInput);
                if (!remaining) continue;
                QVariantMap item;
                const QPointF local = NavigationMath::screenLocalPoint(
                    hint.globalPoint, view->screen()->geometry());
                item.insert(QStringLiteral("x"), local.x());
                item.insert(QStringLiteral("y"), local.y());
                item.insert(QStringLiteral("label"), remaining->toString());
                hints << item;
            }
        } else if (m_mode == Mode::Grid) {
            if (m_gridScreenSelect) {
                QVariantMap item;
                item.insert(QStringLiteral("x"), 0);
                item.insert(QStringLiteral("y"), 0);
                item.insert(QStringLiteral("width"), screen.width());
                item.insert(QStringLiteral("height"), screen.height());
                item.insert(QStringLiteral("label"), QString::number(i + 1));
                grid << item;
            } else for (int row = 0; row < 3; ++row) for (int col = 0; col < 3; ++col) {
                const QRectF cell = NavigationMath::gridCell(m_gridBounds, row * 3 + col + 1);
                const QRectF visible = cell.intersected(screen);
                if (visible.isEmpty()) continue;
                QVariantMap item;
                item.insert(QStringLiteral("x"), visible.x() - screen.x());
                item.insert(QStringLiteral("y"), visible.y() - screen.y());
                item.insert(QStringLiteral("width"), visible.width());
                item.insert(QStringLiteral("height"), visible.height());
                item.insert(QStringLiteral("label"), QString::number(row * 3 + col + 1));
                grid << item;
            }
        }
        view->setKeyboardOwner(i == focusIndex);
        view->setPresentation(prompt, hints, grid);
        view->show();
    }
    m_overlays[focusIndex]->requestActivate();
}

void AppController::updateHintFilter() {
    const bool reverse = NavigationMath::isReverseHintInput(m_hintInput);
    QString suffix;
    if (reverse) {
        suffix = m_hintInput;
        std::reverse(suffix.begin(), suffix.end());
    }
    for (OverlayView *view : m_overlays) {
        auto *root = view->rootObject();
        // A development binary may load an older installed overlay.
        if (!root || !root->property("hintPrefix").isValid()) {
            render();
            return;
        }
        root->setProperty("hintPrefix", reverse ? QString() : m_hintInput);
        root->setProperty("hintSuffix", suffix);
    }
}

void AppController::handleKey(int key, const QString &text) {
    if (key == Qt::Key_Escape) {
        const QString restoreWindowId = m_mode == Mode::Grid ? QString() : m_hintReturnWindowId;
        closeMode();
        scheduleWindowFocus(restoreWindowId);
        return;
    }
    if (m_mode == Mode::Error || m_mode == Mode::RefreshingHints || m_mode == Mode::ClickingHint) return;
    if (m_mode == Mode::Hints && key == Qt::Key_Space) {
        refreshHints(false);
        return;
    }
    if (key == Qt::Key_Backspace) {
        if (m_mode == Mode::Hints) {
            if (!m_hintInput.isEmpty()) {
                m_hintInput.chop(1);
                updateHintFilter();
            }
            return;
        }
        if (m_mode == Mode::Grid && !m_gridHistory.isEmpty()) {
            m_gridBounds = m_gridHistory.takeLast();
            m_gridMessage.clear();
        } else if (m_mode == Mode::Grid && !m_gridScreenSelect) {
            m_gridScreenSelect = true;
            m_gridMessage.clear();
        }
        render();
        return;
    }
    if (m_mode == Mode::Hints) {
        if (text.size() != 1) return;
        const QChar letter = text[0].toUpper();
        if (letter < QLatin1Char('A') || letter > QLatin1Char('Z')) return;
        const QString candidate = m_hintInput + letter;
        for (int i = 0; i < m_hints.size(); ++i) {
            const auto remaining = NavigationMath::remainingHintLabel(m_hints[i].label, candidate);
            if (!remaining) continue;
            if (remaining->isEmpty()) {
                selectHint(i, NavigationMath::isReverseHintInput(candidate)
                    ? PortalClicker::Button::Right : PortalClicker::Button::Left);
            } else {
                m_hintInput = candidate;
                updateHintFilter();
            }
            return;
        }
    } else if (m_mode == Mode::Grid) {
        if (m_gridScreenSelect) {
            if (text.size() != 1 || text[0] < QLatin1Char('1') || text[0] > QLatin1Char('9')) return;
            const int screenIndex = text[0].digitValue() - 1;
            if (screenIndex >= m_screenLayout.size()) return;
            m_gridBounds = QRectF(m_screenLayout[screenIndex]);
            m_gridScreenSelect = false;
            m_gridHistory.clear();
            render();
            return;
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) { selectGrid(); return; }
        if (text.size() != 1 || text[0] < QLatin1Char('1') || text[0] > QLatin1Char('9')) return;
        const QRectF next = NavigationMath::gridCell(m_gridBounds, text[0].digitValue());
        if (NavigationMath::visibleParts(next, m_screenLayout).isEmpty()) {
            m_gridMessage = QStringLiteral("Empty cell; choose another"); render(); return;
        }
        m_gridHistory.push_back(m_gridBounds);
        m_gridBounds = next;
        m_gridMessage.clear();
        render();
    }
}

void AppController::selectHint(int index, PortalClicker::Button button) {
    const HintTarget target = m_hints[index];
    const quint64 invocation = m_hintInvocation;
    cancelHintScan();
    m_mode = Mode::ClickingHint;
    m_hints.clear();
    m_hintInput.clear();
    for (OverlayView *view : m_overlays) view->setPresentation(QString(), {}, {});
    QTimer::singleShot(90, this, [this, target, button, invocation] {
        if (m_mode != Mode::ClickingHint || invocation != m_hintInvocation) return;
        if (!hintStillValid(target)) {
            showError(QStringLiteral("Target window moved, closed, or became covered; select it again"));
            return;
        }
        if (!m_pendingClick && !target.windowId.isEmpty())
            m_hintReturnWindowId = target.windowId;
        dispatchClick(target.globalPoint, button, invocation);
    });
}

void AppController::dispatchClick(const QPointF &point, PortalClicker::Button button, quint64 invocation) {
    // Portal completion carries no request ID. Serialize clicks and associate
    // the reply with the originating hint invocation (zero denotes the grid).
    if (m_pendingClick) {
        showError(QStringLiteral("A portal click is already in progress"));
        return;
    }
    m_pendingClick = invocation;
    m_portal.clickGlobal(point, [this] { return m_kwin.cursorPosition(); }, button);
}

void AppController::selectGrid() {
    if (m_gridScreenSelect) return;
    const QVector<QRectF> visibleParts = NavigationMath::visibleParts(m_gridBounds, m_screenLayout);
    if (visibleParts.isEmpty()) { showError(QStringLiteral("Selected grid cell is outside all displays")); return; }
    if (visibleParts.size() > 1) {
        m_gridMessage = QStringLiteral("Narrow to one display before Enter");
        render();
        return;
    }
    const QPointF point = visibleParts.first().center();
    closeMode();
    const auto layout = m_screenLayout;
    QTimer::singleShot(90, &m_portal, [this, point, layout] {
        if (layout != screenLayout()) {
            showError(QStringLiteral("Display layout changed; select the grid point again"));
            return;
        }
        dispatchClick(point, PortalClicker::Button::Left, 0);
    });
}
