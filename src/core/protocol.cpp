#include "protocol.h"
#include "crypto.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QMessageAuthenticationCode>
#include <QRegularExpression>
#include <QStringList>
#include <QUrl>
#include <QUrlQuery>

#include <cmath>
#include <openssl/crypto.h>

namespace ky {
namespace {

int effectivePort(const QUrl &u) { return u.port(u.scheme() == QLatin1String("https") ? 443 : 80); }

bool sameOrigin(const QUrl &a, const QUrl &b)
{
    return a.scheme().compare(b.scheme(), Qt::CaseInsensitive) == 0
        && a.host().compare(b.host(), Qt::CaseInsensitive) == 0 && effectivePort(a) == effectivePort(b);
}

// https, a host, no userinfo/query/fragment.
bool acceptableHttps(const QUrl &u)
{
    return u.isValid() && u.scheme() == QLatin1String("https") && !u.host().isEmpty()
        && u.userInfo().isEmpty() && !u.hasQuery() && !u.hasFragment() && effectivePort(u) > 0;
}

QString field(const QJsonObject &o, const char *key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isString() ? v.toString().trimmed() : QString();
}

// Text from a code, for one line on screen: no line breaks, no invisible or direction-changing characters.
QString displayName(const QString &raw)
{
    QString s;
    for (const QChar c : raw.simplified())
        if (c.category() != QChar::Other_Control && c.category() != QChar::Other_Format)
            s += c;
    s = s.trimmed();
    return s.size() > 100 ? s.left(99) + QChar(0x2026) : s;
}

// Shown and signed as it is, so it has to look like what it is.
bool acceptableUserId(const QString &id)
{
    static const QRegularExpression visibleAscii(QStringLiteral("\\A[!-~]{1,128}\\z"));
    return visibleAscii.match(id).hasMatch();
}

std::optional<QByteArray> joinFields(const QStringList &fields)
{
    for (const QString &f : fields)
        if (f.contains(QLatin1Char('|')))
            return std::nullopt;
    return fields.join(QLatin1Char('|')).toUtf8();
}

} // namespace

QString normalizeServerUrl(const QString &url)
{
    const QUrl u(url.trimmed());
    if (!acceptableHttps(u))
        return {};
    QString s = u.toString(QUrl::FullyEncoded);
    while (s.endsWith(QLatin1Char('/')))
        s.chop(1);
    return s;
}

QString originOf(const QString &url)
{
    const QUrl u(url.trimmed(), QUrl::StrictMode);
    const QString scheme = u.scheme().toLower();
    if (!u.isValid() || u.host().isEmpty() || (scheme != QLatin1String("https") && scheme != QLatin1String("http")))
        return {};
    QString host = u.host().toLower();
    if (host.contains(QLatin1Char(':')))
        host = QLatin1Char('[') + host + QLatin1Char(']');
    const int defaultPort = scheme == QLatin1String("https") ? 443 : 80;
    const int port = u.port(defaultPort);
    return scheme + QStringLiteral("://") + host
         + (port == defaultPort ? QString() : QLatin1Char(':') + QString::number(port));
}

std::optional<PairingRequest> parsePairing(const QString &text, qint64 nowSeconds, QString *error)
{
    const QString t = text.trimmed();
    PairingRequest r;
    qint64 expiresAt = 0;
    QString server, registration;
    if (t.startsWith(QLatin1Char('{'))) {
        const QJsonObject o = QJsonDocument::fromJson(t.toUtf8()).object();
        static const QStringList types{QStringLiteral("kyidentity_device_pairing"),
                                       QStringLiteral("kysignon_device_pairing"),
                                       QStringLiteral("kypost_device_pairing")};
        if (!types.contains(field(o, "type"))) {
            *error = QStringLiteral("This is not a pairing code.");
            return std::nullopt;
        }
        server = field(o, "serverUrl");
        registration = field(o, "registrationUrl");
        r.pairingToken = field(o, "pairingToken");
        r.pinCode = field(o, "pinCode");
        r.userId = field(o, "userId");
        r.username = field(o, "username");
        // A JSON number is a double; converting one outside qint64 (1e300) is undefined
        // behaviour. Anything beyond 2^53 is no real expiry time either.
        const double exp = o.value(QStringLiteral("expiresAt")).toDouble();
        if (!(std::fabs(exp) < 9007199254740992.0)) {
            *error = QStringLiteral("The pairing code's expiry time is not valid.");
            return std::nullopt;
        }
        expiresAt = qint64(exp);
    } else {
        const QUrl u(t);
        static const QStringList schemes{QStringLiteral("kyidentity"), QStringLiteral("kysignon"),
                                         QStringLiteral("kypost")};
        if (!schemes.contains(u.scheme().toLower()) || u.host() != QLatin1String("native-pair")) {
            *error = QStringLiteral("This is not a pairing code.");
            return std::nullopt;
        }
        const QUrlQuery q(u);
        auto get = [&q](const char *k) {
            return q.queryItemValue(QLatin1String(k), QUrl::FullyDecoded).trimmed();
        };
        server = get("srv");
        registration = get("reg");
        r.pairingToken = get("pt");
        r.pinCode = get("pin");
        r.userId = get("sub").isEmpty() ? get("uid") : get("sub");
        r.username = get("user").isEmpty() ? get("username") : get("user");
        expiresAt = get("exp").toLongLong();
    }

    r.serverUrl = normalizeServerUrl(server);
    if (r.serverUrl.isEmpty()) {
        *error = QStringLiteral("The server address must be https.");
        return std::nullopt;
    }
    if (registration.isEmpty()) {
        r.registrationUrl = r.serverUrl + QStringLiteral("/api/notifications/native/register");
    } else {
        const QUrl reg(registration);
        if (!acceptableHttps(reg) || !sameOrigin(reg, QUrl(r.serverUrl))) {
            *error = QStringLiteral("The registration address is not on the server.");
            return std::nullopt;
        }
        r.registrationUrl = reg.toString(QUrl::FullyEncoded);
    }
    r.username = displayName(r.username);
    if (r.userId.isEmpty() || (r.pairingToken.isEmpty() && r.pinCode.isEmpty())) {
        *error = QStringLiteral("The pairing code is incomplete.");
        return std::nullopt;
    }
    if (!acceptableUserId(r.userId)) {
        *error = QStringLiteral("The pairing code's user ID is not valid.");
        return std::nullopt;
    }
    if (expiresAt != 0 && expiresAt <= nowSeconds) {
        *error = QStringLiteral("The pairing code has expired. Make a new one.");
        return std::nullopt;
    }
    return r;
}

QJsonObject registrationBody(const PairingRequest &req, const QString &deviceName,
                             const QString &deviceIdentifier, const QByteArray &spki,
                             const PushCredential &push)
{
    QJsonObject o{{QStringLiteral("deviceName"), deviceName},
                  {QStringLiteral("deviceIdentifier"), deviceIdentifier},
                  {QStringLiteral("platform"), QStringLiteral("linux")},
                  {QStringLiteral("publicKey"), QString::fromLatin1(spki.toBase64())},
                  {QStringLiteral("pushToken"), push.token},
                  {QStringLiteral("pushTransport"), push.transport},
                  {QStringLiteral("pushP256dh"), push.p256dh},
                  {QStringLiteral("pushAuth"), push.auth}};
    if (req.pairingToken.isEmpty())
        o.insert(QStringLiteral("pinCode"), req.pinCode);
    o.insert(QStringLiteral("userId"), req.userId);
    return o;
}

QByteArray pairingKey(const QString &pairingToken)
{
    return QMessageAuthenticationCode::hash("kyidentity-pair-key/1", pairingToken.toUtf8(), QCryptographicHash::Sha256);
}

QByteArray pairingProof(const QByteArray &key, const QString &origin, const QByteArray &body)
{
    return b64url(QMessageAuthenticationCode::hash("kyidentity-pair/1\n" + origin.toUtf8() + '\n' + body, key,
                                                   QCryptographicHash::Sha256));
}

QByteArray pairingReplyProof(const QByteArray &key, const QString &origin, const QByteArray &requestBody,
                             const QByteArray &responseBody)
{
    const QByteArray reqHash = b64url(QCryptographicHash::hash(requestBody, QCryptographicHash::Sha256));
    return b64url(QMessageAuthenticationCode::hash("kyidentity-pair-reply/1\n" + origin.toUtf8() + '\n' + reqHash
                                                       + '\n' + responseBody,
                                                   key, QCryptographicHash::Sha256));
}

bool pairingReplyVerified(const QByteArray &key, const QString &origin, const QByteArray &requestBody,
                          const QByteArray &responseBody, const QByteArray &header)
{
    const QByteArray want = pairingReplyProof(key, origin, requestBody, responseBody);
    return header.size() == want.size() && CRYPTO_memcmp(header.constData(), want.constData(), size_t(want.size())) == 0;
}

QString shownOrigin(const QString &url)
{
    const QUrl u(originOf(url));
    if (u.host().isEmpty())
        return {};
    // Encoded: a look-alike international name shows as xn--.
    const QString s = u.toString(QUrl::FullyEncoded);
    const int scheme = int(u.scheme().size()) + 3, kept = 110;
    return s.size() - scheme <= kept ? s : s.left(scheme) + QChar(0x2026) + s.right(kept);
}

std::optional<QString> parseRegistration(int status, const QByteArray &body, const QString &userId, QString *error)
{
    const QJsonObject o = QJsonDocument::fromJson(body).object();
    const QString deviceId = field(o, "deviceId");
    if (status < 200 || status > 299 || !o.value(QStringLiteral("success")).toBool() || deviceId.isEmpty()) {
        *error = serverError(status, body);
        return std::nullopt;
    }
    // The reply must say whose device this is: without that nothing shows it is the confirmed account.
    const QJsonValue paired = o.value(QStringLiteral("device")).toObject().value(QStringLiteral("userId"));
    if (!paired.isString() || userId.isEmpty() || paired.toString() != userId) {
        *error = QStringLiteral("The server did not confirm the account in the pairing code.");
        return std::nullopt;
    }
    return deviceId;
}

std::optional<Challenge> parseChallenge(const QByteArray &json, const QString &deviceId,
                                        const QString &userId, qint64 nowMs)
{
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isObject() || deviceId.isEmpty() || userId.isEmpty())
        return std::nullopt;
    const QJsonObject o = doc.object();
    // All that docs/push-contract.md names. `username` comes from newer servers and is not used here.
    static const QStringList known{QStringLiteral("type"), QStringLiteral("title"), QStringLiteral("body"),
                                   QStringLiteral("challengeId"), QStringLiteral("deviceId"), QStringLiteral("deviceUserId"),
                                   QStringLiteral("purpose"), QStringLiteral("expiresAtEpochMs"),
                                   QStringLiteral("devicePlatform"), QStringLiteral("username")};
    for (auto it = o.begin(); it != o.end(); ++it)
        if (!known.contains(it.key()) || !it.value().isString())
            return std::nullopt;

    Challenge c;
    c.challengeId = field(o, "challengeId");
    c.purpose = field(o, "purpose");
    c.title = field(o, "title");
    c.body = field(o, "body");
    bool ok = false;
    c.expiresAtMs = field(o, "expiresAtEpochMs").toLongLong(&ok);
    if (field(o, "type") != QLatin1String("mfa_challenge") || field(o, "deviceId") != deviceId
        || field(o, "deviceUserId") != userId || c.challengeId.isEmpty()
        || (c.purpose != QLatin1String("login") && c.purpose != QLatin1String("step_up"))
        || !ok || c.expiresAtMs <= nowMs || c.expiresAtMs > nowMs + 600000)
        return std::nullopt;
    return c;
}

std::optional<QByteArray> pushResponseMessage(const QString &origin, const QString &userId,
                                              const QString &deviceId, const Challenge &c,
                                              bool approve, const QString &digits)
{
    if (origin.isEmpty() || userId.isEmpty() || deviceId.isEmpty() || c.challengeId.isEmpty()
        || (c.purpose != QLatin1String("login") && c.purpose != QLatin1String("step_up")))
        return std::nullopt;
    return joinFields({QStringLiteral("kyidentity-push-v2"), origin, userId, deviceId, c.challengeId,
                       c.purpose, QString::number(c.expiresAtMs),
                       approve ? QStringLiteral("approve") : QStringLiteral("deny"),
                       approve ? digits : QString()});
}

std::optional<QByteArray> pushTokenMessage(const QString &origin, const QString &deviceId,
                                           qint64 issuedAtMs, const PushCredential &push)
{
    if (origin.isEmpty() || deviceId.isEmpty() || push.token.isEmpty())
        return std::nullopt;
    const QString tokenHash = QString::fromLatin1(
        QCryptographicHash::hash(push.token.toUtf8(), QCryptographicHash::Sha256).toHex());
    return joinFields({QStringLiteral("kyidentity-push-token-v2"), origin, deviceId,
                       QString::number(issuedAtMs), push.transport, tokenHash, push.p256dh, push.auth});
}

std::optional<QByteArray> deviceRevokeMessage(const QString &origin, const QString &deviceId, qint64 issuedAtMs)
{
    if (origin.isEmpty() || deviceId.isEmpty())
        return std::nullopt;
    return joinFields({QStringLiteral("kyidentity-device-revoke-v1"), origin, deviceId, QString::number(issuedAtMs)});
}

Decision parseDecision(int status, const QByteArray &body, const QString &challengeId, QString *error)
{
    if (status < 200 || status > 299) {
        *error = serverError(status, body);
        return Decision::Error;
    }
    const QJsonObject o = QJsonDocument::fromJson(body).object();
    const QString echoed = field(o, "challengeId");
    if (!echoed.isEmpty() && echoed != challengeId) {
        *error = QStringLiteral("Server answered a different challenge");
        return Decision::Error;
    }
    const QJsonValue decision = o.contains(QStringLiteral("approved")) ? o.value(QStringLiteral("approved"))
                                                                        : o.value(QStringLiteral("success"));
    if (!decision.isBool()) {
        *error = QStringLiteral("Server did not report a decision");
        return Decision::Error;
    }
    return decision.toBool() ? Decision::Approved : Decision::Denied;
}

QString serverError(int status, const QByteArray &body)
{
    const QJsonObject o = QJsonDocument::fromJson(body).object();
    QString msg = field(o, "error_description");
    if (msg.isEmpty())
        msg = field(o, "error");
    if (msg.isEmpty())
        msg = status > 0 ? QStringLiteral("Request failed (%1)").arg(status)
                         : QStringLiteral("Could not reach the server.");
    msg.remove(QRegularExpression(QStringLiteral("[\\x00-\\x1f\\x7f]")));
    return msg.left(200);
}

} // namespace ky
