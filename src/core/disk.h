#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

namespace ky {

// Everything here changes only what this app made itself. Anything else in its way stays as it is and is named.

// What became of a change on the disk.
struct Result {
    enum What {
        No,      // nothing changed
        Yes,     // done, and the disk confirmed it
        Unsure,  // done, and every reader sees it, but the disk did not confirm it: a power loss may undo it
        Taken,   // a new file was asked for and there is one already; nothing changed
        Changed, // the file is not the one that was read before; nothing changed
        NotOurs, // the folder or its lock is no longer this copy's; nothing changed
        Beside,  // done, but another program had saved the file in the same moment: that one is now at `where`
        InTheWay, // what is at `where` was not made by this app, or cannot be told; nothing changed
    };
    What what = No;
    int error = 0; // errno, or 0 when there is none
    QString where = {};
    explicit operator bool() const { return what == Yes || what == Unsure || what == Beside; }
};

// A whole file, read with a limit. It opens no pipe or device and never waits.
struct Content {
    enum What {
        Missing,
        Fine,
        Refused, // it cannot be read, is no regular file, or is larger than the limit
    };
    What what = Refused;
    QByteArray bytes;
    bool own = false;      // this user's
    bool tooLarge = false;
};
// A vault with 1,000 accounts needs less than 1 MiB.
constexpr qint64 kVaultLimit = 16 << 20, kStateLimit = 1 << 20;
Content readFile(const QString &path, qint64 limit, bool follow);

// Makes a folder, with those above it that are missing. 0 or errno. No folder it makes is ever a link, and nothing
// is made where a link leads.
int makeFolder(const QString &path);

// Makes this process the only one that works in a folder, for as long as the object lives. It holds two
// files with the kernel's lock and never writes to them or deletes them: a lock file can be another name of
// any other file. A folder that is a link is not opened: it may lead to another app's data. `kyauth.lock` is
// QLockFile's in released versions: they take it for stale by its process ID or its age, but they never delete it
// while another process holds the kernel's lock. They do delete it by name as they quit, whoever holds it by then.
// So there is also `owner.lock`, which only this version and later ones know.
class Owner {
public:
    enum State {
        Held,
        Running, // another copy, released or new, has the folder
        Failed,  // it could not be locked at all; see error() and inTheWay()
        Lost,    // the folder or a lock file is not the one that was locked any more, so another copy may be at work
    };
    static std::shared_ptr<Owner> of(const QString &folder);
    // Only notices when the folder is replaced at its path. For tests, which drive several in one process.
    static std::shared_ptr<Owner> watch(const QString &folder);
    ~Owner();
    Owner(const Owner &) = delete;
    Owner &operator=(const Owner &) = delete;

    State state() const { return m_state; }
    int error() const { return m_error; }
    // What is at a lock file's name and is no lock file of this app, or the folder when that is a link;
    // "" when that is not the reason.
    QString inTheWay() const { return m_inTheWay; }
    // The folder and the lock files at their paths are still those that were locked. Once they are not, this is
    // false for good: in between another copy may have worked here, so only a new start may. Call it from one thread.
    bool holds();

private:
    explicit Owner(const QString &folder);
    State lock(const char *name, int *fd);
    bool same(const QByteArray &path, int fd) const;

    QByteArray m_folder;
    int m_dir = -1; // open, so the folder's identity cannot be reused
    int m_released = -1;
    int m_mine = -1;
    bool m_locks = false;
    State m_state = Failed;
    int m_error = 0;
    QString m_inTheWay;
};

struct Write {
    std::shared_ptr<Owner> owner; // checked last, just before the file is put in place
    // The bytes the file must still hold. Without them there must be no file yet: none is ever replaced unread.
    // A link is never followed and never replaced.
    const QByteArray *was = nullptr;
};
// Writes a whole file with owner-only permissions, or leaves the old one as it is.
Result writeFile(const QString &path, const QByteArray &bytes, const Write &how);

struct Removal {
    // For the entry at `path`. InTheWay: it is not this app's to delete. Changed: another program saved a vault in the
    // same moment, and that one is there.
    Result::What what = Result::No;
    int error = 0;
    explicit operator bool() const { return what == Result::Yes || what == Result::Unsure; }
    QString where = {}; // what an error or InTheWay is about; "" for the entry itself
    // What is still there and may hold the vault. This app deletes none of it.
    QString target;         // the entry was a link, and led here
    bool otherName = false; // the file has another name somewhere (a hard link)
    QStringList copies;     // in the same folder: named after the vault, or in its format
};
// Removes a regular file of this user that has no other name. Nothing there is Yes.
Removal removePlain(const QString &path, const std::shared_ptr<Owner> &owner = {});
// Removes the entry of a vault, never what a link leads to, and the file a write of this app left unfinished
// beside it. Nothing else. `same` tells from the contents whether it is the vault that was judged: any other one stays.
using SameVault = std::function<bool(const Content &)>;
Removal removeVault(const QString &path, const std::shared_ptr<Owner> &owner = {}, const SameVault &same = {});
// The name under which a file is written before it is put in place. No person and no other program makes it.
QString unfinishedName(const QString &path);
// The name to which a file is taken away while it is looked at, before it is deleted or, where two files cannot change
// places, replaced. The same holds for it.
QString takenName(const QString &path);
// Puts back what a process that ended in that moment left there. Call it at the start, before the file is looked for.
// If there is a file at `path` again: `keep` gives the one that was left a name of its own (Beside), else it goes.
Result finishTaken(const QString &path, bool keep = false);

} // namespace ky
