#include "disk_steps.h"

#include "disk.h"
#include "keepjson.h"
#include "vault.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QTemporaryDir>
#include <QtTest>
#include <sys/stat.h>
#include <unistd.h>

using namespace ky;

Q_DECLARE_METATYPE(ky::Result::What)

namespace {
QByteArray bytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("none");
}
bool put(const QString &path, const QByteArray &text)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(text) == text.size();
}
// JSON with ' for ". moc cannot read raw string literals.
QByteArray json(const char *text) { return QByteArray(text).replace('\'', '"'); }
const QByteArray vaultText = json("{'v':2,'kdf':{},'data':''}"); // a newer version's, but a vault
} // namespace

class TestDisk : public QObject {
    Q_OBJECT

private slots:
    void init() { steps::healthy(); }
    void cleanup() { steps::healthy(); }

    // Every step of a write, spoiled in every way: the answer is what a reader finds, and the file is whole.
    void aWriteAtEveryStep_data()
    {
        QTest::addColumn<bool>("fresh");
        QTest::newRow("change") << false;
        QTest::newRow("new") << true;
    }
    void aWriteAtEveryStep()
    {
        QFETCH(bool, fresh);
        for (const steps::How how : {steps::Before, steps::After, steps::Ends}) {
            int at = 0;
            for (bool more = true; more; ++at) {
                QTemporaryDir dir;
                const QString path = dir.filePath(QStringLiteral("f"));
                const QByteArray old = fresh ? "none" : "old";
                QVERIFY(fresh || put(path, old));
                Write w;
                w.fresh = fresh;
                steps::spoil(at, how);
                const Result r = writeFile(path, "new", w);
                more = steps::reached();
                const QByteArray name = steps::seen.value(at);
                steps::healthy();
                const QByteArray where = QByteArray::number(at) + ' ' + name + ' ' + QByteArray::number(how);
                QVERIFY2(bytes(path) == (r ? "new" : old), where.constData());
                const bool folder = more && (name == "open the folder" || (name == "sync" && at > 4) || (how == steps::Ends && at > 4));
                QVERIFY2(r.what != Result::Unsure ? !folder : folder, where.constData());
                QVERIFY2(r.what == Result::Yes || r.error == EIO, where.constData());
                QVERIFY(writeFile(path, "next")); // whatever was left behind is no obstacle
                QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{QStringLiteral("f")});
            }
            QVERIFY(at > 6);
        }
    }

    void aFullDiskIsNamed()
    {
        QTemporaryDir dir;
        steps::spoil(2, steps::Before);
        steps::error = ENOSPC;
        QCOMPARE(writeFile(dir.filePath(QStringLiteral("f")), "x").error, ENOSPC);
        QVERIFY(QDir(dir.path()).isEmpty());
    }

    // Some file systems cannot sync a folder. Nobody may be kept out for that.
    void aFolderThatCannotBeSynced()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f"));
        int folder = -1;
        QVERIFY(writeFile(path, "1"));
        folder = steps::seen.lastIndexOf("sync");
        steps::spoil(folder, steps::Before);
        steps::error = EINVAL;
        QCOMPARE(writeFile(path, "2").what, Result::Yes);
        QCOMPARE(steps::seen.last(), QByteArray("sync everything"));
    }

    // A new file never takes the place of one that is there, also where the kernel's way to say so is missing.
    void aNewFileReplacesNothing_data()
    {
        QTest::addColumn<bool>("old");
        QTest::newRow("renameat2") << false;
        QTest::newRow("link") << true;
    }
    void aNewFileReplacesNothing()
    {
        QFETCH(bool, old);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f"));
        Write w;
        w.fresh = true;
        const auto write = [&](const char *text) {
            steps::healthy();
            if (old) {
                steps::only = "rename new";
                steps::error = EINVAL;
            }
            const Result r = writeFile(path, text, w);
            const bool linked = steps::seen.contains("link");
            steps::healthy();
            return linked == old ? r.what : Result::NotOurs;
        };
        QCOMPARE(write("1"), Result::Yes);
        QCOMPARE(write("2"), Result::Taken);
        QCOMPARE(bytes(path), QByteArray("1"));
        QVERIFY(QFile::remove(path) && QFile::link(QStringLiteral("/nowhere/f"), path)); // its storage is away
        QCOMPARE(write("3"), Result::Taken);
        QVERIFY(QFileInfo(path).isSymLink());
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files | QDir::System).size(), 1);
    }

    void aChangedFileIsNotReplaced()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f")), real = dir.filePath(QStringLiteral("real"));
        const QByteArray read = "1";
        Write w;
        w.expected = &read;
        QVERIFY(put(path, "somebody else's"));
        QCOMPARE(writeFile(path, "2", w).what, Result::Changed);
        QCOMPARE(bytes(path), QByteArray("somebody else's"));
        QVERIFY(QFile::remove(path));
        QCOMPARE(writeFile(path, "2", w).what, Result::Changed);
        QVERIFY(!QFile::exists(path));
        // A linked file stays linked.
        QVERIFY(put(real, read) && QFile::link(real, path));
        QCOMPARE(writeFile(path, "2", w).what, Result::Yes);
        QCOMPARE(bytes(real), QByteArray("2"));
        QVERIFY(QFileInfo(path).isSymLink());
        // Without the look at what it holds, a link gives way and its target stays.
        QCOMPARE(writeFile(path, "3").what, Result::Yes);
        QVERIFY(!QFileInfo(path).isSymLink());
        QCOMPARE(bytes(real), QByteArray("2"));
    }

    void removingAtEveryStep()
    {
        for (const steps::How how : {steps::Before, steps::After, steps::Ends})
            for (int at = 0; at < 3; ++at) {
                QTemporaryDir dir;
                const QString path = dir.filePath(QStringLiteral("f"));
                QVERIFY(put(path, "x"));
                steps::spoil(at, how);
                const Removal r = removeEntry(path);
                steps::healthy();
                QCOMPARE(r.what, at == 0 && how != steps::After ? Result::No : at == 0 ? Result::Yes : Result::Unsure);
                QCOMPARE(QFile::exists(path), r.what == Result::No);
            }
        QTemporaryDir dir;
        QCOMPARE(removeEntry(dir.filePath(QStringLiteral("f"))).what, Result::Yes); // nothing there is fine
        QCOMPARE(removeEntry(dir.path()).what, Result::No);                         // a folder is still there
    }

    // Erasing takes a linked vault along, and nothing else that a link may lead to.
    void erasingALink_data()
    {
        QTest::addColumn<QString>("target");
        QTest::addColumn<bool>("goes");
        QTest::newRow("this user's vault") << QStringLiteral("vault") << true;
        QTest::newRow("another file") << QStringLiteral("letter") << false;
        QTest::newRow("a folder") << QStringLiteral("folder") << false;
        QTest::newRow("another user's vault") << QStringLiteral("theirs") << false;
        QTest::newRow("storage that is away") << QStringLiteral("away/vault") << false;
        QTest::newRow("a vault that cannot be deleted") << QStringLiteral("stuck") << false;
    }
    void erasingALink()
    {
        QFETCH(QString, target);
        QFETCH(bool, goes);
        QTemporaryDir dir, other;
        const QString to = other.filePath(target), path = dir.filePath(QStringLiteral("vault.json"));
        if (target == QLatin1String("folder"))
            QVERIFY(QDir().mkpath(to));
        else if (!target.startsWith(QLatin1String("away")))
            QVERIFY(put(to, target == QLatin1String("letter") ? QByteArray("Dear Alice") : vaultText));
        if (target == QLatin1String("theirs") && (geteuid() != 0 || ::chown(QFile::encodeName(to).constData(), 12345, 0) != 0))
            QSKIP("needs root to make another user's file");
        QVERIFY(QFile::link(to, path));
        if (target == QLatin1String("stuck"))
            steps::spoil(0, steps::Before);
        const Removal r = removeVault(path);
        QCOMPARE(r.what, Result::Yes);
        QVERIFY(!QFileInfo(path).isSymLink());
        QCOMPARE(QFileInfo::exists(to), !goes && !target.startsWith(QLatin1String("away")));
        QCOMPARE(r.left, goes ? QString() : target.startsWith(QLatin1String("away")) ? to : QFileInfo(to).canonicalFilePath());
    }

    // A process that ended half way may have left a whole sealed vault under another name.
    void erasingTakesUnfinishedCopies()
    {
        QTemporaryDir dir;
        for (const char *name : {"vault.json", "vault.json.kyauth-new", "vault.json.aB3xYz", "vault.json.backup", "state.json"})
            QVERIFY(put(dir.filePath(QLatin1String(name)), vaultText));
        const Removal r = removeVault(dir.filePath(QStringLiteral("vault.json")));
        QCOMPARE(r.what, Result::Yes);
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), (QStringList{QStringLiteral("state.json"), QStringLiteral("vault.json.backup")}));
        QCOMPARE(r.left, dir.filePath(QStringLiteral("vault.json.backup"))); // somebody's own copy: named, not deleted
    }

    void oneOwnerPerFolder()
    {
        QTemporaryDir dir;
        {
            const auto first = Owner::of(dir.path());
            QCOMPARE(first->state(), Owner::Held);
            QCOMPARE(Owner::of(dir.path())->state(), Owner::Running);
            QVERIFY(first->holds()); // the refused one deleted nothing
        }
        QCOMPARE(Owner::of(dir.path())->state(), Owner::Held);
        QCOMPARE(Owner::of(dir.filePath(QStringLiteral("missing")))->state(), Owner::Failed);
    }

    // No lock is no permission to go on, whatever the reason.
    void everyFailedLockRefuses()
    {
        for (const int error : {ENOLCK, EINTR, EOPNOTSUPP, EACCES, EIO})
            for (int at = 0; at < 5; ++at) {
                QTemporaryDir dir;
                steps::spoil(at, steps::Before);
                steps::error = error;
                const auto owner = Owner::of(dir.path());
                QVERIFY(steps::reached());
                QCOMPARE(owner->state(), Owner::Failed);
                QCOMPARE(owner->error(), error);
                QVERIFY(!owner->holds());
            }
    }

    // Released versions use QLockFile on kyauth.lock. It goes by the kernel's lock in the end, however stale
    // the file looks, and it deletes the file by name as it quits, even if that is this copy's by then.
    void releasedVersionsLock()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("kyauth.lock"));
        {
            QLockFile released(path);
            QVERIFY(released.tryLock(0));
            QCOMPARE(Owner::of(dir.path())->state(), Owner::Running);
        }
        auto owner = Owner::of(dir.path());
        QCOMPARE(owner->state(), Owner::Held);
        qint64 pid = 0;
        QString host, app;
        QVERIFY(QLockFile(path).getLockInfo(&pid, &host, &app));
        QCOMPARE(pid, QCoreApplication::applicationPid());
        QVERIFY(app.startsWith(QLatin1String("test_disk")));
        for (const char *says : {"", "999999999\nkyauth\n\n", "1\nother\n\n"}) { // nobody, a dead one, another program
            QVERIFY(put(path, says));
            const struct timespec old[2] = {{1, 0}, {1, 0}};
            QVERIFY(::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), old, 0) == 0);
            QVERIFY(!QLockFile(path).tryLock(0));
            QVERIFY(owner->holds());
        }
        QVERIFY(QFile::remove(path)); // a released one quit
        QVERIFY(owner->holds());      // taken again
        QVERIFY(!QLockFile(path).tryLock(0));
        QVERIFY(QFile::remove(path));
        {
            QLockFile faster(path);
            QVERIFY(faster.tryLock(0));
            QVERIFY(!owner->holds());
            Write w;
            w.owner = owner;
            QCOMPARE(writeFile(dir.filePath(QStringLiteral("f")), "x", w).what, Result::NotOurs);
            QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("f"))));
        }
        QVERIFY(owner->holds()); // it is gone, so this copy goes on
        owner.reset();
        QVERIFY(!QFile::exists(path)); // and a released version starts at once
    }

    void aReplacedFolderIsNoticed()
    {
        QTemporaryDir home;
        const QString folder = home.filePath(QStringLiteral("app"));
        QVERIFY(QDir().mkpath(folder));
        const auto owner = Owner::of(folder);
        QVERIFY(QDir().rename(folder, home.filePath(QStringLiteral("moved"))) && QDir().mkpath(folder));
        QVERIFY(!owner->holds());
        QCOMPARE(Owner::of(folder)->state(), Owner::Held);
        QVERIFY(QDir(folder).entryList(QDir::Files).size() <= 1);
    }

    // What this version does not change keeps its bytes: order, spaces, large numbers, names it does not know.
    void whatIsNotChangedKeepsItsBytes()
    {
        const QByteArray was = json("{ 'z': 9007199254740993, 'a\\u0062': [1.0,  {'q':'}],\\'{'}],\n"
                 "            'list': [ {'id':'x','n':12345678901234567891}, {'id':'x'}, 'odd' ], 'z2' : {'k':1e2, 'keep': 1.50} }");
        QJsonObject o = QJsonDocument::fromJson(was).object();
        QVERIFY(!o.isEmpty());
        QCOMPARE(keepJson(o, was), was);
        QJsonArray list = o.value(QStringLiteral("list")).toArray();
        list.removeAt(1);
        list.append(QStringLiteral("new"));
        o.insert(QStringLiteral("list"), list);
        o.insert(QStringLiteral("more"), true);
        QJsonObject z2 = o.value(QStringLiteral("z2")).toObject();
        z2.insert(QStringLiteral("k"), 7);
        o.insert(QStringLiteral("z2"), z2);
        const QByteArray now = keepJson(o, was);
        QCOMPARE(now, json("{'z':9007199254740993,'a\\u0062':[1.0,  {'q':'}],\\'{'}],'list':[{'id':'x','n':12345678901234567891},'odd','new'],'z2':{'k':7,'keep':1.50},'more':true}"));
        QCOMPARE(QJsonDocument::fromJson(now).object(), o);
        o.remove(QStringLiteral("z"));
        QCOMPARE(QJsonDocument::fromJson(keepJson(o, now)).object(), o);
        QCOMPARE(keepJson(QJsonObject{{QStringLiteral("b"), 2}}, json("{'b':0,'b':1}")), json("{'b':0,'b':2}"));
        QCOMPARE(keepJson(QJsonArray(), "[1, 2]"), QByteArray("[]"));
        QCOMPARE(keepJson(QJsonObject{{QStringLiteral("a"), 1}}, {}), json("{'a':1}"));
    }

    // The file around the sealed part belongs to the format too.
    void theVaultFileKeepsWhatItDoesNotKnow()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json")), pass = QStringLiteral("402917");
        QVERIFY(Vault::create(path, pass, ScryptParams{1024, 8, 1}, {{QStringLiteral("k"), 1}}));
        QByteArray file = bytes(path);
        file.insert(1, json("'later': 9007199254740993,"));
        QVERIFY(put(path, file));
        auto v = Vault::open(path, pass);
        QVERIFY(v);
        v->data.insert(QStringLiteral("k"), 2);
        QCOMPARE(v->save().what, Result::Yes);
        QVERIFY(bytes(path).startsWith(json("{'later':9007199254740993,")));
        QCOMPARE(Vault::open(path, pass)->data.value(QStringLiteral("k")).toInt(), 2);
        // Another key derivation is another format, not a wrong passcode.
        QVERIFY(put(path, bytes(path).replace("\"scrypt\"", "\"argon2\"")));
        QVERIFY(!Vault::readable(path));
    }
};

QTEST_GUILESS_MAIN(TestDisk)
#include "test_disk.moc"
