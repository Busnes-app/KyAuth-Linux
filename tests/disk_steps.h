// Lets a test spoil one disk step of src/core/disk.cpp. CMake links a test that includes this with
// -Wl,--wrap for each call below, so only this program's own code is affected, not Qt, and the app has no
// hook for it.
#pragma once

#include <QByteArrayList>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <sys/types.h>

namespace steps {
enum How {
    Before, // the step fails and does nothing
    After,  // the step works and says that it failed
    Ends,   // nothing reaches the disk from here on: the process ended, or the disk stays bad
};
inline int at = -1; // which step, counted from 0; -1 spoils none
inline How how = Before;
inline int error = EIO;
inline int count = 0;
inline QByteArray only; // spoils every step of this name instead
inline QByteArrayList seen;
inline QByteArrayList without; // what this file system cannot do at all; healthy() leaves it
inline std::function<void(const QByteArray &)> meanwhile; // what another program does just before a step

inline void healthy()
{
    at = -1;
    how = Before;
    error = EIO;
    only.clear();
    count = 0;
    seen.clear();
    meanwhile = nullptr;
}
inline void spoil(int step, How h)
{
    healthy();
    at = step;
    how = h;
}
inline bool reached() { return count > at; }

template <class Call> auto step(const char *name, Call call) -> decltype(call())
{
    const int i = count++;
    seen << name;
    if (meanwhile)
        meanwhile(name);
    if (without.contains(name)) {
        errno = EINVAL;
        return -1;
    }
    const bool mine = only.isEmpty() ? at >= 0 && (how == Ends ? i >= at : i == at) : only == name;
    if (!mine)
        return call();
    if (how == After)
        call();
    errno = error;
    return -1;
}
} // namespace steps

extern "C" {
int __real_open(const char *path, int flags, ...);
ssize_t __real_write(int fd, const void *data, size_t size);
int __real_fsync(int fd);
int __real_syncfs(int fd);
int __real_renameat(int fromDir, const char *from, int toDir, const char *to);
int __real_renameat2(int fromDir, const char *from, int toDir, const char *to, unsigned flags);
int __real_linkat(int fromDir, const char *from, int toDir, const char *to, int flags);
int __real_unlink(const char *path);
int __real_unlinkat(int dir, const char *name, int flags);
int __real_flock(int fd, int operation);
int __real_fstatat(int dir, const char *name, struct stat *s, int flags);
int __real_mkdirat(int dir, const char *name, mode_t mode);

inline __attribute__((used)) int __wrap_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    if (!(flags & (O_CREAT | O_DIRECTORY)))
        return __real_open(path, flags); // reading
    return steps::step(flags & O_CREAT ? "create" : "open the folder", [=] { return __real_open(path, flags, mode); });
}
inline __attribute__((used)) ssize_t __wrap_write(int fd, const void *data, size_t size)
{
    return steps::step("write", [=] { return __real_write(fd, data, size); });
}
inline __attribute__((used)) int __wrap_fsync(int fd)
{
    struct stat s;
    const bool folder = ::fstat(fd, &s) == 0 && S_ISDIR(s.st_mode);
    return steps::step(folder ? "sync the folder" : "sync", [=] { return __real_fsync(fd); });
}
inline __attribute__((used)) int __wrap_syncfs(int fd)
{
    return steps::step("sync everything", [=] { return __real_syncfs(fd); });
}
inline __attribute__((used)) int __wrap_renameat(int fromDir, const char *from, int toDir, const char *to)
{
    return steps::step("take", [=] { return __real_renameat(fromDir, from, toDir, to); });
}
inline __attribute__((used)) int __wrap_renameat2(int fromDir, const char *from, int toDir, const char *to, unsigned flags)
{
    return steps::step(flags & RENAME_EXCHANGE ? "swap" : "rename new", [=] { return __real_renameat2(fromDir, from, toDir, to, flags); });
}
inline __attribute__((used)) int __wrap_linkat(int fromDir, const char *from, int toDir, const char *to, int flags)
{
    return steps::step("link", [=] { return __real_linkat(fromDir, from, toDir, to, flags); });
}
inline __attribute__((used)) int __wrap_unlink(const char *path)
{
    return steps::step("delete", [=] { return __real_unlink(path); });
}
inline __attribute__((used)) int __wrap_unlinkat(int dir, const char *name, int flags)
{
    return steps::step("delete", [=] { return __real_unlinkat(dir, name, flags); });
}
inline __attribute__((used)) int __wrap_flock(int fd, int operation)
{
    return steps::step("lock", [=] { return __real_flock(fd, operation); });
}
inline __attribute__((used)) int __wrap_fstatat(int dir, const char *name, struct stat *s, int flags)
{
    return steps::step("look", [=] { return __real_fstatat(dir, name, s, flags); });
}
inline __attribute__((used)) int __wrap_mkdirat(int dir, const char *name, mode_t mode)
{
    return steps::step("make a folder", [=] { return __real_mkdirat(dir, name, mode); });
}
}
