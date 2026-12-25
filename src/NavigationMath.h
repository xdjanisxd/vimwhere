#pragma once

#include <QRectF>
#include <QPointF>
#include <QRect>
#include <QVector>
#include <QString>
#include <QStringView>
#include <algorithm>
#include <optional>

namespace NavigationMath {
// QScreen::geometry() and the KWin/AT-SPI coordinates used by Vimwhere are
// in logical desktop coordinates. Convert a global point into the local
// coordinates of that screen's QML root, including negative monitor origins.
inline QPointF screenLocalPoint(const QPointF &globalPoint, const QRect &screen) {
    return globalPoint - QPointF(screen.topLeft());
}

inline bool containsGlobalPoint(const QRect &screen, const QPointF &globalPoint) {
    return QRectF(screen).contains(globalPoint);
}

// Use disjoint alphabets at the two ends so the first key determines
// the direction and every label can be entered in either direction.
constexpr int hintAlphabetSize = 26;
constexpr int hintEndAlphabetSize = hintAlphabetSize / 2;

inline int hintCodeLength(int count) {
    int length = 2;
    qint64 capacity = hintEndAlphabetSize * hintEndAlphabetSize;
    while (capacity < count) {
        ++length;
        capacity *= hintAlphabetSize;
    }
    return length;
}

inline QString hintLabel(int index, int length) {
    QString result(length, QLatin1Char('A'));
    const int end = index % hintEndAlphabetSize;
    result[length - 1] = QChar('A' + hintEndAlphabetSize + end);
    index /= hintEndAlphabetSize;
    for (int i = length - 2; i > 0; --i) {
        result[i] = QChar('A' + index % hintAlphabetSize);
        index /= hintAlphabetSize;
    }
    // Rotate each block of 13 starts by its end letter. Both ends cycle
    // evenly, and the end still determines how to undo the rotation.
    result[0] = QChar('A' + (index + end) % hintEndAlphabetSize);
    return result;
}

inline bool isReverseHintInput(QStringView input) {
    return !input.isEmpty() && input.front() >= QChar('A' + hintEndAlphabetSize);
}

inline std::optional<QStringView> remainingHintLabel(QStringView label, QStringView input) {
    if (input.size() > label.size()) return std::nullopt;
    if (isReverseHintInput(input)) {
        if (std::equal(input.begin(), input.end(), label.rbegin()))
            return label.first(label.size() - input.size());
    } else if (label.startsWith(input)) {
        return label.sliced(input.size());
    }
    return std::nullopt;
}

inline QRectF gridCell(const QRectF &bounds, int key) {
    if (key < 1 || key > 9 || !bounds.isValid()) return {};
    const int cell = key - 1;
    const qreal width = bounds.width() / 3.0, height = bounds.height() / 3.0;
    return {bounds.x() + (cell % 3) * width,
            bounds.y() + (cell / 3) * height, width, height};
}

inline QVector<QRectF> visibleParts(const QRectF &bounds, const QVector<QRect> &screens) {
    QVector<QRectF> parts;
    for (const QRect &screen : screens) {
        const QRectF part = bounds.intersected(QRectF(screen));
        if (!part.isEmpty()) parts.push_back(part);
    }
    return parts;
}
}
