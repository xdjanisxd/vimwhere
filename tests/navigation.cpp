#include "../src/NavigationMath.h"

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
