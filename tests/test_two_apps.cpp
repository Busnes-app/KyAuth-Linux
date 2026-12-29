// KyAuth and Krotri Auth are two apps. Starts the built one, for real, in a home that already holds
// KyAuth's data, on a private session bus.
#include "brand.h"
#include "vault.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDirIterator>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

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
// The built app in `home`, ended with this object.
class App : public QProcess {
public:
    QByteArray said;
    explicit App(const QString &home, const QString &program = QStringLiteral(KYAUTH_APP))
    {
        setProcessEnvironment(cleanHome(home));
        setProcessChannelMode(QProcess::MergedChannels);
        connect(this, &QProcess::readyRead, this, [this] { said += readAll(); });
        start(program, QStringList());
    }
    ~App() override
    {
        terminate();
        if (!waitForFinished(5000))
            kill();
        waitForFinished();
        if (!said.isEmpty())
            qInfo("%s", said.trimmed().constData());
    }
};

bool onTheBus()
{
    return QDBusConnection::sessionBus().interface()->isServiceRegistered(QStringLiteral(KY_APP_ID)).value();
}

const QString myFolder = QStringLiteral(".local/share/" KY_DATA_DIR);

bool putOldVault(const QString &folder)
{
    if (!QDir().mkpath(folder))
        return false;
    for (const char *name : {"/vault.json", "/state.json"})
        if (!QFile::copy(QStringLiteral(KYAUTH_OLD_DATA) + QLatin1String(name), folder + QLatin1String(name)))
            return false;
    return true;
}
} // namespace

// The session's push distributor and its notifications, as the app finds them.
class Phone : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.unifiedpush.Distributor2")
public:
    QVariantMap registration;
public slots:
    QVariantMap Register(const QVariantMap &args)
    {
        registration = args;
        return {{QStringLiteral("success"), QStringLiteral("REGISTRATION_SUCCEEDED")}};
    }
};
class Notifications : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Notifications")
public:
    QList<QVariantList> shown;
public slots:
    uint Notify(const QString &app, uint replaces, const QString &icon, const QString &summary, const QString &body,
                const QStringList &actions, const QVariantMap &hints, int timeout)
    {
        shown.append(QVariantList{app, replaces, icon, summary, body, actions, hints, timeout});
        return 1;
    }
};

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
        // The program says the same about itself and never names the other app. That is what
        // scripts/check-channel.py reads out of a finished package.
        QFile f(QStringLiteral(KYAUTH_APP));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray program = f.readAll();
        const QByteArray mark = QByteArray("KY-APP-") + "IDENTITY{";
        QVERIFY(program.contains(mark));
        for (int at = int(program.indexOf(mark)); at >= 0; at = int(program.indexOf(mark, at + 1))) { // debug info repeats it
            const int from = at + int(mark.size()) - 1;
            QCOMPARE(QJsonDocument::fromJson(program.mid(from, int(program.indexOf('}', from)) + 1 - from)).object(),
                     (QJsonObject{{QStringLiteral("id"), mine.at(0)}, {QStringLiteral("click"), mine.at(1)},
                                  {QStringLiteral("program"), mine.at(2)}, {QStringLiteral("folder"), mine.at(3)},
                                  {QStringLiteral("name"), QStringLiteral(KY_BRAND_NAME)}}));
        }
#if KY_BRAND_KROTRI
        const QStringList other{kyauth.at(0), kyauth.at(1)};
#else
        const QStringList other{QStringLiteral("com.krotri.auth"), QStringLiteral("auth.krotri")};
#endif
        for (const QString &name : other) {
            QVERIFY2(!program.contains(name.toUtf8()), qPrintable(name));
            QVERIFY2(!program.contains(QByteArray(reinterpret_cast<const char *>(name.utf16()), int(name.size()) * 2)), qPrintable(name));
        }
    }

    void besideAnOldKyAuth()
    {
        QTemporaryDir home;
        const QString data = home.filePath(QStringLiteral(".local/share/")), config = home.filePath(QStringLiteral(".config/"));
        const QString old = data + QStringLiteral("kyauth"), oldConfig = config + QStringLiteral("kyauth");
        QVERIFY(putOldVault(old) && QDir().mkpath(oldConfig));
        QFile look(oldConfig + QStringLiteral("/theme.ini"));
        QVERIFY(look.open(QIODevice::WriteOnly) && look.write("[General]\npair=nord-pair\nmode=dark\n") > 0);
        look.close();
        const auto dataBefore = contents(old), configBefore = contents(oldConfig);
        QCOMPARE(dataBefore.size(), 2);

        App app(home.path());
        QVERIFY(app.waitForStarted());
        QTRY_VERIFY_WITH_TIMEOUT(onTheBus(), 15000);
        QCOMPARE(app.state(), QProcess::Running);

        const QString mine = data + QStringLiteral(KY_DATA_DIR);
        QCOMPARE(ky::Owner::of(mine)->state(), ky::Owner::Running); // it runs from here
#if KY_BRAND_KROTRI
        // An installed KyAuth could start now, and finds everything as it left it.
        QVERIFY(!QDBusConnection::sessionBus().interface()->isServiceRegistered(kyauthId).value());
        QCOMPARE(contents(old), dataBefore);
        QCOMPARE(contents(oldConfig), configBefore);
        QVERIFY(!QFile::exists(mine + QStringLiteral("/vault.json")));
        QVERIFY(!QFile::exists(home.filePath(QStringLiteral(".cache/kyauth"))));
        QCOMPARE(ky::Owner::of(old)->state(), ky::Owner::Held);
#else
        QCOMPARE(QDir(data).entryList(QDir::Dirs | QDir::NoDotAndDotDot), QStringList{QStringLiteral("kyauth")});
        QCOMPARE(contents(old).value(QStringLiteral("vault.json")), dataBefore.value(QStringLiteral("vault.json")));
        QCOMPARE(contents(oldConfig), configBefore);
#endif
    }

    // This app's own folder is a link to where KyAuth keeps its vault, or for KyAuth to another folder with one. The
    // window says so, and nothing there is read, made or changed.
    void aLinkedFolderIsLeftAlone()
    {
#if KY_BRAND_KROTRI
        const QString name = QStringLiteral("kyauth");
#else
        const QString name = QStringLiteral("elsewhere");
#endif
        QTemporaryDir home;
        const QString data = home.filePath(QStringLiteral(".local/share/")), theirs = data + name;
        QVERIFY(putOldVault(theirs));
        QVERIFY(QFile::link(name, home.filePath(myFolder))); // relative, as `ln -s` makes them
        const auto before = contents(theirs);
        QCOMPARE(before.size(), 2);
        const QDateTime changed = QFileInfo(theirs).lastModified();
        QTRY_VERIFY(!onTheBus());
        App app(home.path());
        QTRY_VERIFY_WITH_TIMEOUT(app.said.contains("could not lock its data folder"), 15000);
        QVERIFY(!app.waitForFinished(2000)); // its window says why
        QVERIFY(!onTheBus());
        QCOMPARE(contents(theirs), before);
        QCOMPARE(QFileInfo(theirs).lastModified(), changed);
        QCOMPARE(ky::Owner::of(theirs)->state(), ky::Owner::Held);
    }

    // A second copy of the same app only says that the first is open, and reads nothing, however long the first
    // has been open.
    void secondCopyReadsNothing()
    {
        QTemporaryDir home;
        const QString folder = home.filePath(myFolder);
        QVERIFY(putOldVault(folder));
        QTRY_VERIFY(!onTheBus());
        App first(home.path());
        QTRY_VERIFY_WITH_TIMEOUT(onTheBus(), 15000);
        // Pipes nobody writes to: whoever opens one to read it hangs.
        for (const char *name : {"/vault.json", "/state.json"}) {
            const QByteArray path = QFile::encodeName(folder + QLatin1String(name));
            QVERIFY(::unlink(path.constData()) == 0 && ::mkfifo(path.constData(), 0600) == 0);
        }
        const struct timespec old[2] = {{1, 0}, {1, 0}};
        QVERIFY(::utimensat(AT_FDCWD, QFile::encodeName(folder + QStringLiteral("/kyauth.lock")).constData(), old, 0) == 0);
        App second(home.path());
        QTRY_VERIFY_WITH_TIMEOUT(second.said.contains("is already running"), 15000);
        for (int i = 0; i < 20; ++i, QTest::qWait(100))
            for (const char *name : {"/vault.json", "/state.json"}) {
                // Fails while nobody has the pipe open or waits in opening it.
                const int fd = ::open(QFile::encodeName(folder + QLatin1String(name)).constData(), O_WRONLY | O_NONBLOCK);
                QVERIFY2(fd < 0 && errno == ENXIO, name);
            }
        QCOMPARE(second.state(), QProcess::Running); // its window says why
        QCOMPARE(first.state(), QProcess::Running);
        QVERIFY(onTheBus());
    }

    // KyAuth as people have it installed, and this one, in one folder. CMake's KYAUTH_RELEASED_APPS names a
    // folder with programs built from release tags, <tag>/kyauth; see AGENTS.md.
    void besideAReleasedCopy_data()
    {
        QTest::addColumn<QString>("released");
        for (const char *tag : {"v0.4.2", "v0.5.0"})
            QTest::newRow(tag) << QStringLiteral(KYAUTH_RELEASED_APPS "/%1/kyauth").arg(QLatin1String(tag));
    }
    void besideAReleasedCopy()
    {
        if (QByteArray(KYAUTH_RELEASED_APPS).isEmpty() || KY_BRAND_KROTRI)
            QSKIP("needs the released KyAuth programs and a KyAuth build");
        QFETCH(QString, released);
        QVERIFY2(QFile::exists(released), qPrintable(released));
        const auto running = [](const char *said) { return QByteArray(said).contains("already running"); };
        const auto home = [this](QTemporaryDir &dir) { return putOldVault(dir.filePath(myFolder)); };
        const auto lock = [](QTemporaryDir &dir) { return dir.filePath(myFolder + QStringLiteral("/kyauth.lock")); };
        const auto age = [&](QTemporaryDir &dir) { // over 30 seconds: stale, for a released copy
            const struct timespec old[2] = {{1, 0}, {1, 0}};
            return ::utimensat(AT_FDCWD, QFile::encodeName(lock(dir)).constData(), old, 0) == 0;
        };
        const auto refused = [&](App &second) { return QTest::qWaitFor([&] { return running(second.said.constData()); }, 15000); };
        // It has the lock file that is there now open, which the other one refuses to do for long.
        const auto opens = [&](App &app, QTemporaryDir &dir) {
            return QTest::qWaitFor([&] {
                struct stat there, open;
                if (::stat(QFile::encodeName(lock(dir)).constData(), &there) != 0)
                    return false;
                const QDir fds(QStringLiteral("/proc/%1/fd").arg(app.processId()));
                for (const QString &fd : fds.entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot))
                    if (::stat(QFile::encodeName(fds.filePath(fd)).constData(), &open) == 0 && open.st_ino == there.st_ino && open.st_dev == there.st_dev)
                        return true;
                return false;
            }, 15000) && !app.waitForFinished(1500) && !running(app.said.constData());
        };
        for (const bool aged : {false, true}) {
            QTemporaryDir dir;
            QVERIFY(home(dir));
            { // The released one is open: this one keeps out, and starts once the other has quit.
                App old(dir.path(), released);
                QVERIFY(opens(old, dir));
                QVERIFY(!aged || age(dir));
                App now(dir.path());
                QVERIFY(refused(now));
                QCOMPARE(old.state(), QProcess::Running);
                QVERIFY(QFile::exists(lock(dir)));
            }
            { // This one is open: the released one ends, and takes or deletes nothing.
                App now(dir.path());
                QVERIFY(opens(now, dir));
                QVERIFY(!aged || age(dir));
                App old(dir.path(), released);
                QVERIFY(old.waitForFinished(15000));
                QCOMPARE(old.exitCode(), 1);
                QVERIFY(running(old.said.constData()));
                QVERIFY(QFile::exists(lock(dir)));
                now.kill(); // and leaves its lock file behind
                QVERIFY(now.waitForFinished());
                QVERIFY(QFile::exists(lock(dir)));
                App after(dir.path(), released);
                QVERIFY(opens(after, dir)); // at once
                after.kill();
                QVERIFY(after.waitForFinished());
                App again(dir.path());
                QVERIFY(opens(again, dir));
            }
        }
        { // The released one quits while this one runs, and deletes the lock file that is this one's by then.
            QTemporaryDir dir;
            QVERIFY(home(dir));
            auto old = std::make_unique<App>(dir.path(), released);
            QVERIFY(opens(*old, dir));
            QVERIFY(QFile::remove(lock(dir))); // stands for the moment between its unlocking and its deleting
            App now(dir.path());
            QVERIFY(opens(now, dir));
            QFile::remove(lock(dir)); // what the end of `old` does; it is killed so that it happens once
            old->kill();
            QVERIFY(old->waitForFinished());
            // Another released one could have worked here since, so this one stops, and a new start goes on.
            QVERIFY(QTest::qWaitFor([&] { return now.said.contains("stopped: its lock file or data folder was replaced"); }, 15000));
            App third(dir.path(), released);
            QVERIFY(opens(third, dir));
            const auto before = contents(dir.filePath(myFolder));
            QVERIFY(!now.waitForFinished(2500)); // its window says why
            QCOMPARE(contents(dir.filePath(myFolder)), before);
            now.terminate();
            QVERIFY(now.waitForFinished());
            QVERIFY(QFile::exists(lock(dir)));
            third.terminate();
            QVERIFY(third.waitForFinished());
            App again(dir.path());
            QVERIFY(opens(again, dir));
        }
    }

    // A copy that crashed left its lock file, and its process ID now belongs to a running copy elsewhere,
    // which is what every start in a sandbox looks like. The app starts at once.
    void startsAfterACrash()
    {
        QTemporaryDir home, elsewhere;
        QTRY_VERIFY(!onTheBus());
        App running(elsewhere.path());
        QTRY_VERIFY_WITH_TIMEOUT(onTheBus(), 15000);
        QVERIFY(QDir().mkpath(home.filePath(myFolder)));
        QFile lock(home.filePath(myFolder + QStringLiteral("/kyauth.lock")));
        QVERIFY(lock.open(QIODevice::WriteOnly));
        lock.write(QByteArray::number(running.processId()) + "\n" KY_EXECUTABLE "\n" + QSysInfo::machineHostName().toLocal8Bit() + '\n');
        lock.close();
        App again(home.path());
        QVERIFY2(!again.waitForFinished(3000) && !again.said.contains("already running"), "it took itself for running");
        QCOMPARE(again.state(), QProcess::Running);
    }

    // A push that arrives while the app is locked. The notification can show on the phone's lock screen, so
    // it says that there is a request and nothing about it.
    void lockedNotificationSaysNothingPrivate()
    {
        const QString distributor = QStringLiteral("org.unifiedpush.Distributor.Test");
        auto bus = QDBusConnection::sessionBus();
        Phone phone;
        Notifications notifications;
        QVERIFY(bus.registerObject(QStringLiteral("/org/unifiedpush/Distributor"), &phone, QDBusConnection::ExportAllSlots));
        QVERIFY(bus.registerObject(QStringLiteral("/org/freedesktop/Notifications"), &notifications, QDBusConnection::ExportAllSlots));
        QVERIFY(bus.registerService(distributor) && bus.registerService(QStringLiteral("org.freedesktop.Notifications")));
        QTemporaryDir home;
        QVERIFY(putOldVault(home.filePath(myFolder)));
        QTRY_VERIFY(!onTheBus());
        {
            App app(home.path());
            QTRY_VERIFY_WITH_TIMEOUT(!phone.registration.isEmpty(), 15000);
            auto push = QDBusMessage::createMethodCall(QStringLiteral(KY_APP_ID), QStringLiteral("/org/unifiedpush/Connector"),
                                                       QStringLiteral("org.unifiedpush.Connector2"), QStringLiteral("Message"));
            push.setArguments({QVariantMap{{QStringLiteral("token"), phone.registration.value(QStringLiteral("token"))},
                                           {QStringLiteral("message"), QByteArray("alice at id.example.com")}}});
            QVERIFY(bus.send(push));
            QTRY_COMPARE_WITH_TIMEOUT(notifications.shown.size(), 1, 5000);
        }
        const QVariantList shown = notifications.shown.first();
        const QString name = QStringLiteral(KY_BRAND_NAME);
        QCOMPARE(shown.mid(0, 6), (QVariantList{name, 0u, QStringLiteral(KY_APP_ID), QStringLiteral("Sign-in request"),
                                                QStringLiteral("Open %1 to approve or deny.").arg(name), QStringList()}));
        QCOMPARE(shown.at(6).toMap().keys(), (QStringList{QStringLiteral("desktop-entry"), QStringLiteral("urgency")}));
        bus.unregisterService(distributor);
        bus.unregisterService(QStringLiteral("org.freedesktop.Notifications"));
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
