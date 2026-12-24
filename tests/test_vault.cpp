#include "vault.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace ky;

// The linker takes this one for the core's calls too: counts folders, and can fail for them.
static int g_foldersSynced = 0;
static bool g_folderSyncFails = false;
extern "C" int fsync(int fd)
{
    struct stat s;
    if (::fstat(fd, &s) == 0 && S_ISDIR(s.st_mode)) {
        ++g_foldersSynced;
        if (g_folderSyncFails) {
            errno = EIO;
            return -1;
        }
    }
    return int(::syscall(SYS_fsync, fd));
}

class TestVault : public QObject {
    Q_OBJECT

    const ScryptParams fast{1024, 8, 1};

private slots:
    void passcodePolicy()
    {
        QVERIFY(!passcodeProblem(QStringLiteral("12345")).isEmpty());
        QVERIFY(!passcodeProblem(QStringLiteral("123456")).isEmpty());
        QVERIFY(!passcodeProblem(QStringLiteral("987654")).isEmpty());
        QVERIFY(!passcodeProblem(QStringLiteral("111111")).isEmpty());
        QVERIFY(!passcodeProblem(QStringLiteral("123123")).isEmpty());
        QVERIFY(passcodeProblem(QStringLiteral("402917")).isEmpty());
        QVERIFY(passcodeProblem(QStringLiteral("correct horse")).isEmpty());
        QVERIFY(passcodeProblem(QStringLiteral("aaaaaa")).isEmpty()); // runs apply to PINs only
    }

    void retryDelays()
    {
        QCOMPARE(retryDelaySeconds(0), 0);
        QCOMPARE(retryDelaySeconds(1), 0);
        QCOMPARE(retryDelaySeconds(2), 5);
        QCOMPARE(retryDelaySeconds(3), 30);
        QCOMPARE(retryDelaySeconds(4), 300);
        QCOMPARE(retryDelaySeconds(9), 300);
    }

    void roundTrip()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        auto v = Vault::create(path, QStringLiteral("402917"), fast);
        QVERIFY(v);
        v->data.insert(QStringLiteral("k"), QStringLiteral("seed-material"));
        QVERIFY(v->save());

        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(!f.readAll().contains("seed-material"));
        QCOMPARE(f.permissions() & 0x0077, QFileDevice::Permissions()); // no group/other bits

        QVERIFY(!Vault::open(path, QStringLiteral("402918")));
        auto again = Vault::open(path, QStringLiteral("402917"));
        QVERIFY(again);
        QCOMPARE(again->data.value(QStringLiteral("k")).toString(), QStringLiteral("seed-material"));
    }

    void refusesTamperedKdf()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(Vault::create(path, QStringLiteral("402917"), fast));
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        QJsonObject kdf = o.value(QStringLiteral("kdf")).toObject();
        for (auto bad : {std::make_pair("n", double(1u << 19)), std::make_pair("n", double((1u << 17) - 1)),
                         std::make_pair("r", 9.0), std::make_pair("p", 2.0)}) {
            QJsonObject k = kdf;
            k.insert(QLatin1String(bad.first), bad.second);
            o.insert(QStringLiteral("kdf"), k);
            QVERIFY(writeFileAtomic(path, QJsonDocument(o).toJson()));
            QVERIFY(!Vault::readable(path)); // refused before any passcode is counted
            QVERIFY(!Vault::open(path, QStringLiteral("402917")));
        }
        QJsonObject k = kdf; // scrypt needs N < 2^(16r)
        k.insert(QStringLiteral("n"), double(1u << 16));
        k.insert(QStringLiteral("r"), 1);
        o.insert(QStringLiteral("kdf"), k);
        QVERIFY(writeFileAtomic(path, QJsonDocument(o).toJson()));
        QVERIFY(!Vault::readable(path));
        o.insert(QStringLiteral("kdf"), kdf);
        QVERIFY(writeFileAtomic(path, QJsonDocument(o).toJson()));
        QVERIFY(Vault::open(path, QStringLiteral("402917"))); // the untouched header still opens
    }

    // A downgrade, a missing file or a damaged header is not a wrong passcode.
    void unreadableIsNotAWrongPasscode()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(!Vault::readable(path));
        QVERIFY(Vault::create(path, QStringLiteral("402917"), fast));
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        QVERIFY(Vault::readable(path));
        o.insert(QStringLiteral("v"), 2);
        QVERIFY(writeFileAtomic(path, QJsonDocument(o).toJson()));
        QVERIFY(!Vault::readable(path));
        QVERIFY(writeFileAtomic(path, "{\"v\":1"));
        QVERIFY(!Vault::readable(path));
    }

    // Deriving says nothing about the passcode; only unseal() checks it.
    void deriveThenUnseal()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(!Vault::derive(path, QStringLiteral("402917"))); // no file
        QVERIFY(Vault::create(path, QStringLiteral("402917"), fast, {{QStringLiteral("k"), 1}}));
        auto wrong = Vault::derive(path, QStringLiteral("402918"));
        QVERIFY(wrong);
        QVERIFY(!wrong->unseal());
        auto right = Vault::derive(path, QStringLiteral("402917"));
        QVERIFY(right);
        QVERIFY(right->data.isEmpty());
        QVERIFY(right->unseal());
        QCOMPARE(right->data.value(QStringLiteral("k")).toInt(), 1);
    }

    // The first and only write of a new vault already holds its initial data.
    void createWritesInitialData()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(Vault::create(path, QStringLiteral("402917"), fast, {{QStringLiteral("deviceIdentifier"), QStringLiteral("d")}}));
        auto v = Vault::open(path, QStringLiteral("402917"));
        QVERIFY(v);
        QCOMPARE(v->data.value(QStringLiteral("deviceIdentifier")).toString(), QStringLiteral("d"));
    }

    // The folder goes to the disk with every write and removal. If only that fails, the new file is there
    // all the same, so "not saved" would be wrong.
    void changesReachTheFolder()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f"));
        g_foldersSynced = 0;
        QVERIFY(writeFileAtomic(path, "1"));
        QCOMPARE(g_foldersSynced, 1);
        g_folderSyncFails = true;
        const bool saved = writeFileAtomic(path, "2");
        g_folderSyncFails = false;
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("2"));
        QVERIFY(saved);
        g_foldersSynced = 0;
        QVERIFY(removeFile(path));
        QVERIFY(g_foldersSynced > 0);
        QVERIFY(!QFile::exists(path));
        QVERIFY(removeFile(path)); // nothing there is fine
    }

    void removesWhatALinkPointsTo()
    {
        QTemporaryDir dir;
        const QString real = dir.filePath(QStringLiteral("real")), link = dir.filePath(QStringLiteral("link"));
        QVERIFY(writeFileAtomic(real, "secret") && QFile::link(real, link));
        QVERIFY(removeFile(link));
        QVERIFY(!QFile::exists(real));
        QVERIFY(QDir().mkpath(real) && !removeFile(real)); // a folder: still there, and it says so
    }

    void oneOwnerPerFolder()
    {
        QTemporaryDir dir;
        QVERIFY(ownFolder(dir.path()));
        QVERIFY(!ownFolder(dir.path()));
        QVERIFY(!ownFolder(dir.filePath(QStringLiteral("missing"))));
    }
};

QTEST_GUILESS_MAIN(TestVault)
#include "test_vault.moc"
