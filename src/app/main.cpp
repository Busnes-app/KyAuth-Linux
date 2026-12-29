#include "controller.h"
#include "theme.h"

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QSslConfiguration>
#include <QTemporaryDir>
#include <QTimer>
#include <cstdio>
#include <sys/stat.h>
#ifdef KYAUTH_QR
#include <QZXing.h>
#endif

namespace {

#ifdef KYAUTH_UBUNTU_TOUCH
#define KY_FOLDER KY_CLICK_NAME // the click confinement path
#else
#define KY_FOLDER KY_DATA_DIR
#endif

// What this program was built to be. scripts/check-channel.py reads it out of the finished package.
[[gnu::used]] const char kIdentity[] =
    "KY-APP-IDENTITY{\"id\":\"" KY_APP_ID "\",\"click\":\"" KY_CLICK_NAME "\",\"program\":\"" KY_EXECUTABLE
    "\",\"folder\":\"" KY_FOLDER "\",\"name\":\"" KY_BRAND_NAME "\"}";

int g_warnings = 0;

void countWarnings(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    if (type != QtDebugMsg && type != QtInfoMsg)
        ++g_warnings;
    std::fprintf(stderr, "%s\n", qPrintable(msg));
}

// Walks the visual tree: Qt 6 Repeater items are not QObject children, so findChild misses them.
const QQuickItem *findItem(const QQuickItem *item, const char *name)
{
    if (item->objectName() == QLatin1String(name))
        return item;
    for (const QQuickItem *child : item->childItems())
        if (const QQuickItem *found = findItem(child, name))
            return found;
    return nullptr;
}

void check(bool ok, const char *failure)
{
    if (!ok) {
        std::fprintf(stderr, "%s\n", failure);
        ++g_warnings;
    }
}

// Drives the real QML through setup, adding an account, each page, every theme half and locking.
// Fails on any warning.
void runSmokeTest(Controller &c, Theme &theme, QGuiApplication &app, QObject *root)
{
    QObject::connect(&c, &Controller::stateChanged, &app, [&c, &theme, &app, root] {
        if (c.state() != QLatin1String("unlocked"))
            return;
        check(c.addAccount(QStringLiteral("otpauth://totp/Smoke:test?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")), "Adding an account failed.");
        const auto *window = qobject_cast<QQuickWindow *>(root);
        auto item = [window](const char *name) { return window ? findItem(window->contentItem(), name) : nullptr; };
        int delay = 0;
        for (const char *page : {"settings", "appearance", "about", "connect", "vault"})
            QTimer::singleShot(delay += 400, root, [root, page] { root->setProperty("page", QLatin1String(page)); });
        QTimer::singleShot(1500, &app, [item] {
            const QQuickItem *license = item("licenseText");
            check(license && license->property("text").toString().startsWith(QLatin1String("MIT License")),
                  "The license text did not load.");
        });
        // Every pair in both halves, on the appearance page.
        QTimer::singleShot(1000, &app, [&theme] {
            for (const QVariant &pair : theme.pairs())
                for (const char *mode : {"dark", "light"}) {
                    theme.setPair(pair.toMap().value(QStringLiteral("id")).toString());
                    theme.setMode(QLatin1String(mode));
                }
            theme.setPair(QStringLiteral(KY_DEFAULT_PAIR));
            theme.setMode(QStringLiteral("system"));
        });
        QTimer::singleShot(2400, &app, [&c, &app, item] {
            check(c.accounts().size() == 1, "The account is missing.");
            // The code sits under the title; at 0 the card's layout was lost.
            const QQuickItem *code = item("accountCode");
            check(code && code->y() > 0, "Account card is not laid out.");
            const QQuickItem *left = item("nav_vault"), *mid = item("nav_lock"), *right = item("nav_settings");
            check(left && mid && right && left->width() > 0 && qAbs(left->width() - mid->width()) <= 1.5
                      && qAbs(right->width() - mid->width()) <= 1.5,
                  "The navigation tabs are not equal widths.");
            c.lock();
            QTimer::singleShot(300, &app, [&c, &app] {
                if (c.state() != QLatin1String("locked"))
                    ++g_warnings;
                app.exit(g_warnings == 0 ? 0 : 1);
            });
        });
    });
    QTimer::singleShot(300, &c, [&c] { c.createPasscode(QStringLiteral("402917"), QStringLiteral("402917")); });
    QTimer::singleShot(30000, &app, [&app] { app.exit(2); });
}

} // namespace

int main(int argc, char *argv[])
{
    umask(077);
    // Before any QML engine: keep no compiled screens in the user's cache. Qt matches them by file date,
    // which is the same for every version in a Flatpak, so an update could show the old screens.
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    qputenv("QML_DISK_CACHE", "aot"); // the code compiled into Qt's own libraries stays in use
#else
    qputenv("QML_DISABLE_DISK_CACHE", "1");
#endif
#ifdef KYAUTH_UBUNTU_TOUCH
    // Lomiri sizes UIs in grid units of 8 px at 1x; a plain Qt Quick app must scale itself.
    const int gridUnit = qEnvironmentVariableIntValue("GRID_UNIT_PX");
    if (gridUnit > 0 && qEnvironmentVariableIsEmpty("QT_SCALE_FACTOR"))
        qputenv("QT_SCALE_FACTOR", QByteArray::number(gridUnit / 8.0));
#endif
    const QString appDir = QStringLiteral(KY_FOLDER);
    QGuiApplication app(argc, argv);
    // On UT, Qt's own cache paths must fall inside the click's confined directories.
    QGuiApplication::setApplicationName(appDir);
    QGuiApplication::setApplicationDisplayName(QStringLiteral(KY_BRAND_NAME));
    QGuiApplication::setApplicationVersion(QStringLiteral(KYAUTH_VERSION));
    QGuiApplication::setDesktopFileName(QStringLiteral(KY_APP_ID));
    if (qEnvironmentVariableIsEmpty("QT_QUICK_CONTROLS_STYLE"))
        QQuickStyle::setStyle(QLatin1String(QT_VERSION >= QT_VERSION_CHECK(6, 0, 0) ? "Basic" : "Default"));

    const bool smoke = app.arguments().contains(QStringLiteral("--smoke-test"));
    QTemporaryDir smokeDir;
    if (smoke)
        qInstallMessageHandler(countWarnings);
    const QString dataDir = smoke ? smokeDir.path()
                                  : QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                                        + QLatin1Char('/') + appDir;
    ky::makeFolder(dataDir);
    const auto owner = ky::Owner::of(dataDir);
    const bool held = owner->state() == ky::Owner::Held; // if not, the window says why and does nothing else
    if (!held)
        std::fprintf(stderr, owner->state() == ky::Owner::Running ? KY_BRAND_NAME " is already running.\n"
                                                                 : KY_BRAND_NAME " could not lock its data folder.\n");
    // Materialize the application's platform trust source before requests filter
    // weak anchors and disable Qt's otherwise lazy root loading. Private CAs must
    // be installed in the platform store. Controller never adds fallback anchors.
    QSslConfiguration tls = QSslConfiguration::defaultConfiguration();
    tls.setCaCertificates(QSslConfiguration::systemCaCertificates());
    QSslConfiguration::setDefaultConfiguration(tls);
    // Smoke runs use a cheap KDF; the real one costs 128 MiB.
    Controller controller(dataDir, smoke ? ky::ScryptParams{1024, 8, 1} : ky::ScryptParams{}, owner);

    QObject::connect(&controller, &Controller::stateChanged, &controller, [owner] {
        if (owner->state() == ky::Owner::Lost)
            std::fprintf(stderr, KY_BRAND_NAME " stopped: its lock file or data folder was replaced.\n");
    });

#ifdef KYAUTH_QR
    QZXing::registerQMLTypes();
#endif
    // The look is not secret and survives an erase, so it lives apart from the data directory.
    Theme theme(smoke ? smokeDir.filePath(QStringLiteral("theme.ini"))
                      : QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
                            + QStringLiteral("/theme.ini"));
    QObject::connect(&theme, &Theme::notSaved, &controller, &Controller::lookNotSaved);
    if (!smoke)
        theme.watchSystem();

    ky::theme::loadBundledFonts();
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("controller"), &controller);
    engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
    engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
    if (engine.rootObjects().isEmpty())
        return 1;

    if (smoke)
        runSmokeTest(controller, theme, app, engine.rootObjects().constFirst());
    else if (held)
        controller.startPush();
    const int code = app.exec();
    return owner->state() == ky::Owner::Held ? code : 1;
}
