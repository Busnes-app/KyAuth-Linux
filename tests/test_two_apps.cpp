// KyAuth and Krotri Auth are two apps. Starts the built one, for real, in a home that already holds
// KyAuth's data, on a private session bus.
#include "brand.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDirIterator>
#include <QLockFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

namespace {
const QString kyauthId = QStringLiteral("app.busnes.kyauth");

// Every file under `dir` with its bytes.
QMap<QString, QByteArray> contents(const QString &dir)
{
    QMap<QString, QByteArray> found;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QFile f(it.next());
        if (f.open(QIODevice::ReadOnly))
            found.insert(QDir(dir).relativeFilePath(f.fileName()), f.readAll());
    }
    return found;
}
// A home of its own and no display.
QProcessEnvironment cleanHome(const QString &home)
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const char *name : {"XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "QML_DISABLE_DISK_CACHE", "QML_DISK_CACHE"})
        env.remove(QLatin1String(name));
    env.insert(QStringLiteral("HOME"), home);
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
    env.insert(QStringLiteral("QT_QUICK_BACKEND"), QStringLiteral("software"));
    return env;
}
} // namespace

class TestTwoApps : public QObject {
    Q_OBJECT

private slots:
    // KyAuth's are on people's phones, and Krotri Auth's are fixed from its first release. A change here
    // strands people's data, push and updates.
    void identity()
    {
        const QStringList mine{QStringLiteral(KY_APP_ID), QStringLiteral(KY_CLICK_NAME), QStringLiteral(KY_EXECUTABLE),
                               QStringLiteral(KY_DATA_DIR)};
        const QStringList kyauth{kyauthId, QStringLiteral("kyauth.busnes"), QStringLiteral("kyauth"), QStringLiteral("kyauth")};
#if KY_BRAND_KROTRI
        QCOMPARE(mine, (QStringList{QStringLiteral("com.krotri.auth"), QStringLiteral("auth.krotri"),
                                    QStringLiteral("krotri-auth"), QStringLiteral("com.krotri.auth")}));
        for (const QString &name : mine)
            QVERIFY2(!kyauth.contains(name), qPrintable(name));
#else
        QCOMPARE(mine, kyauth);
#endif
    }

    void besideAnOldKyAuth()
    {
        QTemporaryDir home;
        const QString data = home.filePath(QStringLiteral(".local/share/")), config = home.filePath(QStringLiteral(".config/"));
        const QString old = data + QStringLiteral("kyauth"), oldConfig = config + QStringLiteral("kyauth");
        QVERIFY(QDir().mkpath(old) && QDir().mkpath(oldConfig));
        for (const char *name : {"vault.json", "state.json"})
            QVERIFY(QFile::copy(QStringLiteral(KYAUTH_OLD_DATA "/") + QLatin1String(name), old + QLatin1Char('/') + QLatin1String(name)));
        QFile look(oldConfig + QStringLiteral("/theme.ini"));
        QVERIFY(look.open(QIODevice::WriteOnly) && look.write("[General]\npair=nord-pair\nmode=dark\n") > 0);
        look.close();
        const auto dataBefore = contents(old), configBefore = contents(oldConfig);
        QCOMPARE(dataBefore.size(), 2);

        QProcess app;
        app.setProcessEnvironment(cleanHome(home.path()));
        app.setProcessChannelMode(QProcess::ForwardedChannels);
        app.start(QStringLiteral(KYAUTH_APP), QStringList());
        QVERIFY(app.waitForStarted());
        auto *bus = QDBusConnection::sessionBus().interface();
        QTRY_VERIFY_WITH_TIMEOUT(bus->isServiceRegistered(QStringLiteral(KY_APP_ID)).value(), 15000);
        QCOMPARE(app.state(), QProcess::Running);

        const QString mine = data + QStringLiteral(KY_DATA_DIR);
        QVERIFY(!QLockFile(mine + QStringLiteral("/kyauth.lock")).tryLock(0)); // it runs from here
#if KY_BRAND_KROTRI
        // An installed KyAuth could start now, and finds everything as it left it.
        QVERIFY(!bus->isServiceRegistered(kyauthId).value());
        QCOMPARE(contents(old), dataBefore);
        QCOMPARE(contents(oldConfig), configBefore);
        QVERIFY(!QFile::exists(mine + QStringLiteral("/vault.json")));
        QVERIFY(!QFile::exists(home.filePath(QStringLiteral(".cache/kyauth"))));
        QVERIFY(QLockFile(old + QStringLiteral("/kyauth.lock")).tryLock(0));
#else
        QCOMPARE(QDir(data).entryList(QDir::Dirs | QDir::NoDotAndDotDot), QStringList{QStringLiteral("kyauth")});
        QCOMPARE(contents(old).value(QStringLiteral("vault.json")), dataBefore.value(QStringLiteral("vault.json")));
        QCOMPARE(contents(oldConfig), configBefore);
#endif
        app.terminate();
        if (!app.waitForFinished(5000))
            app.kill();
        app.waitForFinished();
    }

    // Qt would keep compiled screens in the user's cache and match them by file date. Every file in a
    // Flatpak has the same date, so an update could show the screens of the version before it.
    void keepsNoCompiledScreens()
    {
        QTemporaryDir home;
        QProcess app;
        QProcessEnvironment env = cleanHome(home.path());
        env.remove(QStringLiteral("DBUS_SESSION_BUS_ADDRESS")); // KDE's runtime warns about a bus without portals
        app.setProcessEnvironment(env);
        app.setProcessChannelMode(QProcess::ForwardedChannels);
        app.start(QStringLiteral(KYAUTH_APP), {QStringLiteral("--smoke-test")}); // loads the screens, then quits
        QVERIFY(app.waitForFinished(60000));
        QCOMPARE(app.exitCode(), 0);
        for (const QString &file : contents(home.path()).keys())
            QVERIFY2(!file.endsWith(QLatin1String(".qmlc")) && !file.endsWith(QLatin1String(".jsc")), qPrintable(file));
    }
};

QTEST_GUILESS_MAIN(TestTwoApps)
#include "test_two_apps.moc"
