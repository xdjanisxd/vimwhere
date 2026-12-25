#pragma once

#include "NavigationMath.h"
#include "TargetScanner.h"

#include <QHash>
#include <QSet>

// Remember only the previous successful scan. A label is a presentation hint,
// never a source of coordinates for a later click.
class HintLabels {
public:
    void assign(QVector<HintTarget> &targets) {
        const int length = NavigationMath::hintCodeLength(targets.size());
        if (length != m_length) {
            m_previous.clear();
            m_length = length;
        }

        // Reserve surviving codes before any new target can claim one.
        QSet<QString> used;
        used.reserve(targets.size());
        for (auto &target : targets) {
            target.label = m_previous.take(key(target));
            if (!target.label.isEmpty()) used.insert(target.label);
        }

        m_previous.clear();
        m_previous.reserve(targets.size());
        int next = 0;
        for (auto &target : targets) {
            if (target.label.isEmpty()) {
                do {
                    target.label = NavigationMath::hintLabel(next++, length);
                } while (used.contains(target.label));
            }
            m_previous.insert(key(target), target.label);
        }
    }

private:
    using Key = QPair<QString, QString>;
    static Key key(const HintTarget &target) {
        if (!target.objectId.isEmpty()) return {target.windowId, target.objectId};
        const QPoint local = (target.globalPoint - target.clientRect.topLeft()).toPoint();
        return {target.windowId, QStringLiteral("@%1,%2").arg(local.x()).arg(local.y())};
    }

    QHash<Key, QString> m_previous;
    int m_length = 0;
};
