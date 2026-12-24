#include "vault.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSet>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ky {
namespace {

const QByteArray kAad = QByteArrayLiteral("kyauth-linux-vault-v1");

bool isRun(const QString &pin)
{
    int up = 0, down = 0, same = 0;
    for (int i = 1; i < pin.size(); ++i) {
        const int d = pin.at(i).unicode() - pin.at(i - 1).unicode();
        up += d == 1;
        down += d == -1;
        same += d == 0;
    }
    const int n = pin.size() - 1;
    return up == n || down == n || same == n;
}

// A rename or removal is on the disk only once its folder is. Without that, pulling the battery could
// bring back an erased vault or forget a wrong passcode. There is nothing to report: the change is
// already what every reader sees, so a caller told "failed" would undo in memory what the file holds.
void syncFolderOf(const QString &path)
{
    const int fd = ::open(QFile::encodeName(QFileInfo(path).path()).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return;
    ::fsync(fd);
    ::close(fd);
}

struct Header {
    ScryptParams params;
    QByteArray salt;
    QByteArray sealed;
};

// Everything that can fail before a passcode is involved.
std::optional<Header> readHeader(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    if (o.value(QStringLiteral("v")).toInt() != 1)
        return std::nullopt;
    const QJsonObject kdf = o.value(QStringLiteral("kdf")).toObject();
    Header h;
    h.params.n = quint64(kdf.value(QStringLiteral("n")).toDouble());
    h.params.r = quint32(kdf.value(QStringLiteral("r")).toInt());
    h.params.p = quint32(kdf.value(QStringLiteral("p")).toInt());
    h.salt = QByteArray::fromBase64(kdf.value(QStringLiteral("salt")).toString().toLatin1());
    // Bound the work a tampered file can demand, and refuse what scrypt always refuses: an N that
    // is not a power of two, or N >= 2^(16r).
    if (h.params.n < 2 || h.params.n > (1u << 18) || (h.params.n & (h.params.n - 1)) != 0 || h.params.r < 1 || h.params.r > 8
        || (h.params.r < 4 && h.params.n >= (quint64(1) << (16 * h.params.r)))
        || h.params.p != 1 || h.salt.size() != 16)
        return std::nullopt;
    h.sealed = QByteArray::fromBase64(o.value(QStringLiteral("data")).toString().toLatin1());
    if (h.sealed.size() < 12 + 16)
        return std::nullopt;
    return h;
}

} // namespace

QString passcodeProblem(const QString &passcode)
{
    static const QSet<QString> common{
        QStringLiteral("123123"), QStringLiteral("112233"), QStringLiteral("121212"),
        QStringLiteral("696969"), QStringLiteral("11223344"), QStringLiteral("12341234"),
        QStringLiteral("123321"), QStringLiteral("159753"), QStringLiteral("147258"),
        QStringLiteral("102030"), QStringLiteral("101010"), QStringLiteral("131313")};
    if (passcode.size() < 6)
        return QStringLiteral("Use at least 6 characters.");
    if (passcode.size() > 128)
        return QStringLiteral("Use at most 128 characters.");
    bool digitsOnly = true;
    for (QChar c : passcode)
        digitsOnly = digitsOnly && c.isDigit();
    if (digitsOnly && (common.contains(passcode) || isRun(passcode)))
        return QStringLiteral("This PIN is too easy to guess.");
    return {};
}

int retryDelaySeconds(int failures)
{
    static const int delays[] = {0, 0, 5, 30, 300};
    return failures < 0 ? 0 : delays[qMin(failures, 4)];
}

std::optional<Vault> Vault::create(const QString &path, const QString &passcode, const ScryptParams &params,
                                   const QJsonObject &data)
{
    Vault v;
    v.data = data;
    v.m_path = path;
    v.m_params = params;
    v.m_salt = randomBytes(16);
    v.m_key = scrypt(passcode.toUtf8(), v.m_salt, params);
    if (v.m_key.isEmpty() || !v.save())
        return std::nullopt;
    return v;
}

std::optional<Vault> Vault::open(const QString &path, const QString &passcode)
{
    auto v = derive(path, passcode);
    if (!v || !v->unseal())
        return std::nullopt;
    return v;
}

std::optional<Vault> Vault::derive(const QString &path, const QString &passcode)
{
    const auto h = readHeader(path);
    if (!h)
        return std::nullopt;
    Vault v;
    v.m_path = path;
    v.m_params = h->params;
    v.m_salt = h->salt;
    v.m_sealed = h->sealed;
    v.m_key = scrypt(passcode.toUtf8(), v.m_salt, v.m_params);
    if (v.m_key.isEmpty())
        return std::nullopt;
    return v;
}

bool Vault::unseal()
{
    auto plain = aesGcmOpen(m_key, kAad, std::exchange(m_sealed, {}));
    if (!plain)
        return false;
    data = QJsonDocument::fromJson(*plain).object();
    plain->fill(0);
    return true;
}

bool Vault::readable(const QString &path) { return readHeader(path).has_value(); }

bool Vault::save() const
{
    QByteArray plain = QJsonDocument(data).toJson(QJsonDocument::Compact);
    const QByteArray sealed = aesGcmSeal(m_key, kAad, plain);
    plain.fill(0);
    const QJsonObject o{
        {QStringLiteral("v"), 1},
        {QStringLiteral("kdf"), QJsonObject{{QStringLiteral("alg"), QStringLiteral("scrypt")},
                                            {QStringLiteral("n"), double(m_params.n)},
                                            {QStringLiteral("r"), int(m_params.r)},
                                            {QStringLiteral("p"), int(m_params.p)},
                                            {QStringLiteral("salt"), QString::fromLatin1(m_salt.toBase64())}}},
        {QStringLiteral("data"), QString::fromLatin1(sealed.toBase64())}};
    return writeFileAtomic(m_path, QJsonDocument(o).toJson(QJsonDocument::Compact));
}

void Vault::clearKey()
{
    m_key.fill(0);
    m_key.clear();
    data = {};
}

bool writeFileAtomic(const QString &path, const QByteArray &bytes)
{
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (f.write(bytes) != bytes.size() || !f.commit())
        return false;
    syncFolderOf(path);
    return true;
}

bool ownFolder(const QString &folder)
{
    // A lock the kernel drops with the process. QLockFile also believes the process ID in the file, and
    // in a sandbox the next start can have the same one: after a crash the app would call itself running.
    for (;;) {
        const int fd = ::open(QFile::encodeName(folder + QStringLiteral("/kyauth.lock")).constData(),
                              O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        struct stat s;
        if (fd < 0)
            return false;
        if ((::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) || ::fstat(fd, &s) != 0) {
            ::close(fd);
            return false;
        }
        if (s.st_nlink > 0)
            return true; // stays open until the process ends
        ::close(fd); // an older version removed the file as it quit
    }
}

bool removeFile(const QString &path)
{
    const QString target = QFileInfo(path).canonicalFilePath(); // "" when missing
    if (!target.isEmpty() && QFile::remove(target))
        syncFolderOf(target);
    QFile::remove(path);
    syncFolderOf(path);
    const QFileInfo left(path);
    return !left.exists() && !left.isSymLink();
}

} // namespace ky
