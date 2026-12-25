// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "carriedqmltests.h"

#include "qmltestutil.h"

#include <qt/quick/qmlengine.h>

#include <QByteArray>
#include <QColor>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLibraryInfo>
#include <QList>
#include <QPoint>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRect>
#include <QRgb>
#include <QSize>
#include <QSizeF>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QUrl>
#include <QtGlobal>

#include <chrono>
#include <memory>
#include <utility>

namespace {

//! The engine every probe here uses: the module import path, no output to
//! stderr, and the engine's warnings collected for the failure message.
void ConfigureEngine(QQmlEngine& engine, QStringList& warnings)
{
    engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
    engine.setOutputWarningsToStandardError(false);
    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&warnings](const QList<QQmlError>& list) {
        for (const QQmlError& error : list) warnings << error.toString();
    });
}

//! Creates an inline object that reads a singleton on a fresh engine; a
//! singleton that does not resolve appends a line to problems.
void ProbeSingleton(const QString& name, const QByteArray& source, QStringList& problems)
{
    QStringList warnings;
    QQmlEngine engine;
    ConfigureEngine(engine, warnings);
    QQmlComponent component(&engine);
    component.setData(source, QUrl(QStringLiteral("qrc:/qmltest/singleton-%1.qml").arg(name)));
    std::unique_ptr<QObject> object(component.create());
    if (!object || !object->property("resolved").toBool()) {
        problems << QStringLiteral("singleton not resolved: %1: %2 %3")
                        .arg(name, component.errorString().trimmed(), warnings.join(QLatin1Char(' ')));
    }
}

//! The messages the resource system printed, for iconResourcesDoNotCollide.
QStringList g_resource_messages;
QtMessageHandler g_previous_handler = nullptr;

void CollectMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    g_resource_messages << message;
    if (g_previous_handler) g_previous_handler(type, context, message);
}

//! The fill colour of the icon colorizableImageIsTinted draws.
const QColor ICON_FILL(0x4a, 0x90, 0xe2);

bool SameColor(QRgb pixel, const QColor& color)
{
    return qAbs(qRed(pixel) - color.red()) <= 2 && qAbs(qGreen(pixel) - color.green()) <= 2 &&
           qAbs(qBlue(pixel) - color.blue()) <= 2;
}

//! The window's contents, once pending changes have been drawn.
QImage Grab(QQuickWindow& window)
{
    qml_test::PumpFor(std::chrono::milliseconds(50));
    return window.grabWindow().convertToFormat(QImage::Format_RGB32);
}

//! What one box of a grabbed window shows on its black background.
struct BoxPixels
{
    //! Pixels in the given colour.
    int matching{0};
    //! The bounding box of the drawn pixels, relative to the box.
    QRect drawn;
};

BoxPixels ReadBox(const QImage& image, const QRect& box, const QColor& color)
{
    BoxPixels result;
    for (int y = 0; y < box.height(); ++y) {
        for (int x = 0; x < box.width(); ++x) {
            const QRgb pixel = image.pixel(box.topLeft() + QPoint(x, y));
            if (SameColor(pixel, color)) ++result.matching;
            if (qMax(qRed(pixel), qMax(qGreen(pixel), qBlue(pixel))) >= 30) result.drawn |= QRect(x, y, 1, 1);
        }
    }
    return result;
}

//! Empty when `tinted` shows the icon that `plain` shows, in the pure colour
//! `tint`: about as many pixels in the tint as the plain icon has in its fill
//! colour, no trace of another colour, and nothing drawn outside the plain
//! icon's bounds. Edge pixels are blended with the background, so they are in
//! neither count.
QString TintProblem(const QImage& image, const QRect& plain, const QRect& tinted, const QColor& tint)
{
    const BoxPixels reference = ReadBox(image, plain, ICON_FILL);
    const BoxPixels seen = ReadBox(image, tinted, tint);
    if (reference.matching < 100) return QStringLiteral("the plain icon has only %1 pixels").arg(reference.matching);
    if (seen.matching * 10 < reference.matching * 9) {
        return QStringLiteral("%1 pixels in the tint, %2 in the plain icon").arg(seen.matching).arg(reference.matching);
    }
    for (int y = tinted.top(); y <= tinted.bottom(); ++y) {
        for (int x = tinted.left(); x <= tinted.right(); ++x) {
            const QRgb pixel = image.pixel(x, y);
            if ((tint.red() == 0 && qRed(pixel) > 2) || (tint.green() == 0 && qGreen(pixel) > 2) ||
                (tint.blue() == 0 && qBlue(pixel) > 2)) {
                return QStringLiteral("another colour at %1,%2: %3").arg(x).arg(y).arg(QColor(pixel).name());
            }
        }
    }
    if (!reference.drawn.adjusted(-1, -1, 1, 1).contains(seen.drawn)) {
        return QStringLiteral("drawn from x %1 to %2, the plain icon from %3 to %4")
            .arg(seen.drawn.left()).arg(seen.drawn.right()).arg(reference.drawn.left()).arg(reference.drawn.right());
    }
    return QString();
}

//! Empty when `blended` has the colour `expected` wherever `plain` shows the
//! icon's fill colour.
QString BlendProblem(const QImage& image, const QRect& plain, const QRect& blended, const QColor& expected)
{
    int compared = 0;
    for (int y = 0; y < plain.height(); ++y) {
        for (int x = 0; x < plain.width(); ++x) {
            const QPoint at(x, y);
            if (!SameColor(image.pixel(plain.topLeft() + at), ICON_FILL)) continue;
            ++compared;
            const QRgb pixel = image.pixel(blended.topLeft() + at);
            if (!SameColor(pixel, expected)) {
                return QStringLiteral("%1 at %2,%3, expected %4")
                    .arg(QColor(pixel).name()).arg(x).arg(y).arg(expected.name());
            }
        }
    }
    return compared >= 100 ? QString() : QStringLiteral("the plain icon has only %1 pixels").arg(compared);
}

//! The tinted copy inside a ColorizableImage.
QQuickItem* TintedCopy(QQuickItem* colorizable)
{
    for (QQuickItem* child : colorizable->childItems()) {
        if (child->objectName() == QLatin1String("tintOverlay")) return child;
    }
    return nullptr;
}

} // namespace

void QmlCarriedQmlTests::carriedFilesLoad()
{
    QStringList problems;

    const QString prefix = QStringLiteral(":/qt/qml/");
    QStringList files;
    for (const QString& root : {QStringLiteral(":/qt/qml/Gridcoin/App"), QStringLiteral(":/qt/qml/MMPTheme"),
                                QStringLiteral(":/qt/qml/CurrentTime")}) {
        QDirIterator it(root, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) files << it.next().mid(prefix.size());
    }
    files.sort();
    QCOMPARE(files.size(), qsizetype(48));

    ProbeSingleton(QStringLiteral("MMPTheme"),
                   "import QtQuick\nimport MMPTheme 1.0\n"
                   "QtObject { property bool resolved: MMPTheme.baseFont !== undefined }",
                   problems);
    ProbeSingleton(QStringLiteral("CurrentTime"),
                   "import QtQuick\nimport CurrentTime 1.0\n"
                   "QtObject { property bool resolved: CurrentTime.currentTime !== undefined }",
                   problems);

    QStringList warnings;
    QQmlEngine engine;
    ConfigureEngine(engine, warnings);
    for (const QString& rel : std::as_const(files)) {
        if (rel.endsWith(QLatin1String("/MMPTheme.qml")) || rel.endsWith(QLatin1String("/CurrentTime.qml"))) {
            continue; // the singletons, probed above
        }
        QQmlComponent component(&engine, QUrl(QStringLiteral("qrc:/qt/qml/") + rel), QQmlComponent::PreferSynchronous);
        if (component.status() == QQmlComponent::Loading) {
            qml_test::PumpUntil([&component] { return component.status() != QQmlComponent::Loading; },
                                std::chrono::seconds(10));
        }
        const bool loaded = component.status() == QQmlComponent::Ready;
        if (!loaded) {
            problems << QStringLiteral("unexpected failure: %1: %2").arg(rel, component.errorString().trimmed());
        }
    }

    // A relative Qt.createComponent() URL resolves against the file that makes
    // the call; the carried files use it from handlers and menu items.
    {
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nQtObject { property int s: Qt.createComponent(\"Circle.qml\").status }",
                          QUrl(QStringLiteral("qrc:/qt/qml/Gridcoin/App/relativeprobe.qml")));
        std::unique_ptr<QObject> object(component.create());
        if (!object || object->property("s").toInt() != 1) {
            problems << QStringLiteral("relative createComponent does not resolve: %1").arg(component.errorString().trimmed());
        }
    }

    qInfo().noquote() << QStringLiteral("carried QML: Qt %1, %2 files")
                             .arg(QLibraryInfo::version().toString()).arg(files.size());
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlCarriedQmlTests::rootCompileMatchesCarriedFilesLoad()
{
    const QUrl root(QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml"));

    // The oracle is carriedFilesLoad's verdict for the root on this Qt.
    bool oracle_ready = false;
    QString oracle_errors;
    {
        QStringList warnings;
        QQmlEngine engine;
        ConfigureEngine(engine, warnings);
        QQmlComponent component(&engine, root, QQmlComponent::PreferSynchronous);
        if (component.status() == QQmlComponent::Loading) {
            qml_test::PumpUntil([&component] { return component.status() != QQmlComponent::Loading; },
                                std::chrono::seconds(10));
        }
        oracle_ready = component.status() == QQmlComponent::Ready;
        oracle_errors = component.errorString().trimmed();
    }

    const QStringList errors = CompileQmlRoot(root);
    QVERIFY2(errors.isEmpty() == oracle_ready,
             qPrintable(QStringLiteral("the start-up root compile and carriedFilesLoad disagree about "
                                       "WindowManager.qml: carriedFilesLoad %1, root compile %2: %3; "
                                       "carriedFilesLoad errors: %4")
                            .arg(oracle_ready ? QStringLiteral("ready") : QStringLiteral("not ready"),
                                 errors.isEmpty() ? QStringLiteral("ready") : QStringLiteral("not ready"),
                                 errors.join(QLatin1Char(' ')), oracle_errors)));
    if (!oracle_ready) QVERIFY(!errors.isEmpty());
}

void QmlCarriedQmlTests::themeUsesUiFamily()
{
    QStringList warnings;
    QQmlEngine engine;
    ConfigureEngine(engine, warnings);
    QQmlComponent component(&engine);
    component.setData("import QtQuick\nimport MMPTheme 1.0\nimport Gridcoin.Qml\n"
                      "QtObject { property string themeFamily: MMPTheme.baseFont.family;"
                      " property string uiFamily: Fonts.uiFamily }",
                      QUrl(QStringLiteral("qrc:/qmltest/themefamily.qml")));
    std::unique_ptr<QObject> object(component.create());
    QVERIFY2(object, qPrintable(component.errorString() + warnings.join(QLatin1Char(' '))));
    const QString theme_family = object->property("themeFamily").toString();
    const QString ui_family = object->property("uiFamily").toString();
    QVERIFY2(!ui_family.isEmpty(), "Fonts.uiFamily is empty");
    QCOMPARE(theme_family, ui_family);
}

void QmlCarriedQmlTests::iconResourcesDoNotCollide()
{
    g_resource_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);

    // The Widgets resources, as GuiMain registers them.
    Q_INIT_RESOURCE(bitcoin);

    QStringList problems;
    if (!QFileInfo(QStringLiteral(":/icons/menu")).isFile()) {
        problems << QStringLiteral(":/icons/menu is not a file");
    }
    if (QImage(QStringLiteral(":/icons/menu")).isNull()) {
        problems << QStringLiteral("the Widgets menu icon no longer loads");
    }
    int menu_icons = 0;
    QDirIterator it(QStringLiteral(":/icons/tabmenu"), QDir::Files);
    while (it.hasNext()) {
        const QString path = it.next();
        ++menu_icons;
        if (QImage(path).isNull()) problems << QStringLiteral("does not load: %1").arg(path);
    }
    if (menu_icons != 20) {
        problems << QStringLiteral("tab menu icons: %1, expected 20").arg(menu_icons);
    }

    qInstallMessageHandler(g_previous_handler);
    for (const QString& message : std::as_const(g_resource_messages)) {
        if (message.contains(QLatin1String("has both data and children"))) {
            problems << QStringLiteral("resource warning: %1").arg(message);
        }
    }
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlCarriedQmlTests::colorizableImageIsTinted()
{
    QStringList warnings;
    QQmlEngine engine;
    ConfigureEngine(engine, warnings);
    QQmlComponent component(&engine);
    // Tinted images beside plain Images of the same file and size. The items are
    // written out, because Qt 6.7 does not load an inline component from setData().
    const auto plain = [](const char* geometry) {
        return QStringLiteral("    Image { %1; fillMode: Image.PreserveAspectFit;"
                              " sourceSize: Qt.size(width, height); source: scene.icon }\n")
            .arg(QLatin1String(geometry));
    };
    const auto tinted = [](const char* geometry, const char* colorization = "1.0", const char* tint = "#ff0000") {
        return QStringLiteral("    ColorizableImage { %1; colorization: %2; tintColor: \"%3\"; source: scene.icon }\n")
            .arg(QLatin1String(geometry), QLatin1String(colorization), QLatin1String(tint));
    };
    const QString qml = QStringLiteral("import QtQuick\nimport Gridcoin.App\n"
                                       "Item {\n"
                                       "    id: scene\n"
                                       "    readonly property url icon: \"qrc:/icons/tabmenu/ic_menu_overview_blue.svg\"\n"
                                       "    property alias square: square\n"
                                       "    property alias resized: resized\n") +
                        plain("x: 0; y: 0; width: 32; height: 32") +
                        tinted("id: square; x: 100; y: 0; width: 32; height: 32") +
                        tinted("x: 200; y: 0; width: 32; height: 32", "0") +
                        plain("x: 0; y: 50; width: 60; height: 32") +
                        tinted("x: 100; y: 50; width: 60; height: 32") +
                        tinted("x: 200; y: 50; width: 60; height: 32", "0.5") +
                        tinted("x: 300; y: 50; width: 60; height: 32", "1.0", "#66ff0000") +
                        plain("x: 0; y: 100; width: 60; height: 36") +
                        tinted("id: resized; x: 100; y: 100; width: 20; height: 20") +
                        QStringLiteral("}\n");
    component.setData(qml.toUtf8(),
                      QUrl(QStringLiteral("qrc:/qmltest/colorizable.qml")));
    std::unique_ptr<QObject> object(component.create());
    QVERIFY2(object, qPrintable(component.errorString() + warnings.join(QLatin1Char(' '))));

    // The pixels are read, so the window has a known background. The tests run
    // under the software adaptation, which draws no shader effect.
    QQuickWindow window;
    window.setColor(Qt::black);
    auto* scene = qobject_cast<QQuickItem*>(object.get());
    QVERIFY(scene);
    scene->setParentItem(window.contentItem());
    window.resize(400, 150);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));

    auto* square = object->property("square").value<QQuickItem*>();
    auto* resized = object->property("resized").value<QQuickItem*>();
    QVERIFY(square && resized);
    resized->setSize(QSizeF(60, 36));

    const QRect plain_square(0, 0, 32, 32), tinted_square(100, 0, 32, 32), untinted(200, 0, 32, 32);
    const QRect plain_wide(0, 50, 60, 32), tinted_wide(100, 50, 60, 32);
    const QRect half(200, 50, 60, 32), translucent(300, 50, 60, 32);
    const QRect plain_resized(0, 100, 60, 36), tinted_resized(100, 100, 60, 36);

    QImage image = Grab(window);
    QCOMPARE(image.size(), QSize(400, 150));
    const QColor red(255, 0, 0), green(0, 255, 0);
    QCOMPARE(TintProblem(image, plain_square, tinted_square, red), QString());
    QCOMPARE(TintProblem(image, plain_wide, tinted_wide, red), QString());
    QCOMPARE(TintProblem(image, plain_resized, tinted_resized, red), QString());
    QVERIFY2(image.copy(untinted) == image.copy(plain_square), "an untinted image is not drawn as a plain Image");
    // The file's fill colour under a red of alpha 0.5, and of alpha 0.4.
    QCOMPARE(BlendProblem(image, plain_wide, half, QColor(164, 72, 113)), QString());
    QCOMPARE(BlendProblem(image, plain_wide, translucent, QColor(146, 87, 136)), QString());

    // The tint follows its properties while the image is shown.
    square->setProperty("tintColor", green);
    image = Grab(window);
    QCOMPARE(TintProblem(image, plain_square, tinted_square, green), QString());

    square->setProperty("colorization", 0.0);
    image = Grab(window);
    QVERIFY2(image.copy(tinted_square) == image.copy(plain_square), "colorization 0 left a tint");
    QQuickItem* tint = TintedCopy(square);
    QVERIFY(tint);
    QVERIFY2(!tint->isVisible(), "colorization 0 left the tinted copy visible");
    QVERIFY2(tint->property("source").toUrl().isEmpty(), "colorization 0 left the tinted copy its image");

    square->setProperty("colorization", 1.0);
    image = Grab(window);
    QCOMPARE(TintProblem(image, plain_square, tinted_square, green), QString());
}
