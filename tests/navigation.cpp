#include "../src/NavigationMath.h"
#include "../src/HintLabels.h"

#include <QCoreApplication>
#include <QDebug>
#include <QSet>
#include <algorithm>
#include <array>

static bool check(bool value, const char *name) {
    if (!value) qCritical() << "FAIL:" << name;
    return value;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    bool ok = true;
    {
        HintLabels labels;
        QVector<HintTarget> targets;
        const auto target = [](const QString &window, const QString &object, const QPointF &point) {
            HintTarget value;
            value.windowId = window;
            value.objectId = object;
            value.globalPoint = point;
            return value;
        };
        targets << target(QStringLiteral("w1"), QStringLiteral("a"), {10, 10})
                << target(QStringLiteral("w1"), QStringLiteral("b"), {20, 20})
                << target(QStringLiteral("w2"), QStringLiteral("a"), {30, 30})
                << target(QStringLiteral("w1"), QStringLiteral("removed"), {40, 40});
        labels.assign(targets);
        const QString aLabel = targets[0].label;
        const QString bLabel = targets[1].label;
        const QString otherWindowLabel = targets[2].label;
        std::swap(targets[0], targets[1]); // reorder and move the same object
        targets[1].globalPoint = {900, 700};
        targets.removeLast(); // removal
        targets << target(QStringLiteral("w1"), QStringLiteral("new"), {50, 50}); // insertion
        labels.assign(targets);
        ok &= check(targets[0].objectId == QStringLiteral("b") && targets[0].label == bLabel &&
                        targets[1].objectId == QStringLiteral("a") && targets[1].label == aLabel &&
                        targets[2].label == otherWindowLabel,
                    "object labels survive reorder and movement, with insertion and removal");

        QVector<HintTarget> fallback;
        fallback << target(QStringLiteral("w1"), QString(), {12.2, 18.7})
                 << target(QStringLiteral("w1"), QString(), {99, 99});
        labels.assign(fallback);
        const QString pointLabel = fallback[0].label;
        std::swap(fallback[0], fallback[1]);
        fallback[1].clientRect = QRectF(1, 2, 30, 40);
        fallback[1].globalPoint = {13.4, 20.6};
        labels.assign(fallback);
        ok &= check(fallback[1].label == pointLabel,
                    "empty object id falls back to the rounded window-local point");
        QVector<HintTarget> collision;
        collision << target(QStringLiteral("w1"), QStringLiteral("dup"), {12, 12})
                  << target(QStringLiteral("w1"), QStringLiteral("dup"), {14, 14})
                  << target(QStringLiteral("w1"), QString(), {12.3, 18.7})
                  << target(QStringLiteral("w1"), QString(), {12.4, 18.6});
        labels.assign(collision);
        QSet<QString> assigned;
        for (const auto &item : collision) assigned.insert(item.label);
        ok &= check(assigned.size() == collision.size(), "label assignment avoids identity collisions");
    }
    HintLabels boundaryLabels;
    for (const int count : {169, 170, 169}) {
        QVector<HintTarget> targets;
        targets.reserve(count);
        for (int i = 0; i < count; ++i) {
            HintTarget item;
            item.windowId = QStringLiteral("w%1").arg(i);
            item.objectId = QStringLiteral("o%1").arg(i);
            targets.push_back(item);
        }
        boundaryLabels.assign(targets);
        QSet<QString> assigned;
        for (const auto &item : targets) {
            assigned.insert(item.label);
            ok &= check(item.label.size() == NavigationMath::hintCodeLength(count),
                        "fresh labels use the shortest length for the target count");
            QString reverse = item.label;
            std::reverse(reverse.begin(), reverse.end());
            assigned.insert(reverse);
        }
        ok &= check(assigned.size() == 2 * count,
                    "fresh forward and reverse labels are unique");
    }
    ok &= check(NavigationMath::hintCodeLength(1) == 2, "even one hint has two distinct ends");
    ok &= check(NavigationMath::hintCodeLength(169) == 2, "169 hints use two keys");
    ok &= check(NavigationMath::hintCodeLength(170) == 3, "170 hints use three keys");
    ok &= check(NavigationMath::hintCodeLength(4394) == 3, "4394 hints use three keys");
    ok &= check(NavigationMath::hintCodeLength(4395) == 4, "4395 hints use four keys");
    for (const int count : {1, 13, 50, 169, 170, 300, 338, 500, 900, 4394, 4395}) {
        std::array<int, NavigationMath::hintEndAlphabetSize> left{}, right{};
        QSet<QString> codes;
        for (int i = 0; i < count; ++i) {
            const QString label = NavigationMath::hintLabel(i, NavigationMath::hintCodeLength(count));
            ++left.at(label.front().unicode() - 'A');
            ++right.at(label.back().unicode() - 'N');
            QString reverse = label;
            std::reverse(reverse.begin(), reverse.end());
            codes.insert(label);
            codes.insert(reverse);
            ok &= check(!NavigationMath::isReverseHintInput(label) &&
                            NavigationMath::isReverseHintInput(reverse),
                        "the first key distinguishes forward and reverse labels");
        }
        for (const auto &groups : {left, right}) {
            const auto [smallest, largest] = std::minmax_element(groups.begin(), groups.end());
            ok &= check(*largest - *smallest <= 1, "first key groups are balanced in both directions");
        }
        ok &= check(codes.size() == 2 * count, "forward and reverse hint codes are unique");
    }
    const QString label = QStringLiteral("BCP");
    const auto remaining = [&label](QStringView input) {
        return NavigationMath::remainingHintLabel(label, input);
    };
    ok &= check(remaining(u"") == QStringView(u"BCP"), "empty input shows the full label");
    ok &= check(remaining(u"B") == QStringView(u"CP") && remaining(u"BC") == QStringView(u"P"),
                "forward input removes characters from the left");
    ok &= check(remaining(u"P") == QStringView(u"BC") && remaining(u"PC") == QStringView(u"B"),
                "reverse input removes characters from the right");
    ok &= check(remaining(u"BCP") == QStringView(u"") && remaining(u"PCB") == QStringView(u""),
                "both full sequences select the same hint");
    ok &= check(!remaining(u"C") && !remaining(u"PB") && !remaining(u"PCC") && !remaining(u"BCPP"),
                "mismatched or excessive input does not select the hint");
    const QRectF desktop(0, 0, 900, 900);
    ok &= check(NavigationMath::gridCell(desktop, 1) == QRectF(0, 0, 300, 300), "top left grid cell");
    ok &= check(NavigationMath::gridCell(desktop, 9) == QRectF(600, 600, 300, 300), "bottom right grid cell");
    const QVector<QRect> staggered{QRect(0, 0, 900, 400), QRect(900, 300, 900, 400)};
    ok &= check(NavigationMath::visibleParts(QRectF(0, 700, 300, 200), staggered).isEmpty(),
                "empty gap in staggered monitors is rejected");
    ok &= check(NavigationMath::visibleParts(QRectF(800, 300, 200, 100), staggered).size() == 2,
                "cell split across displays requires more narrowing");
    ok &= check(NavigationMath::visibleParts(QRectF(50, 50, 100, 100), staggered).size() == 1,
                "single monitor cell can be clicked");
    // Qt/KWin use logical coordinates here; scale changes physical pixel
    // density, while each monitor's own origin determines its QML-local point.
    const QRect leftScreen(-1600, -200, 1600, 900);  // e.g. 1.0 scale
    const QRect rightScreen(0, 0, 2560, 1440);       // e.g. 1.5 scale
    const QPointF leftHint(-800, 250);
    const QPointF rightHint(1920, 1080);
    ok &= check(NavigationMath::containsGlobalPoint(leftScreen, leftHint) &&
                    NavigationMath::screenLocalPoint(leftHint, leftScreen) == QPointF(800, 450),
                "hint on negative-origin display maps to local logical coordinates");
    ok &= check(!NavigationMath::containsGlobalPoint(leftScreen, rightHint) &&
                    NavigationMath::containsGlobalPoint(rightScreen, rightHint) &&
                    NavigationMath::screenLocalPoint(rightHint, rightScreen) == QPointF(1920, 1080),
                "scaled display hint stays in its own local logical coordinate space");
    const auto rightBottom = NavigationMath::visibleParts(
        NavigationMath::gridCell(QRectF(rightScreen), 9), {leftScreen, rightScreen});
    ok &= check(rightBottom.size() == 1 &&
                    qAbs(rightBottom.first().x() - 1706.6666666667) < 0.001 &&
                    qAbs(rightBottom.first().y() - 960) < 0.001 &&
                    qAbs(rightBottom.first().right() - QRectF(rightScreen).right()) < 0.001 &&
                    qAbs(rightBottom.first().bottom() - QRectF(rightScreen).bottom()) < 0.001,
                "grid on scaled display clips to the selected display bounds");
    if (ok) qInfo() << "navigation checks passed";
    return ok ? 0 : 1;
}
