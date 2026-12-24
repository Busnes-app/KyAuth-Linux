#include "disk.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ky {
namespace {

QByteArray folderOf(const QString &path) { return QFile::encodeName(QFileInfo(path).path()); }

QByteArray unfinished(const QByteArray &path) { return path + ".kyauth-new"; }

bool sameFile(const struct stat &a, const struct stat &b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

bool gone(const QByteArray &path)
{
    struct stat s;
    return ::lstat(path.constData(), &s) != 0 && errno == ENOENT;
}

// 0, or why the disk did not confirm what changed in a folder. A new name or a removal is only certain then.
int syncFolder(const QByteArray &folder)
{
    const int fd = ::open(folder.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return errno;
    int error = ::fsync(fd) == 0 ? 0 : errno;
    // Some file systems cannot sync a folder at all. That is no fault of the disk: ask for all of it.
    if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP)
        error = ::syncfs(fd) == 0 ? 0 : errno;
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

// Regular, this user's, and in the vault's format, of any version.
bool isOwnVault(const QByteArray &path)
{
    const int fd = ::open(path.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat s;
    QFile f;
    bool yes = ::fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && s.st_uid == ::geteuid()
        && f.open(fd, QIODevice::ReadOnly);
    if (yes) {
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        yes = o.value(QStringLiteral("v")).toInt() >= 1 && o.value(QStringLiteral("kdf")).isObject()
            && o.value(QStringLiteral("data")).isString();
    }
    f.close();
    ::close(fd);
    return yes;
}

} // namespace

// ---- One copy per folder --------------------------------------------------------------------

Owner::Owner(const QString &folder) : m_folder(QFile::encodeName(folder))
{
    m_dir = ::open(m_folder.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    m_error = m_dir < 0 ? errno : 0;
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
        o->m_state = o->lockReleased();
    return o;
}

Owner::State Owner::lockReleased()
{
    const State state = lock("/kyauth.lock", &m_released);
    if (state != Held)
        return state;
    // What QLockFile writes, so that a released version need not wait 30 seconds after this process was killed.
    const QByteArray says = QByteArray::number(QCoreApplication::applicationPid()) + '\n'
        + QFileInfo(QStringLiteral("/proc/self/exe")).symLinkTarget().section(QLatin1Char('/'), -1).toUtf8() + '\n'
        + QSysInfo::machineHostName().toUtf8() + '\n' + QSysInfo::machineUniqueId() + '\n' + QSysInfo::bootUniqueId() + '\n';
    if (::ftruncate(m_released, 0) != 0 || ::pwrite(m_released, says.constData(), size_t(says.size()), 0) < 0)
        qWarning("The lock file could not be filled in.");
    return Held;
}

Owner::State Owner::lock(const char *name, int *fd)
{
    const QByteArray path = m_folder + name;
    for (int tries = 0; tries < 100; ++tries) {
        *fd = ::open(path.constData(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (*fd < 0) {
            m_error = errno;
            return Failed;
        }
        if (::flock(*fd, LOCK_EX | LOCK_NB) != 0) {
            m_error = errno; // no lock, for whatever reason, is no permission to go on
            ::close(*fd);
            *fd = -1;
            return m_error == EWOULDBLOCK ? Running : Failed;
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
    return fd >= 0 && ::fstat(fd, &mine) == 0 && ::stat(path.constData(), &there) == 0 && sameFile(mine, there);
}

bool Owner::holds()
{
    if (m_state != Held || !same(m_folder, m_dir))
        return false;
    if (!m_locks)
        return true;
    if (!same(m_folder + "/owner.lock", m_mine)) {
        if (m_mine >= 0)
            ::close(m_mine);
        if (lock("/owner.lock", &m_mine) != Held)
            return false;
    }
    if (!same(m_folder + "/kyauth.lock", m_released)) {
        if (m_released >= 0)
            ::close(m_released);
        if (lockReleased() != Held)
            return false;
    }
    return true;
}

Owner::~Owner()
{
    // As QLockFile does, so that a released version can start at once. Deleted while still locked, so it is
    // nobody else's yet.
    if (m_locks && same(m_folder, m_dir) && same(m_folder + "/kyauth.lock", m_released))
        ::unlink((m_folder + "/kyauth.lock").constData());
    for (const int fd : {m_released, m_mine, m_dir})
        if (fd >= 0)
            ::close(fd);
}

// ---- Files ----------------------------------------------------------------------------------

Result writeFile(const QString &path, const QByteArray &bytes, const Write &how)
{
    QByteArray to = QFile::encodeName(path);
    const QFileInfo there(path);
    if (how.expected && there.isSymLink()) {
        to = QFile::encodeName(there.canonicalFilePath());
        if (to.isEmpty())
            return {Result::No, ENOENT};
    }
    if (how.owner && !how.owner->holds()) // the unfinished file there may be another copy's
        return {Result::NotOurs, 0};
    const QByteArray from = unfinished(to);
    ::unlink(from.constData()); // left by a process that ended half way
    const int fd = ::open(from.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        const Result no{Result::No, errno};
        ::unlink(from.constData());
        return no;
    }
    struct stat mine;
    int error = writeAll(fd, bytes) && ::fsync(fd) == 0 && ::fstat(fd, &mine) == 0 ? 0 : errno;
    if (::close(fd) != 0 && !error)
        error = errno;
    Result refused{Result::No, error};
    if (!error) {
        // Last, so that as little as possible can happen between a look and the change.
        QFile now(QFile::decodeName(to));
        if (how.owner && !how.owner->holds())
            refused = {Result::NotOurs, 0};
        else if (how.expected && (!now.open(QIODevice::ReadOnly) || now.readAll() != *how.expected))
            refused = {Result::Changed, 0};
        else {
            error = how.fresh ? moveNew(from, to) : ::rename(from.constData(), to.constData()) == 0 ? 0 : errno;
            struct stat s;
            if (!error || (::lstat(to.constData(), &s) == 0 && sameFile(s, mine))) { // it can work and still say no
                ::unlink(from.constData()); // there only when it got a second name
                error = syncFolder(folderOf(QFile::decodeName(to)));
                return {error ? Result::Unsure : Result::Yes, error};
            }
            refused = {error == EEXIST ? Result::Taken : Result::No, error};
        }
    }
    ::unlink(from.constData());
    return refused;
}

Removal removeEntry(const QString &path)
{
    const QByteArray entry = QFile::encodeName(path);
    Removal r;
    if (::unlink(entry.constData()) != 0)
        r.error = errno;
    if (!gone(entry)) // it can work and still say no
        return r;
    r.error = syncFolder(folderOf(path));
    r.what = r.error ? Result::Unsure : Result::Yes;
    return r;
}

Removal removeVault(const QString &path)
{
    // A link's target goes first: ending here leaves a link that says there was a vault.
    const QFileInfo entry(path);
    QString left;
    int doubt = 0;
    QStringList leftovers;
    if (entry.isSymLink()) {
        const QString target = entry.canonicalFilePath(); // "" when its storage is away
        left = target.isEmpty() ? entry.symLinkTarget() : target;
        if (!target.isEmpty() && isOwnVault(QFile::encodeName(target))) {
            const Removal r = removeEntry(target);
            if (r.what != Result::No)
                left.clear();
            doubt = r.what == Result::Unsure ? r.error : 0;
            leftovers << QFile::decodeName(unfinished(QFile::encodeName(target)));
        }
    }
    Removal r = removeEntry(path);
    r.left = left;
    if (r.what == Result::No)
        return r;
    // Copies that a process ending half way left behind: this version's, and QSaveFile's six random letters.
    // Any other name was chosen by a person, who hears of it.
    const QDir folder = entry.dir();
    for (const QString &name : folder.entryList({entry.fileName() + QStringLiteral("?*")}, QDir::Files | QDir::System | QDir::Hidden)) {
        const QString end = name.mid(entry.fileName().size());
        const bool random = end.size() == 7 && end.startsWith(QLatin1Char('.')) && end != end.toLower() && end != end.toUpper();
        if (random || end == QLatin1String(".kyauth-new"))
            leftovers << folder.filePath(name);
        else if (r.left.isEmpty() && isOwnVault(QFile::encodeName(folder.filePath(name))))
            r.left = folder.filePath(name);
    }
    for (const QString &name : leftovers) {
        const Removal copy = removeEntry(name);
        if (copy.what == Result::No)
            r.left = name;
        else if (!doubt)
            doubt = copy.error;
    }
    if (doubt && r.what == Result::Yes) {
        r.what = Result::Unsure;
        r.error = doubt;
    }
    return r;
}

} // namespace ky
