#include "vault.h"
#include "form.h"
#include "keepjson.h"

#include <QJsonDocument>
#include <QSet>
#include <cerrno>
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

struct Header {
    ScryptParams params;
    QByteArray salt;
    QByteArray sealed;
    QByteArray file;
};

// Everything that can fail before a passcode is involved.
std::optional<Header> readHeader(const Content &c)
{
    if (c.what != Content::Fine)
        return std::nullopt;
    Header h;
    h.file = c.bytes;
    const QJsonObject o = QJsonDocument::fromJson(h.file).object();
    const QJsonObject kdf = o.value(QStringLiteral("kdf")).toObject();
    if (o.value(QStringLiteral("v")).toInt() != 1 || kdf.value(QStringLiteral("alg")).toString() != QLatin1String("scrypt"))
        return std::nullopt;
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

std::optional<Vault> Vault::make(const QString &path, const QString &passcode, const ScryptParams &params,
                                 const QJsonObject &data)
{
    Vault v;
    v.data = data;
    v.m_path = path;
    v.m_params = params;
    v.m_salt = randomBytes(16);
    v.m_key = scrypt(passcode.toUtf8(), v.m_salt, params);
    if (v.m_key.isEmpty())
        return std::nullopt;
    return v;
}

std::optional<Vault> Vault::create(const QString &path, const QString &passcode, const ScryptParams &params,
                                   const QJsonObject &data)
{
    auto v = make(path, passcode, params, data);
    if (!v || !v->save())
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
    const auto h = readHeader(readFile(path, kVaultLimit, true));
    if (!h)
        return std::nullopt;
    Vault v;
    v.m_path = path;
    v.m_params = h->params;
    v.m_salt = h->salt;
    v.m_sealed = h->sealed;
    v.m_file = h->file;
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
    m_plain = *std::move(plain);
    return true;
}

bool Vault::readable(const QString &path) { return readable(readFile(path, kVaultLimit, true)); }

bool Vault::readable(const Content &file) { return readHeader(file).has_value(); }

bool Vault::tooLarge(const QString &path) { return readFile(path, kVaultLimit, true).tooLarge; }

bool Vault::unchanged() const
{
    const Content c = readFile(m_path, m_file.size(), true);
    return c.what == Content::Fine && c.bytes == m_file;
}

bool Vault::known() const
{
    return fits(data, vaultForm()) && fits(QJsonDocument::fromJson(m_file).object(), vaultHeaderForm());
}

Result Vault::save(const std::shared_ptr<Owner> &owner)
{
    QByteArray plain = keepJson(data, m_plain);
    QJsonObject o = QJsonDocument::fromJson(m_file).object();
    if (m_file.isEmpty())
        o = {{QStringLiteral("v"), 1},
             {QStringLiteral("kdf"), QJsonObject{{QStringLiteral("alg"), QStringLiteral("scrypt")},
                                                 {QStringLiteral("n"), double(m_params.n)},
                                                 {QStringLiteral("r"), int(m_params.r)},
                                                 {QStringLiteral("p"), int(m_params.p)},
                                                 {QStringLiteral("salt"), QString::fromLatin1(m_salt.toBase64())}}}};
    o.insert(QStringLiteral("data"), QString::fromLatin1(aesGcmSeal(m_key, kAad, plain).toBase64()));
    const QByteArray file = keepJson(o, m_file);
    // Never write what the next start would refuse to read.
    const Result result = file.size() > kVaultLimit ? Result{Result::No, EFBIG}
                                                    : writeFile(m_path, file, {owner, m_file.isEmpty() ? nullptr : &m_file});
    if (result) {
        m_file = file;
        m_plain.swap(plain);
    }
    plain.fill(0);
    return result;
}

void Vault::clearKey()
{
    m_key.fill(0);
    m_key.clear();
    m_plain.fill(0);
    m_plain.clear();
    data = {};
}

} // namespace ky
