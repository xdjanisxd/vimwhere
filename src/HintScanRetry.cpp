#include "HintScanRetry.h"

#include <QPointer>
#include <utility>

namespace {
constexpr int ProbeIntervalMs = 80;
constexpr int ProbeCount = 5;
constexpr int HydrationMs = ProbeCount * ProbeIntervalMs;
constexpr int WarmLayoutMs = 10000;
constexpr int MaxRecentLayouts = 4;

QHash<QString, int> countsByWindow(const TargetScanner::Result &result) {
    QHash<QString, int> counts;
    for (const auto &target : result.targets) ++counts[target.windowId];
    return counts;
}
}

HintScanRetry::HintScanRetry(QObject *parent) : QObject(parent) {
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &HintScanRetry::advance);
}

void HintScanRetry::start(Probe probe, Scan scan, Done completion, IsCurrent isCurrent,
                          QJsonObject layout, bool deferCollection) {
    cancel();
    m_probe = std::move(probe);
    m_scan = std::move(scan);
    m_completion = std::move(completion);
    m_isCurrent = std::move(isCurrent);
    // Focus does not change the surfaces scanned. The caller still checks
    // the complete snapshot for focus changes while a request is in flight.
    layout.remove(QStringLiteral("activeWindow"));
    layout.remove(QStringLiteral("activeScreen"));
    m_layout = std::move(layout);
    m_recent.removeIf([](const RecentLayout &entry) {
        return entry.lastSuccess.hasExpired(WarmLayoutMs);
    });
    m_warmIndex = -1;
    for (int i = 0; i < m_recent.size(); ++i) {
        if (m_recent[i].layout == m_layout) {
            m_warmIndex = i;
            break;
        }
    }
    m_deferred = deferCollection;
    m_waiting = false;
    m_startedHydration = false;
    m_active = true;
    m_elapsed.start();
    m_timer.start(0);
}

bool HintScanRetry::resumeCollection() {
    if (!m_active || !m_deferred || m_elapsed.hasExpired(WarmLayoutMs)) return false;
    if (m_warmIndex >= 0 && m_recent[m_warmIndex].lastSuccess.hasExpired(WarmLayoutMs)) return false;
    m_deferred = false;
    if (m_waiting) m_timer.start(0);
    return true;
}

void HintScanRetry::cancel() {
    ++m_generation;
    m_timer.stop();
    m_active = false;
    m_probe = {};
    m_scan = {};
    m_completion = {};
    m_isCurrent = {};
}

bool HintScanRetry::isCurrent(quint64 generation) {
    if (!m_active || generation != m_generation) return false;
    if (m_isCurrent && m_isCurrent()) return true;
    cancel();
    return false;
}

void HintScanRetry::advance() {
    const quint64 generation = m_generation;
    if (!isCurrent(generation)) return;
    const QPointer<HintScanRetry> self(this);

    if (m_warmIndex < 0 && (!m_startedHydration || m_elapsed.elapsed() < HydrationMs)) {
        // A shallow tree can appear complete before Chromium exposes its content.
        // Retain the full hydration window and use only the final collection.
        const Probe probe = m_probe;
        m_startedHydration = true;
        probe([self, generation](TargetScanner::ProbeResult) {
            if (!self || !self->isCurrent(generation)) return;
            const qint64 elapsed = self->m_elapsed.elapsed();
            // A slow provider can consume several intervals in one request.
            // Skip missed probes instead of issuing them back-to-back.
            const int delay = elapsed >= HydrationMs ? 0 : ProbeIntervalMs - int(elapsed % ProbeIntervalMs);
            self->m_timer.start(delay);
        });
        return;
    }

    // Portal consent can start the probes, but only a shortcut may collect
    // targets. Never publish coordinates gathered before that shortcut.
    if (m_deferred) {
        m_waiting = true;
        return;
    }
    const Scan scan = m_scan;
    scan([self, generation](TargetScanner::Result result) {
        if (!self || !self->isCurrent(generation)) return;
        const auto counts = countsByWindow(result);
        if (self->m_warmIndex >= 0) {
            const auto previous = self->m_recent.takeAt(std::exchange(self->m_warmIndex, -1));
            bool covered = result.error.isEmpty();
            for (auto it = previous.counts.cbegin(); it != previous.counts.cend(); ++it)
                if (counts.value(it.key()) < it.value()) covered = false;
            if (!covered) {
                self->m_elapsed.restart();
                self->m_timer.start(0);
                return;
            }
        }
        if (!self->m_layout.isEmpty() && result.error.isEmpty() && !counts.isEmpty()) {
            if (self->m_recent.size() == MaxRecentLayouts) self->m_recent.removeFirst();
            self->m_recent.push_back({self->m_layout, {}, counts});
            self->m_recent.last().lastSuccess.start();
        }
        self->complete(std::move(result));
    });
}

void HintScanRetry::complete(TargetScanner::Result result) {
    Done completion = std::move(m_completion);
    cancel();
    if (completion) completion(std::move(result));
}
