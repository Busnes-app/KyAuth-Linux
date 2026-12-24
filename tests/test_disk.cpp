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
// Writes over a file that this app has read, as the app does it.
Result change(const QString &path, const QByteArray &text)
{
    const QByteArray was = bytes(path);
    return writeFile(path, text, {{}, QFile::exists(path) ? &was : nullptr});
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
                steps::spoil(at, how);
                const Result r = writeFile(path, "new", {{}, fresh ? nullptr : &old});
                more = steps::reached();
                const QByteArray name = steps::seen.value(at);
                steps::healthy();
                const QByteArray where = QByteArray::number(at) + ' ' + name + ' ' + QByteArray::number(how);
                QVERIFY2(bytes(path) == (r ? "new" : old), where.constData());
                const bool folder = more && name.endsWith("the folder");
                QVERIFY2(r.what != Result::Unsure ? !folder : folder, where.constData());
                QVERIFY2(r.what == Result::Yes || r.error == EIO, where.constData());
                QVERIFY(change(path, "next")); // whatever was left behind is no obstacle
                QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{QStringLiteral("f")});
            }
            QVERIFY(at > 5);
        }
    }

    void aFullDiskIsNamed()
    {
        QTemporaryDir dir;
        steps::only = "write";
        steps::error = ENOSPC;
        QCOMPARE(change(dir.filePath(QStringLiteral("f")), "x").error, ENOSPC);
        QVERIFY(QDir(dir.path()).isEmpty());
    }

    // Some file systems cannot sync a folder. Nobody may be kept out for that.
    void aFolderThatCannotBeSynced()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f"));
        steps::only = "sync the folder";
        steps::error = EINVAL;
        QCOMPARE(change(path, "2").what, Result::Yes);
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
        const auto write = [&](const char *text) {
            steps::healthy();
            if (old) {
                steps::only = "rename new";
                steps::error = EINVAL;
            }
            const Result r = writeFile(path, text, {});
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

    // Another program writes at each moment before the last look: its file stays, whole.
    void aChangedFileIsNotReplaced()
    {
        const QByteArray read = "1";
        for (const char *when : {"create", "write", "sync", "start"}) {
            for (const QByteArray &theirs : {QByteArray("somebody else's"), QByteArray("9"), QByteArray("")}) { // longer, as long, shorter
                QTemporaryDir dir;
                const QString path = dir.filePath(QStringLiteral("f"));
                QVERIFY(put(path, read));
                const auto change = [&] { QVERIFY(QFile::remove(path) && put(path, theirs)); };
                if (QByteArray(when) == "start")
                    change();
                steps::meanwhile = [&](const QByteArray &step) {
                    if (step == when)
                        change();
                };
                QCOMPARE(writeFile(path, "2", {{}, &read}).what, Result::Changed);
                steps::healthy();
                QCOMPARE(bytes(path), theirs);
                QVERIFY(QFile::remove(path));
                QCOMPARE(writeFile(path, "2", {{}, &read}).what, Result::Changed);
                QVERIFY(!QFile::exists(path));
            }
        }
    }

    // Everything that can be at a name this app uses. It is left alone and named, whatever the app wants to do.
    void whatIsInTheWayStays_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("thing");
        for (const char *name : {"kyauth.lock", "owner.lock", "vault.json", "unfinished"})
            for (const char *thing : {"link", "link away", "link to a folder", "hard link", "folder", "pipe", "letter", "newer"})
                QTest::newRow(qPrintable(QStringLiteral("%1, %2").arg(QLatin1String(name), QLatin1String(thing))))
                    << QString::fromLatin1(name) << QString::fromLatin1(thing);
    }
    void whatIsInTheWayStays()
    {
        QFETCH(QString, name);
        QFETCH(QString, thing);
        QTemporaryDir dir, other;
        const QString vault = dir.filePath(QStringLiteral("vault.json")), path = name == QLatin1String("unfinished") ? unfinishedName(vault) : dir.filePath(name);
        const QString theirs = other.filePath(QStringLiteral("theirs"));
        QVERIFY(thing == QLatin1String("link to a folder") ? QDir().mkpath(theirs) : thing == QLatin1String("link away") || put(theirs, vaultText));
        const QByteArray at = QFile::encodeName(path), to = QFile::encodeName(theirs);
        if (thing.startsWith(QLatin1String("link")))
            QVERIFY(QFile::link(theirs, path));
        else if (thing == QLatin1String("hard link"))
            QVERIFY(::link(to.constData(), at.constData()) == 0);
        else if (thing == QLatin1String("folder"))
            QVERIFY(QDir().mkpath(path));
        else if (thing == QLatin1String("pipe"))
            QVERIFY(::mkfifo(at.constData(), 0600) == 0);
        else
            QVERIFY(put(path, thing == QLatin1String("newer") ? vaultText : QByteArray("Dear Alice")));
        const auto look = [&] {
            struct stat s;
            const bool there = ::lstat(at.constData(), &s) == 0;
            const Content c = readFile(path, 1000, true);
            return QByteArray::number(there) + QByteArray::number(qulonglong(s.st_ino)) + ' ' + QByteArray::number(s.st_mode) + ' '
                + QByteArray::number(qulonglong(s.st_nlink)) + ' ' + QByteArray::number(qlonglong(s.st_mtim.tv_nsec)) + c.bytes + bytes(theirs);
        };
        const QByteArray before = look();

        if (name.endsWith(QLatin1String("lock"))) {
            for (int i = 0; i < 2; ++i) {
                const auto owner = Owner::of(dir.path());
                QCOMPARE(owner->state(), Owner::Failed);
                QCOMPARE(owner->inTheWay(), path);
                QVERIFY(!owner->holds());
            }
            QCOMPARE(look(), before);
            // It takes the lock file's place while the app runs.
            QTemporaryDir second;
            const auto owner = Owner::of(second.path());
            const QByteArray lock = QFile::encodeName(second.filePath(name));
            QCOMPARE(owner->state(), Owner::Held);
            QVERIFY(::unlink(lock.constData()) == 0 && ::rename(at.constData(), lock.constData()) == 0);
            QVERIFY(!owner->holds());
            QCOMPARE(owner->inTheWay(), second.filePath(name));
            QCOMPARE(writeFile(second.filePath(QStringLiteral("f")), "x", {owner}).what, Result::NotOurs);
            QVERIFY(::rename(lock.constData(), at.constData()) == 0);
            QCOMPARE(look(), before);
            return;
        }
        if (name == QLatin1String("unfinished") && !thing.contains(QLatin1String("link")) && thing != QLatin1String("folder") && thing != QLatin1String("pipe")) {
            QCOMPARE(writeFile(vault, "new", {}).what, Result::Yes); // our own name: a process ended half way
            QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{QStringLiteral("vault.json")});
            return;
        }
        const Result fresh = writeFile(vault, "new", {});
        QCOMPARE(fresh.what, name == QLatin1String("unfinished") ? Result::InTheWay : Result::Taken);
        const QByteArray read = "Dear Alice";
        const Result changed = writeFile(vault, "new", {{}, &read});
        if (thing == QLatin1String("letter")) { // what was read is what is there
            QCOMPARE(changed.what, Result::Yes);
            return;
        }
        const bool readable = thing == QLatin1String("hard link") || thing == QLatin1String("newer");
        QCOMPARE(changed.what, name == QLatin1String("vault.json") && readable ? Result::Changed : Result::InTheWay);
        if (changed.what == Result::InTheWay)
            QCOMPARE(changed.where, path);
        QCOMPARE(look(), before);
        QCOMPARE(removePlain(path).what, thing == QLatin1String("newer") ? Result::Yes : Result::InTheWay);
        if (thing != QLatin1String("newer"))
            QCOMPARE(look(), before);
        const bool regular = thing == QLatin1String("newer") || thing == QLatin1String("hard link");
        const Removal r = removeVault(vault);
        QCOMPARE(r.what, name == QLatin1String("vault.json") && !regular && !thing.startsWith(QLatin1String("link")) ? Result::InTheWay : Result::Yes);
        if (name == QLatin1String("unfinished"))
            QCOMPARE(r.copies, QStringList{path});
        if (r.what == Result::InTheWay || name == QLatin1String("unfinished"))
            QCOMPARE(look(), before);
        if (thing == QLatin1String("link") || thing == QLatin1String("hard link"))
            QCOMPARE(bytes(theirs), vaultText);
    }

    // Another user's files. CI runs this one again as root.
    void anotherUsersFilesStay()
    {
        if (geteuid() != 0)
            QSKIP("needs root to make another user's file");
        for (const char *name : {"kyauth.lock", "owner.lock", "vault.json", "unfinished"}) {
            QTemporaryDir dir;
            const QString vault = dir.filePath(QStringLiteral("vault.json"));
            const QString path = QByteArray(name) == "unfinished" ? unfinishedName(vault) : dir.filePath(QLatin1String(name));
            const QByteArray text = QByteArray(name).endsWith("lock") ? QByteArray() : vaultText;
            QVERIFY(put(path, text) && ::chown(QFile::encodeName(path).constData(), 12345, 0) == 0);
            if (QByteArray(name).endsWith("lock")) {
                QCOMPARE(Owner::of(dir.path())->inTheWay(), path);
            } else {
                QCOMPARE(writeFile(vault, "new", {{}, &text}).what, Result::InTheWay);
                QCOMPARE(removePlain(path).what, Result::InTheWay);
                QCOMPARE(removeVault(vault).what, QByteArray(name) == "vault.json" ? Result::InTheWay : Result::Yes);
            }
            QVERIFY(QFile::exists(path));
            QCOMPARE(bytes(path), text);
        }
    }

    void removingAtEveryStep()
    {
        for (const bool whole : {false, true})
            for (const steps::How how : {steps::Before, steps::After, steps::Ends}) {
                int at = 0;
                for (bool more = true; more; ++at) {
                    QTemporaryDir dir;
                    const QString path = dir.filePath(QStringLiteral("vault.json"));
                    QVERIFY(put(path, vaultText) && (!whole || put(unfinishedName(path), vaultText)));
                    steps::spoil(at, how);
                    const Removal r = whole ? removeVault(path) : removePlain(path);
                    more = steps::reached();
                    const QByteArray where = QByteArray::number(at) + ' ' + steps::seen.value(at) + ' ' + QByteArray::number(how);
                    steps::healthy();
                    QVERIFY2(QFile::exists(path) == !r, where.constData());
                    QVERIFY2(r || r.error == EIO, where.constData());
                    if (r.what == Result::Yes && whole) // nothing is left, or it is named
                        QVERIFY2(QFile::exists(unfinishedName(path)) == r.copies.contains(unfinishedName(path)), where.constData());
                }
                QVERIFY(at > 3);
            }
        QTemporaryDir dir;
        QCOMPARE(removePlain(dir.filePath(QStringLiteral("f"))).what, Result::Yes); // nothing there is fine
    }

    // Erasing takes our own entry. What a link leads to, and every other name of the file, is still there: said.
    void erasingLeavesWhatALinkLeadsTo_data()
    {
        QTest::addColumn<QString>("target");
        for (const char *target : {"vault", "letter", "folder", "away/vault"})
            QTest::newRow(target) << QString::fromLatin1(target);
    }
    void erasingLeavesWhatALinkLeadsTo()
    {
        QFETCH(QString, target);
        QTemporaryDir dir, other;
        const QString to = other.filePath(target), path = dir.filePath(QStringLiteral("vault.json"));
        if (target == QLatin1String("folder"))
            QVERIFY(QDir().mkpath(to));
        else if (!target.startsWith(QLatin1String("away")))
            QVERIFY(put(to, target == QLatin1String("letter") ? QByteArray("Dear Alice") : vaultText));
        const QByteArray before = bytes(to);
        QVERIFY(QFile::link(to, path));
        const Removal r = removeVault(path);
        QCOMPARE(r.what, Result::Yes);
        QVERIFY(!QFileInfo(path).isSymLink());
        QCOMPARE(QFileInfo::exists(to), !target.startsWith(QLatin1String("away")));
        QCOMPARE(bytes(to), before);
        QCOMPARE(r.target, QFileInfo::exists(to) ? QFileInfo(to).canonicalFilePath() : to);
        QVERIFY(!r.otherName);
    }

    // What goes is one name of our own making. Everything else that may be a copy is named.
    void erasingNamesTheCopies()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        for (const char *name : {"vault.json", "vault.json.aB3xYz", "vault.json.backup", "vault.json.kyauth-new", "old vault.json", "kept"})
            QVERIFY(put(dir.filePath(QLatin1String(name)), vaultText));
        QVERIFY(put(unfinishedName(path), vaultText) && put(dir.filePath(QStringLiteral("state.json")), "{}"));
        QVERIFY(::link(QFile::encodeName(path).constData(), QFile::encodeName(dir.filePath(QStringLiteral("vault.json.2"))).constData()) == 0);
        const Removal r = removeVault(path);
        QCOMPARE(r.what, Result::Yes);
        QVERIFY(r.otherName);
        QStringList left;
        for (const char *name : {"kept", "old vault.json", "vault.json.2", "vault.json.aB3xYz", "vault.json.backup", "vault.json.kyauth-new"})
            left << dir.filePath(QLatin1String(name));
        QStringList copies = r.copies;
        copies.sort();
        QCOMPARE(copies, left);
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files).size(), 7); // and state.json
    }

    // The process ended between the two names of a new file: the second name is no obstacle later.
    void endedBetweenTwoNames()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json"));
        for (const bool erase : {false, true}) {
            QVERIFY(put(path, "1"));
            QVERIFY(::link(QFile::encodeName(path).constData(), QFile::encodeName(unfinishedName(path)).constData()) == 0);
            QVERIFY(erase ? bool(removeVault(path)) : bool(change(path, "2")));
            QVERIFY(!QFile::exists(unfinishedName(path)));
            QCOMPARE(bytes(path), QByteArray(erase ? "none" : "2"));
        }
    }

    // The folder is replaced at its path just before the vault goes: the one that is there now stays.
    void erasingStaysInItsFolder()
    {
        QTemporaryDir home;
        const QString folder = home.filePath(QStringLiteral("app")), vault = folder + QStringLiteral("/vault.json");
        QVERIFY(QDir().mkpath(folder) && put(vault, vaultText));
        const auto owner = Owner::of(folder);
        steps::healthy();
        steps::meanwhile = [&](const QByteArray &step) {
            if (step == "delete" && steps::seen.count("delete") == 1)
                QVERIFY(QDir().rename(folder, home.filePath(QStringLiteral("moved"))) && QDir().mkpath(folder) && put(vault, "theirs"));
        };
        removeVault(vault, owner);
        steps::healthy();
        QCOMPARE(bytes(vault), QByteArray("theirs"));
        QVERIFY(!QFile::exists(home.filePath(QStringLiteral("moved/vault.json"))));
        QCOMPARE(removeVault(vault, owner).what, Result::NotOurs);
        QCOMPARE(bytes(vault), QByteArray("theirs"));
    }

    void filesAreReadWithALimit()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("f"));
        QCOMPARE(readFile(path, 3, true).what, Content::Missing);
        QVERIFY(put(path, "123"));
        QCOMPARE(readFile(path, 3, true).bytes, QByteArray("123"));
        const Content c = readFile(path, 2, true);
        QVERIFY(c.what == Content::Refused && c.tooLarge && c.bytes.isEmpty());
        QCOMPARE(readFile(dir.path(), 100, true).what, Content::Refused);
        QCOMPARE(readFile(QStringLiteral("/dev/zero"), 100, true).what, Content::Refused);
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
        QVERIFY(QLockFile(path).tryLock(0)); // a released version starts at once, whatever the file says
        for (const char *says : {"", "999999999\nkyauth\n\n", "1\nother\nhost\nid\nid\n"}) {
            QVERIFY(put(path, says));
            QVERIFY(Owner::of(dir.path())->holds());
            QCOMPARE(bytes(path), QByteArray(says)); // read, never written
        }
    }

    // Another name of any file, also of one that looks like a lock file, is not taken for one.
    void aLockFileHasOneName()
    {
        for (const char *name : {"/owner.lock", "/kyauth.lock"}) {
            QTemporaryDir dir, other;
            const QString theirs = other.filePath(QStringLiteral("empty")), lock = dir.path() + QLatin1String(name);
            QVERIFY(put(theirs, ""));
            QVERIFY(::link(QFile::encodeName(theirs).constData(), QFile::encodeName(lock).constData()) == 0);
            const auto owner = Owner::of(dir.path());
            QCOMPARE(owner->state(), Owner::Failed);
            QCOMPARE(owner->inTheWay(), lock);
            QVERIFY(QFile::exists(lock) && QFile::exists(theirs));
        }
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
        QCOMPARE(QDir(folder).entryList(QDir::Files), (QStringList{QStringLiteral("kyauth.lock"), QStringLiteral("owner.lock")}));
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
