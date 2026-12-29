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

bool gone(const QByteArray &path)
{
    struct stat s;
    return ::lstat(path.constData(), &s) != 0 && errno == ENOENT;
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
int moveNew(const QByteArray &from, const QByteArray &to)
{
    if (::renameat2(AT_FDCWD, from.constData(), AT_FDCWD, to.constData(), RENAME_NOREPLACE) == 0)
        return 0;
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP)
        return errno;
    // The file system cannot do that. A second name for the file refuses an existing one as well.
    return ::link(from.constData(), to.constData()) == 0 ? 0 : errno;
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

Content readFile(const QString &path, qint64 limit, bool follow)
{
    const QByteArray name = QFile::encodeName(path);
    Content c;
    const int fd = ::open(name.constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
    if (fd < 0) {
        c.what = errno == ENOENT && gone(name) ? Content::Missing : Content::Refused;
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

// Puts the new file `mine`, at `from`, in the place of the one that holds `was`. A released version may save
// between the last look and this without asking for the lock. So the two files change places, and what was replaced
// is looked at afterwards: another content goes back.
Result replace(const QString &path, const QByteArray &from, const QByteArray &to, const struct stat &mine, const QByteArray &was)
{
    int error = swap(from, to);
    if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP) { // the file system cannot do that
        error = ::rename(from.constData(), to.constData()) == 0 ? 0 : errno;
        if (!error || isAt(to, mine)) // it can work and still say no
            return synced(path);
        dropUnfinished(from, to);
        return {Result::No, error};
    }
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
    for (int n = 1; n < 100; ++n) {
        const QByteArray aside = to + ".other-copy" + (n > 1 ? "-" + QByteArray::number(n) : QByteArray());
        error = moveNew(from, aside);
        if (error == EEXIST && !isAt(aside, next))
            continue;
        if (!isAt(aside, next))
            break;
        drop(from); // there only when it got a second name
        return {what, synced(path).error, QFile::decodeName(aside)};
    }
    return {what, error, QFile::decodeName(from)};
}
} // namespace

Result writeFile(const QString &path, const QByteArray &bytes, const Write &how)
{
    const QString unfinished = unfinishedName(path);
    const QByteArray to = QFile::encodeName(path), from = QFile::encodeName(unfinished);
    if (how.owner && !how.owner->holds()) // the unfinished file there may be another copy's
        return {Result::NotOurs};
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

Removal removeVault(const QString &path, const std::shared_ptr<Owner> &owner)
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
    // Kept open, to see whether it still has a name when this one is gone.
    const int fd = target.isEmpty() ? ::open(QFile::encodeName(path).constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC) : -1;
    r = removeName(dir, path, [](const struct stat &s) { return S_ISLNK(s.st_mode) || regularAndOurs(s); });
    if (r) {
        const Removal rest = removeName(dir, unfinishedName(path), isPlain); // still there: it is among the copies
        if (rest.what == Result::Unsure) {
            r.what = Result::Unsure;
            r.error = rest.error;
        }
        r.target = target;
        struct stat s;
        r.otherName = fd >= 0 && ::fstat(fd, &s) == 0 && s.st_nlink > 0;
        const QDir folder = entry.dir();
        for (const QString &name : folder.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
            if (const QString file = folder.filePath(name); file != target && (name.contains(entry.fileName()) || looksLikeVault(file)))
                r.copies << file;
    }
    if (fd >= 0)
        ::close(fd);
    ::close(dir);
    return r;
}

} // namespace ky
