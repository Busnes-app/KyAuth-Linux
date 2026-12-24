#pragma once

#include <QByteArray>
#include <QString>
#include <memory>

namespace ky {

// What became of a change on the disk.
struct Result {
    enum What {
        No,      // nothing changed
        Yes,     // done, and the disk confirmed it
        Unsure,  // done, and every reader sees it, but the disk did not confirm it: a power loss may undo it
        Taken,   // a new file was asked for and there is one already; nothing changed
        Changed, // the file is not the one that was read before; nothing changed
        NotOurs, // the folder or its lock is no longer this copy's; nothing changed
    };
    What what = No;
    int error = 0; // errno, or 0 when there is none
    explicit operator bool() const { return what == Yes || what == Unsure; }
};

// Makes this process the only one that works in a folder, for as long as the object lives. It holds two
// files with the kernel's lock. `kyauth.lock` is QLockFile's in released versions: they take it for stale by
// its process ID or its age, but they never delete it while another process holds the kernel's lock. They do
// delete it by name as they quit, whoever holds it by then. So there is also `owner.lock`, which only this
// version and later ones know and never delete.
class Owner {
public:
    enum State {
        Held,
        Running, // another copy, released or new, has the folder
        Failed,  // it could not be locked at all; see error()
    };
    static std::shared_ptr<Owner> of(const QString &folder);
    // Only notices when the folder is replaced at its path. For tests, which drive several in one process.
    static std::shared_ptr<Owner> watch(const QString &folder);
    ~Owner();
    Owner(const Owner &) = delete;
    Owner &operator=(const Owner &) = delete;

    State state() const { return m_state; }
    int error() const { return m_error; }
    // The folder at the path is still the one that was locked. A lock file that somebody deleted is taken
    // again; false when another copy was faster. Call it from one thread.
    bool holds();

private:
    explicit Owner(const QString &folder);
    State lock(const char *name, int *fd);
    State lockReleased();
    bool same(const QByteArray &path, int fd) const;

    QByteArray m_folder;
    int m_dir = -1; // open, so the folder's identity cannot be reused
    int m_released = -1;
    int m_mine = -1;
    bool m_locks = false;
    State m_state = Failed;
    int m_error = 0;
};

struct Write {
    std::shared_ptr<Owner> owner; // checked last, just before the file is put in place
    bool fresh = false;                 // there must be no file yet: it is never replaced
    // The file must still hold these bytes. Then a link is followed; without it a link is replaced.
    const QByteArray *expected = nullptr;
};
// Writes a whole file with owner-only permissions, or leaves the old one as it is.
Result writeFile(const QString &path, const QByteArray &bytes, const Write &how = {});

struct Removal {
    Result::What what = Result::No; // Yes, Unsure or No, for the entry at `path`
    int error = 0;
    QString left; // something that may hold the vault is still there: not deleted, or not this app's to delete
};
// Removes an entry, never what a link leads to. Nothing there is Yes.
Removal removeEntry(const QString &path);
// Removes a vault with its unfinished copies. What a link leads to goes too, but only if it is a regular
// file of this user in the vault's format.
Removal removeVault(const QString &path);

} // namespace ky
