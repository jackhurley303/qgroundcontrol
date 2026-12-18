#include "QGCFlickableScrollIndicatorTest.h"

#include <memory>

#include <QtQml/QQmlComponent>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>

#include "QGCPalette.h"

namespace {

constexpr const char* kFlickableQml = R"(
import QtQuick
import QGroundControl.Controls

QGCFlickable {
    width: 100
    height: 100
    contentWidth: 0
    contentHeight: 0
}
)";

}  // namespace

void QGCFlickableScrollIndicatorTest::_emptyFlickableHasNoIndicatorLength_test()
{
    QQmlEngine engine;
    engine.addImportPath(QStringLiteral("qrc:/qml"));
    QGCPalette palette;
    engine.rootContext()->setContextProperty(QStringLiteral("qgcPal"), &palette);
    QQmlComponent component(&engine);
    component.setData(kFlickableQml, QUrl());
    const std::unique_ptr<QObject> object(component.create());
    auto* const flickable = qobject_cast<QQuickItem*>(object.get());
    QVERIFY2(flickable, qPrintable(component.errorString()));

    // QGCFlickable creates its two indicators when it completes; they are the children with an orientation.
    int indicators = 0;
    for (const QQuickItem* const child : flickable->childItems()) {
        if (!child->property("orientation").isValid()) {
            continue;
        }
        indicators++;
        // The long side divides by the content size, so it is the one that went infinite.
        const bool vertical = child->property("orientation").toInt() == 0;
        QCOMPARE(vertical ? child->height() : child->width(), 0.0);
    }
    QCOMPARE(indicators, 2);
}

UT_REGISTER_TEST(QGCFlickableScrollIndicatorTest, TestLabel::Unit)
