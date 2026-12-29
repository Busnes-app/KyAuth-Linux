#include "protocol.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QtTest>

using namespace ky;

// Vectors shared with KyAuth-Android (golden values from its unit tests).
class TestProtocol : public QObject {
    Q_OBJECT

    static Challenge challenge(const char *purpose)
    {
        Challenge c;
        c.challengeId = QStringLiteral("c-789");
        c.purpose = QLatin1String(purpose);
        c.expiresAtMs = 1791331200000;
        return c;
    }

    static QByteArray push(qint64 expires, const char *device = "d-456", const char *user = "u-123")
    {
        return QStringLiteral("{\"type\":\"mfa_challenge\",\"title\":\"t\",\"body\":\"b\",\"challengeId\":\"c1\","
                              "\"deviceId\":\"%1\",\"deviceUserId\":\"%2\",\"purpose\":\"login\","
                              "\"expiresAtEpochMs\":\"%3\",\"devicePlatform\":\"linux\"}")
            .arg(QLatin1String(device), QLatin1String(user), QString::number(expires))
            .toUtf8();
    }

    static QString qr(const char *server, const char *token, qint64 exp = 0, const char *user = "",
                      const char *type = "kyidentity_device_pairing")
    {
        QJsonObject o{{QStringLiteral("type"), QLatin1String(type)},
                      {QStringLiteral("serverUrl"), QString::fromLatin1(server)},
                      {QStringLiteral("userId"), QLatin1String(user)},
                      {QStringLiteral("username"), QStringLiteral("alice")},
                      {QStringLiteral("expiresAt"), double(exp)}};
        if (*token)
            o.insert(QStringLiteral("pairingToken"), QLatin1String(token));
        else
            o.insert(QStringLiteral("pinCode"), QStringLiteral("123456"));
        return QString::fromUtf8(QJsonDocument(o).toJson());
    }

private slots:
    void origin_data()
    {
        QTest::addColumn<QString>("in");
        QTest::addColumn<QString>("out");
        const char *rows[][2] = {
            {"https://ID.Example.com/", "https://id.example.com"},
            {"https://id.example.com:443", "https://id.example.com"},
            {"https://id.example.com:8443/kyidentity", "https://id.example.com:8443"},
            {"http://127.0.0.1:8080", "http://127.0.0.1:8080"},
            {"https://[::1]", "https://[::1]"},
            {"https://[::1]:8443/x", "https://[::1]:8443"},
            {"not a url", ""},
        };
        for (auto &row : rows)
            QTest::newRow(row[0]) << QString::fromLatin1(row[0]) << QString::fromLatin1(row[1]);
    }
    void origin()
    {
        QFETCH(QString, in);
        QFETCH(QString, out);
        QCOMPARE(originOf(in), out);
    }

    void pushResponseMessages()
    {
        const QString o = QStringLiteral("https://id.example.com");
        const QString u = QStringLiteral("u-123"), d = QStringLiteral("d-456");
        QCOMPARE(*pushResponseMessage(o, u, d, challenge("login"), true, QStringLiteral("42")),
                 QByteArray("kyidentity-push-v2|https://id.example.com|u-123|d-456|c-789|login|1791331200000|approve|42"));
        QCOMPARE(*pushResponseMessage(o, u, d, challenge("step_up"), false, QStringLiteral("42")),
                 QByteArray("kyidentity-push-v2|https://id.example.com|u-123|d-456|c-789|step_up|1791331200000|deny|"));
        QVERIFY(!pushResponseMessage(o, u, d, challenge("session"), true, QStringLiteral("42")));
        QVERIFY(!pushResponseMessage(o, QStringLiteral("u|1"), d, challenge("login"), true, QStringLiteral("42")));
        QVERIFY(!pushResponseMessage(o, QString(), d, challenge("login"), true, QStringLiteral("42")));
    }

    // The string KyIdentity's own test holds (internal/mfa/push_target_test.go).
    void deviceRevokeMessages()
    {
        const QString o = QStringLiteral("https://id.example.com");
        QCOMPARE(*deviceRevokeMessage(o, QStringLiteral("d-456"), 1791331200000),
                 QByteArray("kyidentity-device-revoke-v1|https://id.example.com|d-456|1791331200000"));
        QVERIFY(!deviceRevokeMessage(o, QStringLiteral("d|456"), 1));
        QVERIFY(!deviceRevokeMessage(o, {}, 1));
        QVERIFY(!deviceRevokeMessage({}, QStringLiteral("d-456"), 1));
    }

    void pushTokenMessages()
    {
        const QString o = QStringLiteral("https://id.example.com");
        PushCredential up{QStringLiteral("unifiedpush"), QStringLiteral("https://ntfy.example.net/upAbC123?up=1"),
                          QStringLiteral("BLO9a5hWe8nCmwQX1aEnHLLnt8zkEd8orUdvm7-T9G4iMCY1nFt6ZzoFQA9EFaeHLGtbLcxSsDi0zCgJqaMqF6k"),
                          QStringLiteral("MDEyMzQ1Njc4OWFiY2RlZg")};
        QCOMPARE(*pushTokenMessage(o, QStringLiteral("d-456"), 1791331200000, up),
                 QStringLiteral("kyidentity-push-token-v2|https://id.example.com|d-456|1791331200000|unifiedpush|"
                                "8148d101f0613cac03f05c9530160b99c97e54841c0858e6a07b6deb9ab7ee2f|%1|%2")
                     .arg(up.p256dh, up.auth).toUtf8());
        QVERIFY(!pushTokenMessage(o, QStringLiteral("d|456"), 1, up));
        up.auth = QStringLiteral("a|b");
        QVERIFY(!pushTokenMessage(o, QStringLiteral("d-456"), 1, up));
    }

    void challengeBinding()
    {
        const QString d = QStringLiteral("d-456"), u = QStringLiteral("u-123");
        const qint64 now = 1000000;
        auto c = parseChallenge(push(now + 600000), d, u, now);
        QVERIFY(c);
        QCOMPARE(c->challengeId, QStringLiteral("c1"));
        QCOMPARE(c->purpose, QStringLiteral("login"));
        QVERIFY(!parseChallenge(push(now + 660000), d, u, now));
        QVERIFY(!parseChallenge(push(500), d, u, now));
        QVERIFY(!parseChallenge(push(now + 1000, "d-999"), d, u, now));
        QVERIFY(!parseChallenge(push(now + 1000, "d-456", "u-999"), d, u, now));
        QVERIFY(!parseChallenge("{\"challengeId\":1}", d, u, now));
        QVERIFY(!parseChallenge("{\"a\":{\"b\":\"c\"}}", d, u, now));
        QVERIFY(!parseChallenge("not json", d, u, now));
        QVERIFY(!parseChallenge(push(now + 1000).replace("mfa_challenge", "other"), d, u, now));
    }

    // Everything docs/push-contract.md names may be there. One member more, and it is another message.
    void unknownFieldsAreRefused()
    {
        const QString d = QStringLiteral("d-456"), u = QStringLiteral("u-123");
        const auto with = [](const char *more) { return push(2000).replace("{", QByteArray("{") + more + ","); };
        QVERIFY(parseChallenge(with("\"username\":\"alice\""), d, u, 1000));
        for (const char *more : {"\"later\":\"x\"", "\"later\":1", "\"Purpose\":\"login\"", "\"purpose \":\"login\"", "\"\":\"\"", "\"username\":1"})
            QVERIFY2(!parseChallenge(with(more), d, u, 1000), more);
    }

    void pairingQr()
    {
        QString err;
        auto r = parsePairing(qr("https://id.example.com/", "abc", 2000, "u1"), 1000, &err);
        QVERIFY2(r, qPrintable(err));
        QCOMPARE(r->serverUrl, QStringLiteral("https://id.example.com"));
        QCOMPARE(r->registrationUrl, QStringLiteral("https://id.example.com/api/notifications/native/register"));

        auto link = parsePairing(QStringLiteral("kyidentity://native-pair?srv=https%3A%2F%2Fid.example.com%2Fbase&pin=123456&uid=u1"),
                                 1000, &err);
        QVERIFY2(link, qPrintable(err));
        QCOMPARE(link->registrationUrl, QStringLiteral("https://id.example.com/base/api/notifications/native/register"));
        QCOMPARE(link->userId, QStringLiteral("u1"));

        QVERIFY(!parsePairing(QStringLiteral("kyidentity://native-pair?srv=https%3A%2F%2Fsignin.example.com"
                                             "&reg=https%3A%2F%2Fevil.example%2Fregister&pt=x"), 1000, &err));
        QVERIFY(!parsePairing(qr("https://a.example", "x", 1), 1000, &err));
        QVERIFY(!parsePairing(qr("http://signin.example.com", "x"), 1000, &err));
        QVERIFY(!parsePairing(qr("https://u:p@a.example", "x"), 1000, &err));
        QVERIFY(!parsePairing(qr("https://a.example", ""), 1000, &err)); // PIN without userId
        QVERIFY(!parsePairing(qr("https://a.example", "x"), 1000, &err)); // token without userId: the proof body needs it
        QVERIFY(!parsePairing(qr("https://a.example", "x", 0, "", "other"), 1000, &err));

        // Found by fuzz/scan_fuzzer under UBSan: a double this large does not fit qint64.
        for (const char *exp : {"1e300", "-1e300"}) {
            err.clear();
            QVERIFY(!parsePairing(QStringLiteral("{\"type\":\"kyidentity_device_pairing\","
                                                 "\"serverUrl\":\"https://a.example\",\"pairingToken\":\"x\","
                                                 "\"expiresAt\":%1}").arg(QLatin1String(exp)), 1000, &err));
            QCOMPARE(err, QStringLiteral("The pairing code's expiry time is not valid."));
        }
    }

    // KyAuth pairing proof v1 golden vector, shared with KyIdentity.
    void pairingProofVector()
    {
        const QString token = QStringLiteral("00112233445566778899aabbccddeeff0011223344556677");
        const QByteArray key = pairingKey(token);
        QCOMPARE(key.toHex(), QByteArrayLiteral("8f7bb6e4f056bb6d1846aa7544964867c93afdd56ec29c73c46aac8ebd8f8d76"));
        // Not the server's stored token_hash: a database reader must not be able to pair.
        QVERIFY(key != QCryptographicHash::hash(token.toUtf8(), QCryptographicHash::Sha256));
        const QString origin = QStringLiteral("https://id.example.com");
        const QByteArray request = "{\"userId\":\"user-1\",\"deviceName\":\"Pixel\",\"deviceIdentifier\":\"inst-1\","
                                   "\"platform\":\"android\",\"publicKey\":\"BAAA\",\"pushToken\":\"tok\",\"pushTransport\":\"fcm\"}";
        QCOMPARE(pairingProof(key, origin, request), QByteArrayLiteral("mJoloQsGw4y-mlo2Lo3pMsesJrVna3FPQN4DuV5HaTs"));
        const QByteArray response = "{\"success\":true,\"deviceId\":\"dev-1\",\"device\":{\"id\":\"dev-1\"}}\n";
        const QByteArray reply = "QsV0h3Srdjg805wx19o-D3Ee1KhzmKAz1RqP4Zu0Q-Y";
        QCOMPARE(pairingReplyProof(key, origin, request, response), reply);
        QVERIFY(pairingReplyVerified(key, origin, request, response, reply));
        QVERIFY(!pairingReplyVerified(key, origin, request, response.chopped(1), reply)); // exact bytes
        QVERIFY(!pairingReplyVerified(key, origin, request + ' ', response, reply));       // bound to the request
        QVERIFY(!pairingReplyVerified(key, QStringLiteral("https://id.example.org"), request, response, reply));
        QVERIFY(!pairingReplyVerified(key, origin, request, response, {}));
        QVERIFY(!pairingReplyVerified(key, origin, request, response, reply.chopped(1)));
    }

    void registrationBodies()
    {
        const PushCredential push{QStringLiteral("unifiedpush"), QStringLiteral("https://push.example/1"),
                                  QStringLiteral("p"), QStringLiteral("a")};
        PairingRequest qrPair;
        qrPair.pairingToken = QStringLiteral("t");
        qrPair.pinCode = QStringLiteral("123456");
        qrPair.userId = QStringLiteral("u1");
        const QJsonObject q = registrationBody(qrPair, QStringLiteral("n"), QStringLiteral("i"), "k", push);
        QVERIFY(!q.contains(QStringLiteral("pairingToken")));
        QVERIFY(!q.contains(QStringLiteral("pinCode")));
        QCOMPARE(q.value(QStringLiteral("userId")).toString(), QStringLiteral("u1"));
        qrPair.pairingToken.clear();
        const QJsonObject p = registrationBody(qrPair, QStringLiteral("n"), QStringLiteral("i"), "k", push);
        QCOMPARE(p.value(QStringLiteral("pinCode")).toString(), QStringLiteral("123456"));
        QCOMPARE(p.value(QStringLiteral("userId")).toString(), QStringLiteral("u1"));
    }

    void registration()
    {
        QString err;
        QCOMPARE(*parseRegistration(200, "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}", QStringLiteral("u1"), &err),
                 QStringLiteral("d1"));
        // A reply that does not say whose device it is proves nothing about the account.
        for (const char *body : {"{\"success\":true,\"deviceId\":\"d1\"}", "{\"success\":true,\"deviceId\":\"d1\",\"device\":{}}",
                                 "{\"success\":true,\"deviceId\":\"d1\",\"userId\":\"u1\"}"}) {
            err.clear();
            QVERIFY2(!parseRegistration(200, body, QStringLiteral("u1"), &err), body);
            QVERIFY(err.contains(QStringLiteral("did not confirm the account")));
        }
        // The account is the code's own, whatever the server says.
        for (const char *user : {"\"u9\"", "\"U1\"", "\"\"", "7", "null", "{\"userId\":\"u1\"}"}) {
            err.clear();
            QVERIFY2(!parseRegistration(200, QByteArray("{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":") + user + "}}",
                                        QStringLiteral("u1"), &err), user);
            QVERIFY(err.contains(QStringLiteral("did not confirm the account")));
        }
        QVERIFY(!parseRegistration(200, "{\"success\":false,\"deviceId\":\"d1\"}", QStringLiteral("u1"), &err));
        QVERIFY(!parseRegistration(400, "{\"error\":\"registration_failed\",\"error_description\":\"unsupported device platform\"}", {}, &err));
        QCOMPARE(err, QStringLiteral("unsupported device platform"));
    }

    // A code cannot dress up what the user reads before confirming.
    void pairingAccountText()
    {
        QString err;
        const auto code = [](const QString &id, const QString &name) {
            return QString::fromUtf8(QJsonDocument(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("kyidentity_device_pairing")},
                {QStringLiteral("serverUrl"), QStringLiteral("https://id.example.com")},
                {QStringLiteral("pairingToken"), QStringLiteral("t")},
                {QStringLiteral("userId"), id}, {QStringLiteral("username"), name}}).toJson());
        };
        const auto name = [&](const QString &raw) { return parsePairing(code(QStringLiteral("u1"), raw), 0, &err)->username; };
        QCOMPARE(name(QStringLiteral("alice@example.com")), QStringLiteral("alice@example.com"));
        QCOMPARE(name(QString::fromUtf8("Zo\xc3\xab")), QString::fromUtf8("Zo\xc3\xab"));
        QCOMPARE(name(QString()), QString());
        QCOMPARE(name(QStringLiteral("alice\n\nUser ID: u2")), QStringLiteral("alice User ID: u2"));
        QCOMPARE(name(QStringLiteral("al") + QChar(0x202e) + QChar(0x200b) + QStringLiteral("ice") + QChar(0x2028)), QStringLiteral("alice"));
        QCOMPARE(name(QString(300, QLatin1Char('a'))).size(), 100);

        for (const QString &id : {QStringLiteral("0b0c7e0e-3d2f-4c39-9a57-0d8f5b2f6f11"), QStringLiteral("u-123"), QString(128, QLatin1Char('u'))})
            QCOMPARE(parsePairing(code(id, {}), 0, &err)->userId, id);
        for (const QString &id : {QStringLiteral("u1\nu2"), QStringLiteral("u1 u2"), QStringLiteral("u1") + QChar(0x200b),
                                  QString::fromUtf8("\xd1\x83") + QLatin1Char('1'), QString(129, QLatin1Char('u'))}) {
            QVERIFY2(!parsePairing(code(id, {}), 0, &err), qPrintable(id));
            QVERIFY(err.contains(QStringLiteral("user ID")));
        }
    }

    void shownOrigins()
    {
        QCOMPARE(shownOrigin(QStringLiteral("https://ID.example.com:8443/x")), QStringLiteral("https://id.example.com:8443"));
        QCOMPARE(shownOrigin(QStringLiteral("https://[::1]:8443")), QStringLiteral("https://[::1]:8443"));
        QCOMPARE(shownOrigin(QStringLiteral("nonsense")), QString());
        QString host = QStringLiteral("id.krotri.app.");
        while (host.size() < 230)
            host += QStringLiteral("krotri-account.");
        const QString s = shownOrigin(QStringLiteral("https://") + host + QStringLiteral("attacker.example:8443"));
        QVERIFY(s.startsWith(QStringLiteral("https://") + QChar(0x2026)));
        QVERIFY(s.endsWith(QStringLiteral(".attacker.example:8443")));
        QVERIFY(!s.contains(QStringLiteral("krotri.app")) && s.size() < 125);
    }

    void decisions()
    {
        QString err;
        QCOMPARE(parseDecision(200, "{\"success\":true}", QStringLiteral("c"), &err), Decision::Approved);
        QCOMPARE(parseDecision(200, "{\"success\":false}", QStringLiteral("c"), &err), Decision::Denied);
        QCOMPARE(parseDecision(200, "{}", QStringLiteral("c"), &err), Decision::Error);
        QCOMPARE(err, QStringLiteral("Server did not report a decision"));
        QCOMPARE(parseDecision(200, "{\"challengeId\":\"ch-other\",\"approved\":true}", QStringLiteral("c"), &err), Decision::Error);
        QCOMPARE(err, QStringLiteral("Server answered a different challenge"));
        QCOMPARE(parseDecision(401, "{\"error\":\"signature_required\"}", QStringLiteral("c"), &err), Decision::Error);
        QCOMPARE(err, QStringLiteral("signature_required"));
    }

    void serverErrorIsSanitized()
    {
        QCOMPARE(serverError(500, "{\"error\":\"bad\\nthing\\u001b[31m\"}"), QStringLiteral("badthing[31m"));
        QCOMPARE(serverError(502, "<html>"), QStringLiteral("Request failed (502)"));
        QCOMPARE(serverError(0, {}), QStringLiteral("Could not reach the server."));
    }
};

QTEST_GUILESS_MAIN(TestProtocol)
#include "test_protocol.moc"
