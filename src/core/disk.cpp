#include "disk.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ky {
namespace {

QByteArray folderOf(const QString &path) { return QFile::encodeName(QFileInfo(path).path()); }

bool sameFile(const struct stat &a, const struct stat &b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

bool regularAndOurs(const struct stat &s) { return S_ISREG(s.st_mode) && s.st_uid == ::geteuid(); }

bool isPlain(const struct stat &s) { return regularAndOurs(s) && s.st_nlink == 1; }

// Names are paths, or names in an open folder `dir`.
bool gone(const QByteArray &path, int dir = AT_FDCWD)
{
    const int fd = ::openat(dir, path.constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT;
    ::close(fd);
    return false;
}

// 0, or why the disk did not confirm what changed in a folder. A new name or a removal is only certain then.
int syncFolder(int fd)
{
    int error = ::fsync(fd) == 0 ? 0 : errno;
    // Some file systems cannot sync a folder at all. That is no fault of the disk: ask for all of it.
    if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP)
        error = ::syncfs(fd) == 0 ? 0 : errno;
    return error;
}
int syncFolder(const QByteArray &folder)
{
    const int fd = ::open(folder.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return errno;
    const int error = syncFolder(fd);
    ::close(fd);
    return error;
}

bool writeAll(int fd, const QByteArray &bytes)
{
    for (qsizetype at = 0; at < bytes.size();) {
        const ssize_t n = ::write(fd, bytes.constData() + at, size_t(bytes.size() - at));
        if (n < 0 && errno != EINTR)
            return false;
        at += qMax<ssize_t>(n, 0);
    }
    return true;
}

// Up to `limit` bytes from the start, or nullopt when there are more or it cannot be read.
std::optional<QByteArray> readAll(int fd, qint64 limit)
{
    QByteArray out;
    char part[65536];
    for (;;) {
        const ssize_t n = ::pread(fd, part, sizeof part, out.size());
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || out.size() + n > limit)
            return std::nullopt;
        if (n == 0)
            return out;
        out.append(part, int(n));
    }
}

// 0 or errno. Puts `from` at `to`, which must not exist, in one step.
int moveNew(const QByteArray &from, const QByteArray &to, int dir = AT_FDCWD)
{
    if (::renameat2(dir, from.constData(), dir, to.constData(), RENAME_NOREPLACE) == 0)
        return 0;
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP)
        return errno;
    // The file system cannot do that. A second name for the file refuses an existing one as well.
    return ::linkat(dir, from.constData(), dir, to.constData(), 0) == 0 ? 0 : errno;
}

// 0 or errno. What is at `from` and what is at `to` change places in one step, so neither is ever missing or lost.
int swap(const QByteArray &from, const QByteArray &to)
{
    return ::renameat2(AT_FDCWD, from.constData(), AT_FDCWD, to.constData(), RENAME_EXCHANGE) == 0 ? 0 : errno;
}

bool isAt(const QByteArray &path, const struct stat &file)
{
    struct stat s;
    return ::lstat(path.constData(), &s) == 0 && sameFile(s, file);
}

// Deletes a name, and asks again when that failed. An error stays without a word: the next write tries it too.
void drop(const QByteArray &path)
{
    for (int i = 0; i < 2 && !gone(path); ++i)
        ::unlink(path.constData());
}

constexpr int kForeign = -1;
// 0 when nothing is there any more, errno, or kForeign for something this app did not make. `from` is an
// unfinished file for `to`; both can be names of one file, when a process ended between link and unlink.
int dropUnfinished(const QByteArray &from, const QByteArray &to)
{
    struct stat s, t;
    if (::lstat(from.constData(), &s) != 0)
        return errno == ENOENT ? 0 : errno;
    const bool second = s.st_nlink == 2 && ::lstat(to.constData(), &t) == 0 && sameFile(s, t);
    if (!regularAndOurs(s) || (s.st_nlink != 1 && !second))
        return kForeign;
    const int error = ::unlink(from.constData()) == 0 ? 0 : errno;
    return gone(from) ? 0 : error; // it can work and still say no
}

// 0 when nothing is at `taken` any more, errno, or kForeign for something this app did not put there. What was taken
// away from `to` goes back. If a newer file came to `to` meanwhile, that one stays and the taken one is deleted.
// `any`: this process has just taken it, whatever it is.
int putBack(const QByteArray &taken, const QByteArray &to, int dir = AT_FDCWD, bool any = false)
{
    struct stat s;
    if (::fstatat(dir, taken.constData(), &s, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT ? 0 : errno;
    const bool ours = regularAndOurs(s) || (S_ISLNK(s.st_mode) && s.st_uid == ::geteuid());
    if (!ours && !any)
        return kForeign;
    int error = moveNew(taken, to, dir);
    if (gone(taken, dir)) // it can work and still say no
        return 0;
    if (error && error != EEXIST)
        return error;
    if (!ours)
        return kForeign;
    error = ::unlinkat(dir, taken.constData(), 0) == 0 ? 0 : errno; // the second name, or the older file
    return gone(taken, dir) ? 0 : error;
}

// Gives the file `file`, at `from`, a name beside `to` that no write takes away. "" with an error when that fails.
QString keepAside(const QByteArray &from, const QByteArray &to, const struct stat &file, int *error)
{
    for (int n = 1; n < 100; ++n) {
        const QByteArray aside = to + ".other-copy" + (n > 1 ? "-" + QByteArray::number(n) : QByteArray());
        *error = moveNew(from, aside);
        if (*error == EEXIST && !isAt(aside, file))
            continue;
        if (!isAt(aside, file))
            break;
        drop(from); // there only when it got a second name
        return QFile::decodeName(aside);
    }
    return {};
}

bool looksLikeVault(const QString &path)
{
    const QJsonObject o = QJsonDocument::fromJson(readFile(path, kVaultLimit, true).bytes).object();
    return o.value(QStringLiteral("kdf")).isObject() && o.value(QStringLiteral("data")).isString();
}

// Nothing, or what QLockFile writes: process ID, program, host, and in most versions two more IDs.
bool isLockText(const QByteArray &text)
{
    static const QRegularExpression form(QStringLiteral("\\A[0-9]{1,19}\\n[^\\n]*\\n[^\\n]*\\n([^\\n]*\\n){0,2}\\z"));
    return text.isEmpty() || form.match(QString::fromUtf8(text)).hasMatch();
}

} // namespace

QString unfinishedName(const QString &path)
{
    return path + QStringLiteral(".unfinished-07543aba-a831-4bc0-a040-4b44c635ddee");
}

QString takenName(const QString &path)
{
    return path + QStringLiteral(".taken-07543aba-a831-4bc0-a040-4b44c635ddee");
}

namespace {
Content readAt(int dir, const QByteArray &name, qint64 limit, bool follow)
{
    Content c;
    const int fd = ::openat(dir, name.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
    if (fd < 0) {
        c.what = errno == ENOENT && gone(name, dir) ? Content::Missing : Content::Refused;
        return c;
    }
    struct stat s;
    if (::fstat(fd, &s) == 0 && S_ISREG(s.st_mode)) {
        c.own = s.st_uid == ::geteuid();
        c.tooLarge = s.st_size > limit;
        if (!c.tooLarge)
            if (auto bytes = readAll(fd, limit)) {
                c.what = Content::Fine;
                c.bytes = *std::move(bytes);
            }
    }
    ::close(fd);
    return c;
}
} // namespace

Content readFile(const QString &path, qint64 limit, bool follow)
{
    return readAt(AT_FDCWD, QFile::encodeName(path), limit, follow);
}

// ---- One copy per folder --------------------------------------------------------------------

namespace {
// The folder, or -1 with errno. O_PATH: a confined app may not read the folders above its own.
int openMade(const QString &path)
{
    const QFileInfo entry(path);
    const int there = ::open(QFile::encodeName(path).constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (there >= 0 || errno != ENOENT || entry.path() == path)
        return there;
    const int above = openMade(entry.path());
    if (above < 0)
        return -1;
    const QByteArray name = QFile::encodeName(entry.fileName());
    int made = -1;
    if (::mkdirat(above, name.constData(), 0700) == 0 || errno == EEXIST)
        made = ::openat(above, name.constData(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const int error = errno;
    ::close(above);
    errno = error;
    return made;
}
} // namespace

int makeFolder(const QString &path)
{
    const int fd = openMade(QDir::cleanPath(path));
    if (fd < 0)
        return errno;
    ::close(fd);
    return 0;
}

// Without a slash at the end, which would follow a link.
Owner::Owner(const QString &folder) : m_folder(QFile::encodeName(QDir::cleanPath(folder)))
{
    m_dir = ::open(m_folder.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    m_error = m_dir < 0 ? errno : 0;
    struct stat s;
    if (m_dir < 0 && ::lstat(m_folder.constData(), &s) == 0 && S_ISLNK(s.st_mode))
        m_inTheWay = QFile::decodeName(m_folder);
}

std::shared_ptr<Owner> Owner::watch(const QString &folder)
{
    std::shared_ptr<Owner> o(new Owner(folder));
    if (o->m_dir >= 0)
        o->m_state = Held;
    return o;
}

std::shared_ptr<Owner> Owner::of(const QString &folder)
{
    std::shared_ptr<Owner> o(new Owner(folder));
    if (o->m_dir < 0)
        return o;
    o->m_locks = true;
    o->m_state = o->lock("/owner.lock", &o->m_mine);
    if (o->m_state == Held)
        o->m_state = o->lock("/kyauth.lock", &o->m_released);
    return o;
}

Owner::State Owner::lock(const char *name, int *fd)
{
    const QByteArray path = m_folder + name;
    m_inTheWay.clear();
    const auto refuse = [&](State state, int error) {
        m_error = error;
        if (*fd >= 0)
            ::close(*fd);
        *fd = -1;
        return state;
    };
    for (int tries = 0; tries < 100; ++tries) {
        // Open for writing only because a network file system wants that for a lock. Nothing is written.
        *fd = ::open(path.constData(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (*fd < 0 && errno == ENOENT) {
            *fd = ::open(path.constData(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (*fd < 0 && errno == EEXIST)
                continue;
            if (*fd < 0)
                return refuse(Failed, errno);
            // Empty and old is stale for a released version, so it can start at once if this process is killed.
            const struct timespec old[2] = {{1, 0}, {1, 0}};
            if (::futimens(*fd, old) != 0)
                qWarning("The lock file's date could not be set.");
        }
        if (*fd < 0) {
            if (errno == ELOOP || errno == EISDIR || errno == ENXIO || errno == EACCES) // a link, a folder, a socket, not ours
                m_inTheWay = QFile::decodeName(path);
            return refuse(Failed, errno);
        }
        if (::flock(*fd, LOCK_EX | LOCK_NB) != 0) // no lock, for whatever reason, is no permission to go on
            return refuse(errno == EWOULDBLOCK ? Running : Failed, errno);
        struct stat s;
        const auto text = ::fstat(*fd, &s) == 0 && regularAndOurs(s) && s.st_nlink <= 1 ? readAll(*fd, 4096) : std::nullopt;
        if (!text || !(fd == &m_released ? isLockText(*text) : text->isEmpty())) {
            m_inTheWay = QFile::decodeName(path);
            return refuse(Failed, 0);
        }
        if (same(path, *fd))
            return Held;
        ::close(*fd); // a released version deleted the file as it quit
        *fd = -1;
    }
    return Running;
}

bool Owner::same(const QByteArray &path, int fd) const
{
    struct stat mine, there;
    return fd >= 0 && ::fstat(fd, &mine) == 0 && ::lstat(path.constData(), &there) == 0 && sameFile(mine, there);
}

bool Owner::holds()
{
    if (m_state != Held)
        return false;
    if (same(m_folder, m_dir)
        && (!m_locks || (same(m_folder + "/owner.lock", m_mine) && same(m_folder + "/kyauth.lock", m_released))))
        return true;
    m_state = Lost; // locking the new file would not tell what happened while there was no lock
    return false;
}

Owner::~Owner()
{
    for (const int fd : {m_released, m_mine, m_dir})
        if (fd >= 0)
            ::close(fd);
}

// ---- Files ----------------------------------------------------------------------------------

namespace {
Result synced(const QString &path)
{
    const int error = syncFolder(folderOf(path));
    return {error ? Result::Unsure : Result::Yes, error};
}

// The same as replace() where two files cannot change places. The old file is taken away to a name of its own and looked
// at there. Then the new one gets the name only if it is still free. So no file is ever replaced, whenever another
// program saves. A process that ends in between leaves the old file at takenName(), and the next start puts it back.
Result replaceInTurn(const QString &path, const QByteArray &from, const QByteArray &to, const struct stat &mine, const QByteArray &was)
{
    const QByteArray taken = QFile::encodeName(takenName(path));
    // Can this disk give a file a name only if that is free? Tried with the new file, before the old one is touched.
    int error = moveNew(from, taken);
    if (!isAt(from, mine))
        error = moveNew(taken, from);
    drop(taken);
    if (!isAt(from, mine) || !gone(taken) || error) {
        dropUnfinished(from, to);
        return {Result::No, error ? error : EIO};
    }
    error = ::renameat(AT_FDCWD, to.constData(), AT_FDCWD, taken.constData()) == 0 ? 0 : errno;
    if (gone(taken)) {
        dropUnfinished(from, to);
        return error == ENOENT ? Result{Result::Changed} : Result{Result::No, error};
    }
    const Content old = readFile(QFile::decodeName(taken), was.size(), false);
    const bool same = old.what == Content::Fine && old.own && old.bytes == was;
    if (same) {
        error = moveNew(from, to);
        if (!error || isAt(to, mine)) { // it can work and still say no
            dropUnfinished(from, to); // there only when it got a second name
            const Result kept = synced(path);
            drop(taken);
            return kept;
        }
    }
    const int left = putBack(taken, to, AT_FDCWD, true);
    dropUnfinished(from, to);
    synced(path);
    if (left == kForeign)
        return {Result::InTheWay, 0, takenName(path)};
    if (left || (same && error != EEXIST))
        return {Result::No, left ? left : error};
    return {Result::Changed};
}

// Puts the new file `mine`, at `from`, in the place of the one that holds `was`. A released version may save
// between the last look and this without asking for the lock. So the two files change places, and what was replaced
// is looked at afterwards: another content goes back.
Result replace(const QString &path, const QByteArray &from, const QByteArray &to, const struct stat &mine, const QByteArray &was)
{
    int error = swap(from, to);
    if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP) // the file system cannot do that
        return replaceInTurn(path, from, to, mine, was);
    if (error && !isAt(to, mine)) {
        dropUnfinished(from, to);
        return error == ENOENT ? Result{Result::Changed} : Result{Result::No, error};
    }
    const Content replaced = readFile(QFile::decodeName(from), was.size(), false);
    if (replaced.what == Content::Fine && replaced.own && replaced.bytes == was) {
        const Result kept = synced(path);
        drop(from);
        return kept;
    }
    // Whenever what comes out is not what was put there last, somebody saved again: that goes back in turn, so
    // that their newest file is the one that stays.
    struct stat last = mine, next = mine;
    for (int tries = 0; tries < 10 && ::lstat(from.constData(), &next) == 0; ++tries) {
        error = swap(from, to);
        if (error == ENOENT || (!isAt(from, next) && isAt(from, last))) { // or they deleted it meanwhile
            drop(from);
            synced(path);
            return {Result::Changed};
        }
        if (!isAt(from, next))
            last = next;
    }
    // It does not go back. It gets a name that no write takes away.
    const auto what = isAt(to, mine) ? Result::Beside : Result::Changed;
    if (const QString aside = keepAside(from, to, next, &error); !aside.isEmpty())
        return {what, synced(path).error, aside};
    return {what, error, QFile::decodeName(from)};
}
} // namespace

Result finishTaken(const QString &path, bool keep)
{
    const QByteArray taken = QFile::encodeName(takenName(path)), to = QFile::encodeName(path);
    struct stat s;
    if (keep && !gone(to) && ::lstat(taken.constData(), &s) == 0 && regularAndOurs(s) && !isAt(to, s)) {
        int error = 0;
        const QString aside = keepAside(taken, to, s, &error);
        return aside.isEmpty() ? Result{Result::No, error} : Result{Result::Beside, synced(path).error, aside};
    }
    const bool none = gone(taken);
    if (const int error = none ? 0 : putBack(taken, to))
        return error == kForeign ? Result{Result::InTheWay, 0, takenName(path)} : Result{Result::No, error};
    return none ? Result{Result::Yes} : synced(path);
}

Result writeFile(const QString &path, const QByteArray &bytes, const Write &how)
{
    const QString unfinished = unfinishedName(path);
    const QByteArray to = QFile::encodeName(path), from = QFile::encodeName(unfinished);
    if (how.owner && !how.owner->holds()) // the unfinished file there may be another copy's
        return {Result::NotOurs};
    if (const int error = putBack(QFile::encodeName(takenName(path)), to))
        return error == kForeign ? Result{Result::InTheWay, 0, takenName(path)} : Result{Result::No, error};
    if (const int error = dropUnfinished(from, to)) // left by a process that ended half way
        return error == kForeign ? Result{Result::InTheWay, 0, unfinished} : Result{Result::No, error};
    const int fd = ::open(from.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        const Result no{Result::No, errno};
        dropUnfinished(from, to);
        return no;
    }
    struct stat mine;
    int error = writeAll(fd, bytes) && ::fsync(fd) == 0 && ::fstat(fd, &mine) == 0 ? 0 : errno;
    if (::close(fd) != 0 && !error)
        error = errno;
    Result refused{Result::No, error};
    if (!error) {
        // Last, so that as little as possible can happen between a look and the change.
        const Content now = how.was ? readFile(path, how.was->size(), false) : Content{};
        if (how.owner && !how.owner->holds())
            refused = {Result::NotOurs};
        else if (how.was && now.what == Content::Refused && !now.tooLarge) // a link, a folder, another user's
            refused = {Result::InTheWay, 0, path};
        else if (how.was && !now.own && now.what == Content::Fine)
            refused = {Result::InTheWay, 0, path};
        else if (how.was && (now.what != Content::Fine || now.bytes != *how.was))
            refused = {Result::Changed};
        else if (how.was)
            return replace(path, from, to, mine, *how.was);
        else {
            error = moveNew(from, to);
            if (!error || isAt(to, mine)) { // it can work and still say no
                dropUnfinished(from, to); // there only when it got a second name
                return synced(path);
            }
            refused = {error == EEXIST ? Result::Taken : Result::No, error};
        }
    }
    dropUnfinished(from, to);
    return refused;
}

namespace {
// Removes one name in an open folder: `may` looks at what is there first.
template <class May> Removal removeName(int dir, const QString &path, May may)
{
    const QByteArray name = QFile::encodeName(QFileInfo(path).fileName());
    struct stat s;
    const auto look = [&] { return ::fstatat(dir, name.constData(), &s, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno; };
    Removal r;
    r.error = look();
    if (r.error && r.error != ENOENT) // nothing is known about it, so nothing is done
        return r;
    if (!r.error) {
        if (!may(s)) {
            r.what = Result::InTheWay;
            return r;
        }
        if (::unlinkat(dir, name.constData(), 0) != 0) {
            r.error = errno;
            if (look() != ENOENT) // it can work and still say no
                return r;
        }
    }
    r.error = syncFolder(dir);
    r.what = r.error ? Result::Unsure : Result::Yes;
    return r;
}
// The folder that the owner holds, also if another one takes its place at the path from here on.
int openFolder(const QString &path, const std::shared_ptr<Owner> &owner, Removal *r)
{
    const int dir = ::open(folderOf(path).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    r->error = dir < 0 ? errno : 0;
    if (dir < 0 || !owner || owner->holds())
        return dir;
    r->what = Result::NotOurs;
    ::close(dir);
    return -1;
}
} // namespace

Removal removePlain(const QString &path, const std::shared_ptr<Owner> &owner)
{
    Removal r;
    const int dir = openFolder(path, owner, &r);
    if (dir < 0)
        return r;
    r = removeName(dir, path, isPlain);
    ::close(dir);
    return r;
}

namespace {
// Removes the vault's entry in an open folder. A released version may save at any moment without asking for the lock.
// So the entry first gets a name of its own, where no save reaches it, is looked at there, and only then deleted.
Removal takeVault(int dir, const QString &path, const SameVault &same)
{
    const QByteArray name = QFile::encodeName(QFileInfo(path).fileName()), taken = QFile::encodeName(QFileInfo(takenName(path)).fileName());
    struct stat s;
    const auto look = [&](const QByteArray &at) { return ::fstatat(dir, at.constData(), &s, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno; };
    const auto may = [&] { return S_ISLNK(s.st_mode) || regularAndOurs(s); };
    Removal r;
    r.where = path;
    const auto refuse = [&](Result::What what, int error) {
        if (const int left = putBack(taken, name, dir, true)) {
            what = left == kForeign ? Result::InTheWay : Result::No;
            error = left == kForeign ? 0 : left;
            r.where = takenName(path);
        }
        syncFolder(dir);
        r.what = what;
        r.error = error;
        return r;
    };
    if (const int left = putBack(taken, name, dir)) { // from a process that ended half way
        r.what = left == kForeign ? Result::InTheWay : Result::No;
        r.error = left == kForeign ? 0 : left;
        r.where = takenName(path);
        return r;
    }
    r.error = look(name);
    if (r.error && r.error != ENOENT) // nothing is known about it, so nothing is done
        return r;
    if (!r.error) {
        if (!may()) {
            r.what = Result::InTheWay;
            return r;
        }
        const int error = ::renameat(dir, name.constData(), dir, taken.constData()) == 0 ? 0 : errno;
        if (gone(taken, dir) && error != ENOENT)
            return refuse(Result::No, error);
        if (!gone(taken, dir)) { // it can work and still say no
            if (const int unknown = look(taken))
                return refuse(Result::No, unknown);
            if (!may() || (same && !same(readAt(dir, taken, kVaultLimit, true))))
                return refuse(Result::Changed, 0);
            // Kept open, to see whether it still has a name when this one is gone.
            const int fd = S_ISREG(s.st_mode) ? ::openat(dir, taken.constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC) : -1;
            const int kept = ::unlinkat(dir, taken.constData(), 0) == 0 ? 0 : errno;
            struct stat left;
            r.otherName = fd >= 0 && ::fstat(fd, &left) == 0 && left.st_nlink > 0;
            if (fd >= 0)
                ::close(fd);
            if (!gone(taken, dir))
                return refuse(Result::No, kept);
        }
    }
    r.error = syncFolder(dir);
    r.what = r.error ? Result::Unsure : Result::Yes;
    return r;
}
} // namespace

Removal removeVault(const QString &path, const std::shared_ptr<Owner> &owner, const SameVault &same)
{
    Removal r;
    const int dir = openFolder(path, owner, &r);
    if (dir < 0)
        return r;
    const QFileInfo entry(path);
    QString target;
    if (entry.isSymLink()) {
        target = entry.canonicalFilePath(); // "" when its storage is away
        if (target.isEmpty())
            target = entry.symLinkTarget();
    }
    r = takeVault(dir, path, same);
    if (r) {
        const Removal rest = removeName(dir, unfinishedName(path), isPlain); // still there: it is among the copies
        if (rest.what == Result::Unsure) {
            r.what = Result::Unsure;
            r.error = rest.error;
        }
        if (!gone(QFile::encodeName(entry.fileName()), dir)) // saved again since
            r.what = Result::Changed;
        r.target = target;
        const QDir folder = entry.dir();
        for (const QString &name : folder.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
            if (const QString file = folder.filePath(name); file != target && (name.contains(entry.fileName()) || looksLikeVault(file)))
                r.copies << file;
    }
    ::close(dir);
    return r;
}

} // namespace ky
