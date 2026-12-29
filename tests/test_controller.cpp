#include "controller.h"
#include "theme.h"
#include "totp.h"

#include <QClipboard>
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QtTest>
#include <sys/resource.h>
#include <unistd.h>

using namespace ky;
using ky::theme::half;

// Answers requests from the test instead of the network.
class FakeController : public Controller {
public:
    using Controller::Controller;
    struct Request {
        QByteArray verb;
        QString url;
        QByteArray raw;
        QJsonObject body;
        QByteArray proof;
        Done reply;
        void done(int status, const QByteArray &body, const QByteArray &replyProof = {}) const
        {
            reply(status, body, replyProof);
        }
    };
    QList<Request> requests;
    int notified = 0;

protected:
    void notifyDesktop() override { ++notified; }
    void request(const QByteArray &verb, const QString &url, const QByteArray &body, const QByteArray &pairingProof,
                 Done done) override
    {
        requests.append({verb, url, body, QJsonDocument::fromJson(body).object(), pairingProof, std::move(done)});
    }
};

// Every place in a value: the value with a member more, with one missing and with one of another type.
void spoilEverywhere(const QJsonValue &v, const QString &at, const std::function<void(const QString &, const QJsonValue &)> &use)
{
    const QJsonValue other = v.isObject() || v.isArray() ? QJsonValue(7) : QJsonValue(QJsonObject{{QStringLiteral("x"), 1}});
    use(at + QStringLiteral(" of another type"), other);
    if (v.isArray()) {
        const QJsonArray list = v.toArray();
        for (int i = 0; i < list.size(); ++i)
            spoilEverywhere(list.at(i), at + QStringLiteral("[]"), [&](const QString &what, const QJsonValue &spoilt) {
                QJsonArray changed = list;
                changed[i] = spoilt;
                use(what, changed);
            });
        return;
    }
    if (!v.isObject())
        return;
    const QJsonObject o = v.toObject();
    QJsonObject more = o;
    more.insert(QStringLiteral("later"), QStringLiteral("x"));
    use(at + QStringLiteral(" with a member more"), more);
    for (const QString &name : o.keys()) {
        QJsonObject less = o;
        less.remove(name);
        use(at + QLatin1Char('.') + name + QStringLiteral(" missing"), less);
        spoilEverywhere(o.value(name), at + QLatin1Char('.') + name, [&](const QString &what, const QJsonValue &spoilt) {
            QJsonObject changed = o;
            changed.insert(name, spoilt);
            use(what, changed);
        });
    }
}

class TestController : public QObject {
    Q_OBJECT

    const ScryptParams fast{1024, 8, 1};
    const QString pass = QStringLiteral("402917");
    const QString server = QStringLiteral("https://id.example.com");

    static QByteArray b64(const QJsonValue &v) { return QByteArray::fromBase64(v.toString().toLatin1()); }

    void setUp(FakeController &c)
    {
        c.createPasscode(pass, pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
    }

    // Pairs without a server: the registered push credential equals the current one.
    P256Key pair(Controller &c)
    {
        const P256Key key = generateP256();
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        const PushCredential push = *c.currentPush();
        c.m_vault->data.insert(QStringLiteral("pairing"), QJsonObject{
            {QStringLiteral("serverUrl"), server}, {QStringLiteral("username"), QStringLiteral("alice")},
            {QStringLiteral("deviceId"), QStringLiteral("d1")}, {QStringLiteral("userId"), QStringLiteral("u1")},
            {QStringLiteral("key"), QJsonObject{{QStringLiteral("priv"), QString::fromLatin1(key.priv.toBase64())},
                                                {QStringLiteral("pub"), QString::fromLatin1(key.pub.toBase64())}}},
            {QStringLiteral("push"), QJsonObject{{QStringLiteral("transport"), push.transport},
                                                 {QStringLiteral("token"), push.token},
                                                 {QStringLiteral("p256dh"), push.p256dh},
                                                 {QStringLiteral("auth"), push.auth}}}});
        if (!c.m_vault->save())
            qFatal("save failed");
        return key;
    }

    // What the server would push: the challenge JSON, RFC 8291 encrypted to the vault's keys.
    QByteArray challengePush(Controller &c, const char *id)
    {
        const QJsonObject k = c.m_vault->data.value(QStringLiteral("pushKey")).toObject();
        const QJsonObject msg{{QStringLiteral("type"), QStringLiteral("mfa_challenge")},
                              {QStringLiteral("challengeId"), QLatin1String(id)},
                              {QStringLiteral("deviceId"), QStringLiteral("d1")},
                              {QStringLiteral("deviceUserId"), QStringLiteral("u1")},
                              {QStringLiteral("purpose"), QStringLiteral("login")},
                              {QStringLiteral("expiresAtEpochMs"),
                               QString::number(QDateTime::currentMSecsSinceEpoch() + 300000)}};
        return webPushEncrypt(b64(k.value(QStringLiteral("pub"))), b64(c.m_vault->data.value(QStringLiteral("pushAuth"))),
                              QJsonDocument(msg).toJson(QJsonDocument::Compact));
    }

    // Visible items by name. A sheet's items hang off the window's overlay, which is in the tree too.
    static QList<QQuickItem *> items(QQuickWindow *window, const char *name)
    {
        QList<QQuickItem *> found;
        const std::function<void(QQuickItem *)> walk = [&](QQuickItem *i) {
            if (!i->isVisible())
                return;
            if (i->objectName() == QLatin1String(name))
                found << i;
            for (QQuickItem *child : i->childItems())
                walk(child);
        };
        walk(window->contentItem());
        return found;
    }
    static QQuickItem *item(QQuickWindow *window, const char *name) { return items(window, name).value(0); }

    const QString pairingToken = QStringLiteral("00112233445566778899aabbccddeeff0011223344556677");
    QString pairingCode(const QString &server, const QString &userId = QStringLiteral("u1"),
                        const QString &username = QStringLiteral("alice")) const
    {
        return QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("kyidentity_device_pairing")},
                                                           {QStringLiteral("serverUrl"), server},
                                                           {QStringLiteral("pairingToken"), pairingToken},
                                                           {QStringLiteral("userId"), userId},
                                                           {QStringLiteral("username"), username}}).toJson());
    }

    // The app on its connect page, unlocked and ready to pair.
    struct ConnectPage {
        QTemporaryDir dir;
        FakeController c;
        Theme theme;
        QQmlApplicationEngine engine;
        QQuickWindow *window = nullptr;

        ConnectPage(TestController &t, const QSize &size = QSize(360, 720))
            : c(dir.path(), t.fast), theme(dir.filePath(QStringLiteral("theme.ini")))
        {
            engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
            engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
            engine.setInitialProperties({{QStringLiteral("width"), size.width()}, {QStringLiteral("height"), size.height()}});
            engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
            window = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            t.setUp(c);
            c.m_latestToken = QStringLiteral("https://push.example.net/up1");
            window->setProperty("page", QStringLiteral("connect"));
        }
        // What the scanner and the Pair button both call.
        void arrives(const QString &code) { QMetaObject::invokeMethod(window, "askToPair", Q_ARG(QVariant, code)); }
        QString question() const
        {
            QQuickItem *q = item(window, "confirmQuestion");
            return q ? q->property("text").toString() : QString();
        }
        bool confirm() { return QMetaObject::invokeMethod(item(window, "confirmVerb"), "clicked"); }
        QByteArray files() const // the vault and the state, as stored
        {
            QByteArray all;
            for (const char *name : {"/vault.json", "/state.json"}) {
                QFile f(dir.path() + QLatin1String(name));
                all += f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("none");
            }
            return all;
        }
    };

    static QByteArray bytes(const QString &path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    // Somebody else writes a file, whatever is there.
    static bool put(const QString &path, const QByteArray &text)
    {
        QFile::remove(path);
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(text) == text.size();
    }

    static bool readOnly(const QString &dir, bool on)
    {
        return QFile::setPermissions(dir, on ? QFileDevice::ReadOwner | QFileDevice::ExeOwner
                                             : QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }

private slots:
    void legacyShortAccountStaysVisibleAndUncopyableAcrossVaultSaveAndReload()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        TotpEntry legacy;
        legacy.id = QStringLiteral("legacy");
        legacy.title = QStringLiteral("Retained account");
        legacy.issuer = QStringLiteral("Original provider");
        legacy.secret = QByteArray("012345678"); // 72 bits: under the 80-bit floor
        legacy.algorithm = QStringLiteral("SHA1");
        const auto strong = parseOtpauth(QStringLiteral("otpauth://totp/Strong?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"));
        QVERIFY(strong);
        const QJsonArray entries{legacy.toJson(), strong->toJson()};
        c.m_vault->data.insert(QStringLiteral("totp"), entries);
        QVERIFY(c.m_vault->save());
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.accounts().size(), 2);
        const QVariantMap old = c.accounts().first().toMap();
        QCOMPARE(old.value(QStringLiteral("title")).toString(), legacy.title);
        QVERIFY(old.value(QStringLiteral("requiresReenrolment")).toBool());
        QVERIFY(old.value(QStringLiteral("code")).toString().isEmpty());
        const QVariantMap working = c.accounts().last().toMap();
        QVERIFY(!working.value(QStringLiteral("requiresReenrolment")).toBool());
        QVERIFY(!working.value(QStringLiteral("code")).toString().isEmpty());

        QGuiApplication::clipboard()->setText(QStringLiteral("unchanged"));
        c.copyCode(legacy.id);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("unchanged"));
        QVERIFY(c.notice().contains(QStringLiteral("account provider")));
        c.copyCode(strong->id);
        QCOMPARE(QGuiApplication::clipboard()->text().size(), 6);
        QVERIFY(!c.addAccount(QStringLiteral("otpauth://totp/Rejected?secret=JBSWY3DPEHPK3PX")));
        QCOMPARE(c.m_vault->data.value(QStringLiteral("totp")).toArray(), entries);
        const auto persisted = Vault::open(dir.filePath(QStringLiteral("vault.json")), pass);
        QVERIFY(persisted);
        QCOMPARE(persisted->data.value(QStringLiteral("totp")).toArray(), entries);

        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);
        // Qt 6 Repeater delegates belong to the visual tree rather than QObject children.
        std::function<QQuickItem *(QQuickItem *, const QString &)> findItem;
        findItem = [&findItem](QQuickItem *item, const QString &name) -> QQuickItem * {
            if (item->objectName() == name)
                return item;
            for (QQuickItem *child : item->childItems())
                if (auto *found = findItem(child, name))
                    return found;
            return nullptr;
        };
        QQuickItem *code = nullptr;
        QTRY_VERIFY((code = findItem(window->contentItem(), QStringLiteral("accountCode"))));
        QCOMPARE(code->property("text").toString(), QStringLiteral("Unavailable"));
        const auto *hint = findItem(window->contentItem(), QStringLiteral("accountCodeHint"));
        QVERIFY(hint);
        QVERIFY(hint->property("text").toString().contains(QStringLiteral("account provider")));
        const auto *countdown = findItem(window->contentItem(), QStringLiteral("accountCountdown"));
        QVERIFY(countdown);
        QVERIFY(!countdown->isVisible());
        QTest::qWait(100); // Allow the real QML layout to settle for optional local inspection.
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE"))
            window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE"));
        c.removeAccount(legacy.id); // Removal remains an explicit user choice.
        QCOMPARE(c.accounts().size(), 1);
        QCOMPARE(c.m_vault->data.value(QStringLiteral("totp")).toArray(), QJsonArray{strong->toJson()});
    }

    void initTestCase()
    {
        QQuickStyle::setStyle(QLatin1String(QT_VERSION >= QT_VERSION_CHECK(6, 0, 0) ? "Basic" : "Default"));
        ky::theme::loadBundledFonts(); // sizes and captures as the app draws them
    }

    // The real QML: a number typed for one request must not approve its replacement.
    void typedNumberClearsWhenRequestIsReplaced()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c; // private members are reachable as a Controller
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        setUp(c);
        pair(c);

        b.handlePushBody(challengePush(c, "c1"));
        QObject *root = engine.rootObjects().constFirst();
        QObject *digits = nullptr;
        QTRY_VERIFY((digits = root->findChild<QObject *>(QStringLiteral("requestDigits"))));
        QObject *approve = root->findChild<QObject *>(QStringLiteral("approveButton"));
        QVERIFY(approve);
        digits->setProperty("text", QStringLiteral("42"));
        QTRY_VERIFY(approve->property("enabled").toBool());

        b.handlePushBody(challengePush(c, "c2"));
        QTRY_COMPARE(digits->property("text").toString(), QString());
        QVERIFY(!approve->property("enabled").toBool());
        QVERIFY(c.requests.isEmpty());
    }

    // The real QML: touch keyboards cannot paste, so the Paste buttons are the only way in.
    void pasteButtonsFillTheirFields()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        setUp(c);
        QObject *root = engine.rootObjects().constFirst();

        // The link field is in the Add sheet on the vault; the pairing field is on the connect page.
        const struct { const char *page, *field, *paste; } cases[] = {
            {"vault", "otpUri", "otpPaste"}, {"connect", "pairCode", "pairPaste"}};
        for (const auto &t : cases) {
            root->setProperty("page", QLatin1String(t.page));
            QObject *field = nullptr;
            QTRY_VERIFY((field = root->findChild<QObject *>(QLatin1String(t.field))));
            QObject *paste = root->findChild<QObject *>(QLatin1String(t.paste));
            QVERIFY(paste);
            // Keys and links must not be auto-corrected or learnt by the keyboard.
            const int hints = field->property("inputMethodHints").toInt();
            QVERIFY(hints & Qt::ImhSensitiveData);
            QVERIFY(hints & Qt::ImhNoPredictiveText);
            QGuiApplication::clipboard()->setText(QLatin1String(t.field));
            QVERIFY(QMetaObject::invokeMethod(paste, "clicked"));
            QCOMPARE(field->property("text").toString(), QLatin1String(t.field));
        }
    }

    // The real QML: pairing from the connect page moves on to settings, which offers Unpair.
    void pairingLeavesConnectPage()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        setUp(c);
        QObject *root = engine.rootObjects().constFirst();
        root->setProperty("page", QStringLiteral("connect"));
        pair(c);
        emit c.pairingChanged(); // pair() bypasses the controller
        QCOMPARE(root->property("page").toString(), QStringLiteral("settings"));
        c.lock();
        QTRY_COMPARE(root->property("page").toString(), QStringLiteral("vault"));
    }

    // The real QML: the appearance page sets the pair and the half, and the window repaints.
    void appearancePageSetsTheTheme()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        setUp(c);
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(window);
        QCOMPARE(window->property("bg").value<QColor>(), half(QStringLiteral(KY_DEFAULT_PAIR), false).bg);
        std::function<QQuickItem *(QQuickItem *, const QString &)> findItem;
        findItem = [&findItem](QQuickItem *item, const QString &name) -> QQuickItem * {
            if (item->objectName() == name)
                return item;
            for (QQuickItem *child : item->childItems())
                if (auto *found = findItem(child, name))
                    return found;
            return nullptr;
        };
        window->setProperty("page", QStringLiteral("settings"));
        QQuickItem *connect = nullptr;
        QTRY_VERIFY((connect = findItem(window->contentItem(), QStringLiteral("connectButton"))));
        // A filled button's label is the half's on-accent colour (white on both brands' light half).
        QCOMPARE(connect->property("contentItem").value<QQuickItem *>()->property("color").value<QColor>(),
                 QColor(QStringLiteral("#ffffff")));
        window->setProperty("page", QStringLiteral("appearance"));
        QQuickItem *nord = nullptr;
        QTRY_VERIFY((nord = findItem(window->contentItem(), QStringLiteral("pair_nord-pair"))));
        QVERIFY(QMetaObject::invokeMethod(nord, "picked"));
        QQuickItem *dark = findItem(window->contentItem(), QStringLiteral("mode_dark"));
        QVERIFY(dark);
        QVERIFY(QMetaObject::invokeMethod(dark, "picked"));
        QCOMPARE(theme.pair(), QStringLiteral("nord-pair"));
        QCOMPARE(theme.mode(), QStringLiteral("dark"));
        QVERIFY(nord->property("checked").toBool());
        QCOMPARE(window->property("bg").value<QColor>(), QColor(QStringLiteral("#2e3440")));
        QCOMPARE(window->property("danger").value<QColor>(), QColor(QStringLiteral("#ecc4c8")));
        // Visual only: nothing about the vault or state changed.
        QCOMPARE(c.state(), QStringLiteral("unlocked"));
    }

    void pushStateAndNoticeKind()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        QCOMPARE(c.pushState(), QStringLiteral("waiting"));
        b.setPushStatus(QStringLiteral("Ready"));
        QCOMPARE(c.pushState(), QStringLiteral("ready"));
        b.setPushStatus(QStringLiteral("Ubuntu Push error: x"));
        QCOMPARE(c.pushState(), QStringLiteral("error"));
        setUp(c);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/A:b?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QCOMPARE(c.noticeKind(), QStringLiteral("success"));
        QVERIFY(!c.addAccount(QStringLiteral("otpauth://totp/A:b?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QCOMPARE(c.noticeKind(), QStringLiteral("warning"));
        QVERIFY(!c.addAccount(QStringLiteral("not a link")));
        QCOMPARE(c.noticeKind(), QStringLiteral("danger"));
    }

    void duplicateAccountIsRefused()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/A:b?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        // Same secret under another label still yields the same codes.
        QVERIFY(!c.addAccount(QStringLiteral("otpauth://totp/Other:name?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QVERIFY(c.notice().contains(QStringLiteral("already")));
        QCOMPARE(c.accounts().size(), 1);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/A:c?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU")));
        QCOMPARE(c.accounts().size(), 2);
    }

    void unlockFinishingAfterLockStaysLocked()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.addAccount(QStringLiteral("otpauth://totp/A:b?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"));
        c.lock();
        c.unlock(pass);
        QVERIFY(c.busy());
        c.lock(); // the app left the foreground while the key was being derived
        QTRY_VERIFY(!c.busy());
        QCOMPARE(c.state(), QStringLiteral("locked"));
        QVERIFY(c.accounts().isEmpty());
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.accounts().size(), 1);
    }

    void unlockRefusedWhenAttemptCannotBeRecorded()
    {
        if (geteuid() == 0)
            QSKIP("root ignores directory permissions");
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.lock();
        QVERIFY(readOnly(dir.path(), true));
        c.unlock(pass);
        QTRY_VERIFY(!c.busy());
        QVERIFY(readOnly(dir.path(), false));
        QCOMPARE(c.state(), QStringLiteral("locked")); // the passcode was never checked
        QVERIFY(c.notice().contains(QStringLiteral("not checked")));
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures); // ...so it was not counted either
        QCOMPARE(c.retryIn(), 0);
    }

    // A vault that cannot be read is never erased, however often the right passcode is typed.
    void unreadableVaultIsNeverErased()
    {
        if (geteuid() == 0)
            QSKIP("root ignores file permissions");
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.lock();
        const QString vault = dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(QFile::setPermissions(vault, QFileDevice::Permissions()));
        for (int i = 0; i < kWipeAfterFailures + 1; ++i) {
            QCOMPARE(c.retryIn(), 0);
            c.unlock(pass);
            QTRY_VERIFY(!c.busy());
            QVERIFY(c.notice().contains(QStringLiteral("not checked")));
        }
        QVERIFY(c.vaultUnreadable());
        QVERIFY(QFile::setPermissions(vault, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QCOMPARE(c.state(), QStringLiteral("locked"));
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures);
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QVERIFY(!c.vaultUnreadable());
    }

    // The way out of an unreadable vault is an explicit erase, offered only then.
    void unreadableVaultCanBeErasedOnPurpose()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.lock();
        const QString vault = dir.filePath(QStringLiteral("vault.json"));
        c.eraseUnreadable(); // readable: refused
        QVERIFY(QFile::exists(vault));
        QVERIFY(put(vault, "{\"v\":2}")); // written by a newer KyAuth
        c.unlock(pass);
        QTRY_VERIFY(!c.busy());
        QVERIFY(c.vaultUnreadable());
        QVERIFY(QFile::exists(vault));
        c.eraseUnreadable();
        QCOMPARE(c.state(), QStringLiteral("setup"));
        QVERIFY(!QFile::exists(vault));
        QVERIFY(!c.vaultUnreadable());
    }

    // The last wrong passcode erases the vault. The app says so only when the file is gone.
    void eraseSaysWhatHappened_data()
    {
        QTest::addColumn<bool>("stuck");
        QTest::newRow("erased") << false;
        QTest::newRow("cannot be erased") << true;
    }
    void eraseSaysWhatHappened()
    {
        QFETCH(bool, stuck);
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.lock();
        c.m_failures = kWipeAfterFailures - 1;
        const QString vault = dir.filePath(QStringLiteral("vault.json"));
        if (stuck) // checked already, and now something that cannot be deleted
            connect(&c, &Controller::pairingChanged, this, [&c, vault] {
                if (c.m_failures == kWipeAfterFailures && QFile::remove(vault))
                    QDir().mkpath(vault);
            });
        c.unlock(QStringLiteral("999999x"));
        QTRY_VERIFY(!c.busy());
        // While the file is there, so are the count and the way to try again.
        QCOMPARE(c.state(), stuck ? QStringLiteral("locked") : QStringLiteral("setup"));
        QCOMPARE(c.m_failures, stuck ? kWipeAfterFailures : 0);
        QCOMPARE(QFile::exists(dir.filePath(QStringLiteral("state.json"))), stuck);
        QCOMPARE(QFile::exists(vault), stuck);
        QCOMPARE(c.notice().contains(QStringLiteral("erased its data")), !stuck);
        QCOMPARE(c.notice().contains(QStringLiteral("Could not erase")), stuck);
    }

    // A vault that appears while the setup page is open, or whose storage is away, is not written over.
    void existingVaultIsNeverWrittenOver()
    {
        QTemporaryDir dir, other;
        const QString vault = dir.filePath(QStringLiteral("vault.json"));
        FakeController c(dir.path(), fast);
        QCOMPARE(c.state(), QStringLiteral("setup"));
        QVERIFY(Vault::create(vault, pass, fast, {{QStringLiteral("deviceIdentifier"), QStringLiteral("old")}}));
        const QByteArray before = bytes(vault);
        c.createPasscode(QStringLiteral("another one"), QStringLiteral("another one"));
        QTRY_VERIFY(!c.busy());
        QCOMPARE(bytes(vault), before);
        QCOMPARE(c.state(), QStringLiteral("locked"));
        QVERIFY(c.notice().contains(QStringLiteral("already a vault")));
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));

        // It appears after the first look, while the new key is being made, with a count of its own.
        QTemporaryDir late;
        const QString there = late.filePath(QStringLiteral("vault.json"));
        QVERIFY(put(late.filePath(QStringLiteral("state.json")), "{\"failures\":3}"));
        FakeController d(late.path(), fast);
        d.createPasscode(QStringLiteral("another one"), QStringLiteral("another one"));
        QVERIFY(d.busy());
        QVERIFY(!QFile::exists(there) && QFile::copy(vault, there));
        QTRY_VERIFY(!d.busy());
        QCOMPARE(bytes(there), bytes(vault));
        QCOMPARE(d.state(), QStringLiteral("locked"));
        QVERIFY2(d.notice().contains(QStringLiteral("already a vault")), qPrintable(d.notice()));
        QCOMPARE(QJsonDocument::fromJson(bytes(late.filePath(QStringLiteral("state.json")))).object().value(QStringLiteral("failures")).toInt(), 3);

        QVERIFY(QFile::link(QStringLiteral("/nowhere/vault.json"), other.filePath(QStringLiteral("vault.json"))));
        FakeController away(other.path(), fast);
        QCOMPARE(away.state(), QStringLiteral("locked"));
        away.unlock(pass);
        QVERIFY(away.vaultUnreadable());
        // Its storage comes back while the erase is on offer: there is a vault to unlock again.
        QVERIFY(QFile::remove(other.filePath(QStringLiteral("vault.json"))) && QFile::link(vault, other.filePath(QStringLiteral("vault.json"))));
        away.eraseUnreadable();
        QVERIFY2(away.notice().contains(QStringLiteral("nothing was erased")), qPrintable(away.notice()));
        QVERIFY(QFile::exists(vault));
    }

    // A released copy that was already open does not know this one's lock. Whatever it wrote stays, and its
    // count of wrong passcodes counts.
    void anotherCopysChangesStay()
    {
        QTemporaryDir dir;
        const QString vault = dir.filePath(QStringLiteral("vault.json")), state = dir.filePath(QStringLiteral("state.json"));
        FakeController c(dir.path(), fast);
        setUp(c);
        pair(c);
        auto other = Vault::open(vault, pass);
        other->data.insert(QStringLiteral("totp"), QJsonArray{parseOtpauth(QStringLiteral("otpauth://totp/Theirs?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"))->toJson()});
        QVERIFY(other->save());
        const QByteArray theirs = bytes(vault);
        QVERIFY(!c.addAccount(QStringLiteral("otpauth://totp/Mine?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU")));
        QVERIFY2(c.notice().contains(QStringLiteral("Another copy")), qPrintable(c.notice()));
        c.unpair();
        c.requests.last().done(204, {});
        QCOMPARE(bytes(vault), theirs);
        c.lock();
        c.unlock(pass); // what the text says to do
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.accounts().size(), 1);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/Mine?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU")));

        c.lock();
        QVERIFY(put(state, "{\"failures\":3,\"later\":[1.50]}"));
        c.unlock(QStringLiteral("999999x"));
        QTRY_VERIFY(!c.busy());
        QCOMPARE(c.attemptsLeft(), 1);
        QVERIFY(!c.readOnly());
        QVERIFY(bytes(state).contains("\"later\":[1.50]")); // and what this version does not know stays
    }

    // A vault with any part this version does not know is not changed in any way, wherever in it that part is. The
    // places come from a real vault, so a new member of the format is covered without a line here.
    void aNewerVaultIsReadOnly_data()
    {
        QTest::addColumn<bool>("hybrid");
        QTest::newRow("P-256 key") << false;
        QTest::newRow("hybrid key") << true;
    }
    void aNewerVaultIsReadOnly()
    {
        QFETCH(bool, hybrid);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json")), state = dir.filePath(QStringLiteral("state.json"));
        FakeController c(dir.path(), ScryptParams{2, 8, 1}); // a hundred times
        setUp(c);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/Bank?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        pair(c);
        if (hybrid) {
            QJsonObject p = c.m_vault->data.value(QStringLiteral("pairing")).toObject();
            p.insert(QStringLiteral("key"), QJsonObject{{QStringLiteral("alg"), QStringLiteral("mldsa65+ed25519")}, {QStringLiteral("mldsaSeed"), QStringLiteral("AA==")},
                                                        {QStringLiteral("edSeed"), QStringLiteral("AA==")}, {QStringLiteral("pub"), QStringLiteral("AA==")}});
            c.m_vault->data.insert(QStringLiteral("pairing"), p);
            QVERIFY(c.m_vault->save());
        }
        const QJsonObject good = c.m_vault->data;
        const QByteArray goodFile = bytes(path), goodState = bytes(state);
        const auto reopen = [&] {
            c.lock();
            c.m_latestToken = QStringLiteral("https://push.example.net/up1");
            c.unlock(pass);
            return QTest::qWaitFor([&] { return !c.busy(); }, 5000);
        };
        const auto refused = [&] {
            const bool said = c.notice().contains(QStringLiteral("A newer version"));
            c.clearNotice();
            return said && c.requests.isEmpty(); // and no server hears of a change that cannot be kept
        };
        const auto nothingChanges = [&](const QString &what) {
            const QByteArray name = what.toUtf8(), before = bytes(path);
            QVERIFY2(c.state() == QLatin1String("unlocked"), (name + ": " + c.notice().toUtf8()).constData());
            QVERIFY2(c.readOnly(), name.constData());
            QVERIFY2(!c.addAccount(QStringLiteral("otpauth://totp/Mail?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU")) && refused(), name.constData());
            if (!c.accounts().isEmpty()) {
                c.removeAccount(c.accounts().at(0).toMap().value(QStringLiteral("id")).toString());
                QVERIFY2(refused(), name.constData());
            }
            c.pair(pairingCode(server));
            QVERIFY2(refused(), name.constData());
            c.unpair();
            QVERIFY2(refused(), name.constData());
            c.ubuntuPushToken(QStringLiteral("https://push.example.net/up2"));
            QVERIFY2(c.requests.isEmpty(), name.constData());
            QVERIFY2(bytes(path) == before, name.constData());
        };
        int places = 0;
        // The pairing and its push address may be missing: that is this version's own form.
        const QStringList fine{QStringLiteral("vault.pairing missing"), QStringLiteral("vault.pairing.push missing")};
        spoilEverywhere(good, QStringLiteral("vault"), [&](const QString &what, const QJsonValue &spoilt) {
            if (!spoilt.isObject() || QTest::currentTestFailed())
                return;
            QVERIFY(put(path, goodFile) && put(state, goodState) && reopen());
            QVERIFY(!c.readOnly());
            c.m_vault->data = spoilt.toObject();
            QVERIFY(c.m_vault->save());
            QVERIFY(reopen());
            if (fine.contains(what)) {
                QVERIFY2(!c.readOnly(), qPrintable(what));
                c.requests.clear();
                return;
            }
            nothingChanges(what);
            ++places;
        });
        QVERIFY2(places > 50, QByteArray::number(places).constData());
        // The file around it: a member more anywhere. Another type or a missing one is unreadable already.
        spoilEverywhere(QJsonDocument::fromJson(goodFile).object(), QStringLiteral("file"), [&](const QString &what, const QJsonValue &spoilt) {
            if (!what.endsWith(QLatin1String("more")) || QTest::currentTestFailed())
                return;
            QVERIFY(put(path, QJsonDocument(spoilt.toObject()).toJson()) && put(state, goodState) && reopen());
            nothingChanges(what);
            ++places;
        });
        // state.json: the count has to be written, so what is not known is kept, and nothing else is changed.
        QVERIFY(put(path, goodFile));
        spoilEverywhere(QJsonDocument::fromJson(goodState).object(), QStringLiteral("state"), [&](const QString &what, const QJsonValue &spoilt) {
            if (QTest::currentTestFailed())
                return;
            const QByteArray text = spoilt.isObject() ? QJsonDocument(spoilt.toObject()).toJson() : QByteArray("7");
            QVERIFY(put(state, text) && reopen());
            if (what.endsWith(QLatin1String("type"))) { // it cannot count here: no passcode is checked
                QVERIFY2(c.state() == QLatin1String("locked") && c.notice().contains(state), qPrintable(what + c.notice()));
                QVERIFY2(bytes(state) == text, qPrintable(what));
            } else if (what.endsWith(QLatin1String("more"))) {
                nothingChanges(what);
                QCOMPARE(QJsonDocument::fromJson(bytes(state)).object().value(QStringLiteral("later")).toString(), QStringLiteral("x"));
            } else {
                QVERIFY2(c.state() == QLatin1String("unlocked") && !c.readOnly(), qPrintable(what));
            }
            ++places;
        });
        QVERIFY2(places > 65, QByteArray::number(places).constData());
    }

    // A vault that is a link shows its codes, and the file it leads to is never changed or erased.
    void aLinkedVaultIsReadOnly()
    {
        QTemporaryDir other;
        const QString real = other.filePath(QStringLiteral("real.json"));
        ConnectPage p(*this);
        const QString vault = p.dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(p.c.addAccount(QStringLiteral("otpauth://totp/Bank?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        p.c.lock();
        QVERIFY(QFile::rename(vault, real) && QFile::link(real, vault));
        const QByteArray before = bytes(real);
        p.c.unlock(pass);
        QTRY_COMPARE(p.c.state(), QStringLiteral("unlocked"));
        QCOMPARE(p.c.accounts().size(), 1);
        QTRY_VERIFY(item(p.window, "readOnly"));
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE_DIR")) {
            p.window->setProperty("page", QStringLiteral("vault"));
            QTest::qWait(100);
            p.window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR") + QStringLiteral("/linked.png"));
        }
        QVERIFY(!p.c.addAccount(QStringLiteral("otpauth://totp/Mail?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU")));
        QVERIFY2(p.c.notice().contains(real), qPrintable(p.c.notice()));
        p.c.lock();
        p.c.m_failures = kWipeAfterFailures - 1;
        p.c.unlock(QStringLiteral("999999x"));
        QTRY_VERIFY(!p.c.busy());
        QCOMPARE(p.c.state(), QStringLiteral("setup"));
        QVERIFY(!QFileInfo(vault).isSymLink());
        QCOMPARE(bytes(real), before);
        QVERIFY2(p.c.notice().contains(QStringLiteral("not everything is gone")) && p.c.notice().contains(QFileInfo(real).canonicalFilePath()),
                 qPrintable(p.c.notice()));
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE_DIR")) {
            QTest::qWait(100);
            p.window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR") + QStringLiteral("/erased-linked.png"));
        }
    }

    // What is at the name of state.json or theme.ini and was not made by this app stays, and is named.
    void whatIsInTheWayOfAFileStays()
    {
        for (const char *thing : {"link", "hard link", "folder", "text"}) {
            QTemporaryDir dir, other;
            const QString state = dir.filePath(QStringLiteral("state.json")), ini = dir.filePath(QStringLiteral("theme.ini")),
                          theirs = other.filePath(QStringLiteral("vault.json"));
            FakeController c(dir.path(), fast);
            setUp(c);
            c.lock();
            const QByteArray what = thing, vault = bytes(dir.filePath(QStringLiteral("vault.json")));
            QVERIFY(put(theirs, vault));
            for (const QString &path : {state, ini}) {
                QFile::remove(path);
                QVERIFY(what == "folder" ? QDir().mkpath(path) : what == "text" ? put(path, "Dear [Alice") : what == "link" ? QFile::link(theirs, path)
                        : ::link(QFile::encodeName(theirs).constData(), QFile::encodeName(path).constData()) == 0);
            }
            const QByteArray stateBefore = bytes(state), iniBefore = bytes(ini);
            c.unlock(pass);
            QVERIFY(!c.busy()); // at once: no passcode is even looked at
            QCOMPARE(c.state(), QStringLiteral("locked"));
            QVERIFY2(c.notice().contains(QStringLiteral("not checked")) && c.notice().contains(state), qPrintable(c.notice()));
            QCOMPARE(c.saveState().what, Result::InTheWay);
            Theme theme(ini);
            connect(&theme, &Theme::notSaved, &c, &Controller::lookNotSaved);
            theme.setMode(QStringLiteral("dark"));
            QCOMPARE(theme.mode(), QStringLiteral("dark"));
            QVERIFY2(c.notice().contains(ini), qPrintable(c.notice()));
            QCOMPARE(bytes(state), stateBefore);
            QCOMPARE(bytes(ini), iniBefore);
            QCOMPARE(bytes(theirs), vault);
            QCOMPARE(QFileInfo(state).isSymLink(), what == "link");
            QCOMPARE(QFileInfo(ini).isSymLink(), what == "link");
            // Out of the way: it goes on where it was.
            QVERIFY(what == "folder" ? QDir().rmdir(state) : QFile::remove(state));
            c.unlock(pass);
            QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        }
    }

    // Removing one account removes that one. Its ID may be there twice, also in an entry that cannot be read.
    void removingOneAccountKeepsTheOthers()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        const auto entry = [](const char *title, const char *secret) {
            QJsonObject o = parseOtpauth(QStringLiteral("otpauth://totp/%1?secret=%2").arg(QLatin1String(title), QLatin1String(secret)))->toJson();
            o.insert(QStringLiteral("id"), QStringLiteral("same"));
            return o;
        };
        const QJsonObject first = entry("First", "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"), second = entry("Second", "KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU"),
                          strange{{QStringLiteral("id"), QStringLiteral("same")}, {QStringLiteral("title"), QString()}, {QStringLiteral("issuer"), QString()},
                                  {QStringLiteral("secret"), QStringLiteral("AAAA")}, {QStringLiteral("algorithm"), QStringLiteral("SHA3-256")},
                                  {QStringLiteral("digits"), 6}, {QStringLiteral("period"), 30}};
        c.m_vault->data.insert(QStringLiteral("totp"), QJsonArray{strange, first, second});
        QVERIFY(c.m_vault->save());
        QCOMPARE(c.accounts().size(), 2);
        QVERIFY(c.accounts().at(0).toMap().value(QStringLiteral("id")) != c.accounts().at(1).toMap().value(QStringLiteral("id")));
        c.removeAccount(c.accounts().at(1).toMap().value(QStringLiteral("id")).toString());
        QCOMPARE(Vault::open(dir.filePath(QStringLiteral("vault.json")), pass)->data.value(QStringLiteral("totp")).toArray(), (QJsonArray{strange, first}));
    }

    // The page a copy shows that could not lock its folder. It reads nothing and answers nothing.
    void aBlockedCopySaysWhy()
    {
        QTemporaryDir dir;
        const auto first = Owner::of(dir.path());
        FakeController c(dir.path(), fast, Owner::of(dir.path()));
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.setInitialProperties({{QStringLiteral("width"), 360}, {QStringLiteral("height"), 720}});
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
        QVERIFY(window);
        QTRY_VERIFY(item(window, "blocked"));
        QVERIFY(item(window, "blocked")->property("text").toString().contains(QStringLiteral("already open")));
        QTest::qWait(100);
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE_DIR"))
            window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR") + QStringLiteral("/blocked.png"));
        c.createPasscode(pass, pass);
        c.unlock(pass);
        c.eraseUnreadable();
        QVERIFY(!c.busy());
        QCOMPARE(c.state(), QStringLiteral("blocked"));
        QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("state.json"))));
        FakeController none(dir.filePath(QStringLiteral("x")), fast, Owner::of(dir.filePath(QStringLiteral("nowhere"))));
        QVERIFY2(none.blocked().contains(QStringLiteral("could not lock")), qPrintable(none.blocked()));
    }

    // The data folder is a link: nothing is read through it, and the page says what to do.
    void aLinkedFolderIsNotFollowed()
    {
        QTemporaryDir home;
        const QString theirs = home.filePath(QStringLiteral("theirs")), mine = home.filePath(QStringLiteral("mine"));
        QVERIFY(QDir().mkpath(theirs) && Vault::create(theirs + QStringLiteral("/vault.json"), pass, fast));
        QVERIFY(QFile::setPermissions(theirs, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner | QFileDevice::ExeOther));
        const auto rights = QFile::permissions(theirs);
        QVERIFY(QFile::link(theirs, mine));
        for (const auto &owner : {Owner::of(mine), std::shared_ptr<Owner>()}) {
            FakeController c(mine, fast, owner);
            QCOMPARE(c.state(), QStringLiteral("blocked"));
            QVERIFY2(c.blocked().contains(QStringLiteral("is a link")) && c.blocked().contains(mine), qPrintable(c.blocked()));
            c.unlock(pass);
            QVERIFY(!c.busy());
        }
        QCOMPARE(QDir(theirs).entryList(QDir::Files), QStringList{QStringLiteral("vault.json")});
        QCOMPARE(QFile::permissions(theirs), rights);
    }

    // The lock file goes while the vault is open: it closes by itself, and nothing works before a new start.
    void aLostLockClosesTheVault()
    {
        QTemporaryDir dir;
        const QString vault = dir.filePath(QStringLiteral("vault.json")), state = dir.filePath(QStringLiteral("state.json"));
        QByteArray vaultBefore, stateBefore;
        {
            FakeController c(dir.path(), fast, Owner::of(dir.path()));
            Theme theme(dir.filePath(QStringLiteral("theme.ini")));
            QQmlApplicationEngine engine;
            engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
            engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
            engine.setInitialProperties({{QStringLiteral("width"), 360}, {QStringLiteral("height"), 720}});
            engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
            auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            QVERIFY(window);
            setUp(c);
            QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/Bank?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
            vaultBefore = bytes(vault);
            stateBefore = bytes(state);
            QVERIFY(QFile::remove(dir.filePath(QStringLiteral("kyauth.lock"))));
            QTRY_COMPARE(c.state(), QStringLiteral("blocked")); // within a second or so
            QVERIFY(!c.m_vault);
            QVERIFY(c.accounts().isEmpty() && c.notice().isEmpty());
            QTRY_VERIFY(item(window, "blocked"));
            QVERIFY(item(window, "blocked")->property("text").toString().contains(QStringLiteral("deleted or replaced")));
            if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE_DIR")) {
                QTest::qWait(100);
                window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR") + QStringLiteral("/lost-lock.png"));
            }
            c.unlock(pass);
            c.createPasscode(pass, pass);
            c.eraseUnreadable();
            QVERIFY(!c.busy());
            QVERIFY(!c.saveState());
            QCOMPARE(bytes(vault), vaultBefore);
            QCOMPARE(bytes(state), stateBefore);
        }

        // The same while a passcode is being checked, and before any tick.
        for (const char *what : {"unlock", "before"}) {
            FakeController next(dir.path(), fast, Owner::of(dir.path()));
            next.m_ticker.stop();
            QCOMPARE(next.state(), QStringLiteral("locked"));
            const bool before = QByteArray(what) == "before";
            if (before)
                QVERIFY(QFile::remove(dir.filePath(QStringLiteral("kyauth.lock"))));
            next.unlock(pass);
            QCOMPARE(next.busy(), !before);
            if (!before)
                QVERIFY(QFile::remove(dir.filePath(QStringLiteral("kyauth.lock"))));
            QTRY_VERIFY(!next.busy());
            QCOMPARE(next.state(), QStringLiteral("blocked"));
            QVERIFY(!next.m_vault);
        }
        QCOMPARE(bytes(vault), vaultBefore);
        // And while the first vault is being made.
        QTemporaryDir empty;
        FakeController first(empty.path(), fast, Owner::of(empty.path()));
        first.createPasscode(pass, pass);
        QVERIFY(first.busy() && QFile::remove(empty.filePath(QStringLiteral("kyauth.lock"))));
        QTRY_VERIFY(!first.busy());
        QCOMPARE(first.state(), QStringLiteral("blocked"));
        QVERIFY(!QFile::exists(empty.filePath(QStringLiteral("vault.json"))));
    }

    // Another copy's vault that could not be put back is named, also where a save says nothing by itself.
    void aVaultKeptAsideIsNamed()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        c.saySaved({Result::Beside, 0, QStringLiteral("/x/vault.json.other-copy")}, QStringLiteral("Added Bank."), "success");
        QVERIFY2(c.notice().startsWith(QStringLiteral("Added Bank.")) && c.notice().contains(QStringLiteral("/x/vault.json.other-copy")), qPrintable(c.notice()));
        QCOMPARE(c.noticeKind(), QStringLiteral("warning"));
    }

    // The passcode opens the file, but there is no vault inside: saving would write over what is there.
    void unknownContentsAreNeverWrittenOver()
    {
        QTemporaryDir dir;
        const QString vault = dir.filePath(QStringLiteral("vault.json"));
        QVERIFY(Vault::create(vault, pass, fast));
        const QByteArray before = bytes(vault);
        FakeController c(dir.path(), fast);
        c.unlock(pass);
        QTRY_VERIFY(!c.busy());
        QCOMPARE(c.state(), QStringLiteral("locked"));
        QVERIFY(c.vaultUnreadable());
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures);
        QCOMPARE(bytes(vault), before);
    }

    // Two copies cannot run in one folder, but the folder can be replaced at its path. Then a second copy
    // may own the new one, so this one writes and erases nothing there.
    void replacedFolderIsLeftAlone()
    {
        QTemporaryDir home;
        const QString path = home.filePath(QStringLiteral("app")), vault = path + QStringLiteral("/vault.json");
        FakeController c(path, fast);
        setUp(c);
        pair(c);
        QVERIFY(QDir().rename(path, home.filePath(QStringLiteral("moved"))) && QDir().mkpath(path));
        QVERIFY(put(vault, "the other copy's"));
        QVERIFY(!c.addAccount(QStringLiteral("otpauth://totp/Bank:alice?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QVERIFY2(c.notice().contains(QStringLiteral("was replaced")), qPrintable(c.notice()));
        QCOMPARE(c.accounts().size(), 0);
        // Half done: the server removed the phone, and the phone still says it is paired. So does a pairing.
        c.unpair();
        c.requests.last().done(204, {});
        QVERIFY(!c.pairing().isEmpty());
        QVERIFY2(c.notice().contains(QStringLiteral("still holds the pairing")), qPrintable(c.notice()));
        QVERIFY2(c.notice().contains(QStringLiteral("was replaced")), qPrintable(c.notice()));
        c.pair(pairingCode(server));
        const QByteArray body = "{\"success\":true,\"deviceId\":\"d2\",\"device\":{\"userId\":\"u1\"}}";
        c.requests.last().done(200, body, pairingReplyProof(pairingKey(pairingToken), server, c.requests.last().raw, body));
        QVERIFY2(c.notice().contains(QStringLiteral("paired this phone, but")), qPrintable(c.notice()));
        QVERIFY(!c.saveState());
        QVERIFY(!c.wipe(QStringLiteral("Erased."), "info", {}));
        QVERIFY2(c.notice().contains(QStringLiteral("Could not erase")), qPrintable(c.notice()));
        QCOMPARE(QDir(path).entryList(QDir::Files), QStringList{QStringLiteral("vault.json")});
        QCOMPARE(bytes(vault), QByteArray("the other copy's"));
    }

    // The count of wrong passcodes could not be reset on the disk: it is tried again.
    void resetCountReachesTheDisk()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        const QString state = dir.filePath(QStringLiteral("state.json"));
        QVERIFY(QFile::remove(state) && QDir().mkpath(state)); // nothing can be saved there
        c.m_failures = 4;
        QVERIFY(!c.resetFailures());
        QVERIFY(QDir().rmdir(state));
        QTRY_VERIFY(QFile::exists(state));
        QCOMPARE(QJsonDocument::fromJson(bytes(state)).object().value(QStringLiteral("failures")).toInt(-1), 0);
    }

    // An account this version cannot read is counted, shown and kept as it is.
    void unreadableAccountsAreCounted()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        setUp(c);
        QTest::qWait(60);
        QCOMPARE(c.unreadableAccounts(), 0);
        QVERIFY(!item(window, "unreadableAccounts"));
        const QJsonArray strange{QJsonObject{{QStringLiteral("id"), QStringLiteral("x")}, {QStringLiteral("kind"), QStringLiteral("hotp")}},
                                 QStringLiteral("not even an object")};
        const QJsonObject mine = parseOtpauth(QStringLiteral("otpauth://totp/Bank:alice?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"))->toJson();
        c.m_vault->data.insert(QStringLiteral("totp"), QJsonArray{strange.at(0), strange.at(1), mine});
        QVERIFY(c.m_vault->save());
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.accounts().size(), 1);
        QCOMPARE(c.unreadableAccounts(), 2);
        QTRY_VERIFY(item(window, "unreadableAccounts"));
        QCOMPARE(item(window, "unreadableAccounts")->property("word").toString(), QStringLiteral("2 accounts cannot be read"));
        window->resize(360, 720);
        QTest::qWait(100);
        QQuickItem *said = item(window, "unreadableAccounts");
        QVERIFY(said->mapToScene(QPointF()).x() >= 0 && said->mapToScene(QPointF(said->width(), 0)).x() <= 360);
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE"))
            window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE"));
        c.removeAccount(c.accounts().first().toMap().value(QStringLiteral("id")).toString());
        const auto stored = Vault::open(dir.filePath(QStringLiteral("vault.json")), pass);
        QVERIFY(stored);
        QCOMPARE(stored->data.value(QStringLiteral("totp")).toArray(), (QJsonArray{strange.at(0), strange.at(1), mine}));
        c.lock();
        QCOMPARE(c.unreadableAccounts(), 0);
    }

    // A key derivation that fails (scrypt out of memory) checked nothing, so it is never counted.
    void failedDerivationIsNotCounted()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), ScryptParams{1u << 17, 8, 1}); // needs 128 MiB
        setUp(c);
        c.lock();
        rlimit before{};
        QVERIFY(getrlimit(RLIMIT_AS, &before) == 0);
        for (int i = 0; i < kWipeAfterFailures + 1; ++i) {
            QFile status(QStringLiteral("/proc/self/status"));
            QVERIFY(status.open(QIODevice::ReadOnly));
            const QByteArray s = status.readAll();
            const int at = s.indexOf("VmSize:");
            QVERIFY(at >= 0);
            const rlim_t vm = s.mid(at + 7, s.indexOf('\n', at) - at - 7).replace("kB", "").trimmed().toULongLong() * 1024;
            rlimit tight = before;
            tight.rlim_cur = vm + (96u << 20); // room for a thread, not for scrypt
            QVERIFY(setrlimit(RLIMIT_AS, &tight) == 0);
            c.unlock(pass);
            QTRY_VERIFY(!c.busy());
            QVERIFY(setrlimit(RLIMIT_AS, &before) == 0);
            QCOMPARE(c.state(), QStringLiteral("locked"));
            QVERIFY(c.notice().contains(QStringLiteral("not counted")));
            QCOMPARE(c.attemptsLeft(), kWipeAfterFailures);
            QCOMPARE(c.retryIn(), 0);
        }
        QVERIFY(QFile::exists(dir.filePath(QStringLiteral("vault.json"))));
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
    }

    // Counts left over from an erased or deleted vault do not carry into a new one.
    void newVaultStartsWithEveryAttempt()
    {
        QTemporaryDir dir;
        QVERIFY(put(dir.filePath(QStringLiteral("state.json")),
                                QJsonDocument(QJsonObject{{QStringLiteral("failures"), 4},
                                                          {QStringLiteral("lastFailureMs"),
                                                           double(QDateTime::currentMSecsSinceEpoch())}}).toJson()));
        {
            FakeController first(dir.path(), fast);
            QCOMPARE(first.state(), QStringLiteral("setup"));
            setUp(first);
        } // restarted before any unlock: the reset must already be on disk
        FakeController c(dir.path(), fast);
        QCOMPARE(c.state(), QStringLiteral("locked"));
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures);
        QCOMPARE(c.retryIn(), 0);
        c.unlock(QStringLiteral("999999x"));
        QTRY_VERIFY(!c.busy());
        QCOMPARE(c.state(), QStringLiteral("locked"));
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures - 1);
        QVERIFY(QFile::exists(dir.filePath(QStringLiteral("vault.json"))));
    }

    // A notice can name an account, so locking clears it.
    void lockClearsNotice()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/Bank:alice?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QVERIFY(c.notice().contains(QStringLiteral("alice")));
        c.lock();
        QVERIFY(c.notice().isEmpty());
    }

    // Display names come from ky-ui's brand-build.json, never a hard-coded KyAuth.
    void displayNamesComeFromBrandBuild()
    {
        QFile f(QStringLiteral(KYAUTH_BRAND_DIR "/brand-build.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject products = QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("products")).toObject();
        const auto native = [&](const char *id) {
            return products.value(QLatin1String(id)).toObject().value(QStringLiteral("native")).toObject()
                .value(QStringLiteral("name")).toString();
        };
        QCOMPARE(Controller::brandName(), native("kyauth"));
        QCOMPARE(Controller::identityName(), native("kyidentity"));

        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.lock();
        c.unlock(QStringLiteral("999999x"));
        QTRY_VERIFY(!c.busy());
        QCOMPARE(c.notice(), QStringLiteral("Wrong passcode. %1 attempt(s) left before %2 erases its data.")
                                 .arg(kWipeAfterFailures - 1).arg(native("kyauth")));

        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        QCOMPARE(engine.rootObjects().constFirst()->property("title").toString(), native("kyauth"));
        QFile qml(QStringLiteral(":/Main.qml"));
        QVERIFY(qml.open(QIODevice::ReadOnly));
        const QString source = QString::fromUtf8(qml.readAll());
        QVERIFY(!source.contains(QStringLiteral("\"KyAuth")));
        QVERIFY(!source.contains(QStringLiteral("KyIdentity")));
        QVERIFY(!source.contains(QStringLiteral("Krotri")));
    }

    // tests/data/kyauth-0.5.0 was written by v0.5.0's own Controller, with its real key derivation:
    // two accounts, and paired. Every value in it is made up.
    void oldInstallOpens()
    {
        QTemporaryDir dir;
        const auto read = [&](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        for (const char *name : {"vault.json", "state.json"})
            QVERIFY(QFile::copy(QStringLiteral(KYAUTH_OLD_DATA "/") + QLatin1String(name), dir.filePath(QLatin1String(name))));
        const QByteArray vault = read(dir.filePath(QStringLiteral("vault.json")));

        FakeController c(dir.path(), ScryptParams{}); // the file says which key derivation
        QCOMPARE(c.state(), QStringLiteral("locked"));
        c.unlock(QStringLiteral("old passcode 0.5.0"));
        QTRY_COMPARE_WITH_TIMEOUT(c.state(), QStringLiteral("unlocked"), 30000);

        const QVariantList accounts = c.accounts();
        QCOMPARE(accounts.size(), 2);
        QVERIFY(accounts.at(0).toMap().value(QStringLiteral("title")).toString().contains(QStringLiteral("Example Mail")));
        QVERIFY(accounts.at(1).toMap().value(QStringLiteral("title")).toString().contains(QStringLiteral("Example Bank")));
        const QJsonArray stored = c.m_vault->data.value(QStringLiteral("totp")).toArray();
        const auto entry = TotpEntry::fromJson(stored.at(0).toObject());
        QVERIFY(entry);
        QCOMPARE(entry->secret, QByteArray("12345678901234567890")); // RFC 6238's
        QCOMPARE(c.pairing().value(QStringLiteral("server")).toString(), server);
        QCOMPARE(c.pairing().value(QStringLiteral("userId")).toString(), QStringLiteral("u1"));
        QCOMPARE(c.pairing().value(QStringLiteral("username")).toString(), QStringLiteral("alice"));
        QCOMPARE(c.m_latestToken, QStringLiteral("https://push.example.net/old"));
        QCOMPARE(c.m_upToken, QStringLiteral("5f0c7e0e-3d2f-4c39-9a57-0d8f5b2f6f11"));
        QVERIFY(!c.readOnly());
        QVERIFY(c.requests.isEmpty()); // the server already has this push registration
        QCOMPARE(read(dir.filePath(QStringLiteral("vault.json"))), vault);

        // A sign-in sent to the old pairing can be answered with its key.
        c.handlePushBody(challengePush(c, "c1"));
        c.approve(QStringLiteral("c1"), QStringLiteral("42"));
        QCOMPARE(c.requests.size(), 1);
        QCOMPARE(c.requests.first().url, server + QStringLiteral("/api/mfa/push/respond"));
        QVERIFY(!c.requests.first().body.value(QStringLiteral("signature")).toString().isEmpty());
    }

    void wrongPasscodeCountsDown()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.lock();
        c.unlock(QStringLiteral("999999x"));
        QTRY_VERIFY(!c.busy());
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures - 1);
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.attemptsLeft(), kWipeAfterFailures);
    }

    // After the clock moves back, the delay counts down from now instead of freezing.
    void retryDelayCountsDownAfterClockGoesBack()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        setUp(c);
        c.lock();
        b.m_failures = 2;
        b.m_lastFailureMs = QDateTime::currentMSecsSinceEpoch() + 86400000;
        QCOMPARE(c.retryIn(), retryDelaySeconds(2));
        QTRY_VERIFY_WITH_TIMEOUT(c.retryIn() < retryDelaySeconds(2), 4000);
        QTRY_COMPARE_WITH_TIMEOUT(c.retryIn(), 0, 8000);
    }

    // Issuers choose the key length: 80 bits works with a warning, a typed setup key works too.
    void shortSetupKeyAddsWithWarning()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        QVERIFY(!c.addKey(QStringLiteral(" "), QStringLiteral("JBSWY3DPEHPK3PXP")));
        QVERIFY(!c.addKey(QStringLiteral("Too short"), QStringLiteral("JBSWY3DPEHPK3PX")));
        QVERIFY(c.addKey(QStringLiteral("GitHub: alice"), QStringLiteral("jbsw y3dp ehpk 3pxp")));
        QCOMPARE(c.accounts().size(), 1);
        const QVariantMap a = c.accounts().first().toMap();
        QCOMPARE(a.value(QStringLiteral("title")).toString(), QStringLiteral("GitHub (alice)"));
        QVERIFY(a.value(QStringLiteral("shortKey")).toBool());
        QVERIFY(!a.value(QStringLiteral("requiresReenrolment")).toBool());
        QCOMPARE(a.value(QStringLiteral("code")).toString().size(), 7); // "123 456"
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/Strong?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QVERIFY(!c.accounts().last().toMap().value(QStringLiteral("shortKey")).toBool());
    }

    // QR pairing proves the token without sending it and saves only a reply that proves it back.
    void qrPairingProof_data()
    {
        QTest::addColumn<QString>("reply"); // "valid", "tampered" or "missing"
        QTest::newRow("valid") << QStringLiteral("valid");
        QTest::newRow("tampered") << QStringLiteral("tampered");
        QTest::newRow("missing") << QStringLiteral("missing");
    }
    void qrPairingProof()
    {
        QFETCH(QString, reply);
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        const QString token = QStringLiteral("00112233445566778899aabbccddeeff0011223344556677");
        c.pair(QStringLiteral("{\"type\":\"kyidentity_device_pairing\",\"serverUrl\":\"https://ID.example.com/\","
                              "\"pairingToken\":\"%1\",\"userId\":\"u1\",\"username\":\"alice\"}").arg(token));
        QCOMPARE(c.requests.size(), 1);
        const FakeController::Request r = c.requests.at(0);
        QVERIFY(!r.raw.contains(token.toLatin1()));
        QVERIFY(!r.body.contains(QStringLiteral("pairingToken")));
        QVERIFY(!r.body.contains(QStringLiteral("pinCode")));
        QCOMPARE(r.body.value(QStringLiteral("userId")).toString(), QStringLiteral("u1"));
        const QByteArray key = pairingKey(token);
        QCOMPARE(r.proof, pairingProof(key, server, r.raw));

        const QByteArray body = "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}\n";
        const QByteArray proof = pairingReplyProof(key, server, r.raw, body);
        if (reply == QLatin1String("valid")) {
            r.done(200, body, proof);
            QCOMPARE(c.pairing().value(QStringLiteral("username")).toString(), QStringLiteral("alice"));
            QCOMPARE(c.noticeKind(), QStringLiteral("success"));
            return;
        }
        if (reply == QLatin1String("tampered"))
            r.done(200, QByteArray(body).replace("\"d1\"", "\"d6\""), proof);
        else
            r.done(200, body);
        QVERIFY(c.pairing().isEmpty());
        QCOMPARE(c.notice(), QStringLiteral("The server's pairing reply could not be verified."));
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QVERIFY(c.pairing().isEmpty()); // nothing reached the vault file either
    }

    // PIN pairing is unchanged: the PIN in the body, no proof either way.
    void pinPairingUnchanged()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        c.pair(QStringLiteral("kyidentity://native-pair?srv=https%3A%2F%2Fid.example.com&pin=123456&uid=u1&user=alice"));
        QCOMPARE(c.requests.size(), 1);
        const FakeController::Request r = c.requests.at(0);
        QVERIFY(r.proof.isEmpty());
        QCOMPARE(r.body.value(QStringLiteral("pinCode")).toString(), QStringLiteral("123456"));
        QCOMPARE(r.body.value(QStringLiteral("userId")).toString(), QStringLiteral("u1"));
        QVERIFY(!r.body.contains(QStringLiteral("pairingToken")));
        r.done(200, "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}");
        QCOMPARE(c.pairing().value(QStringLiteral("username")).toString(), QStringLiteral("alice"));
    }

    // Answered just before a lock: the requeued push must not come back after unlocking.
    void answeredBeforeLockDoesNotReturn()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        setUp(c);
        pair(c);
        b.handlePushBody(challengePush(c, "c1"));
        const QByteArray again = challengePush(c, "c1"); // the server re-sends it, freshly encrypted
        c.deny(QStringLiteral("c1"));
        QCOMPARE(c.requests.size(), 1);
        c.lock(); // the user switched away before the reply
        c.requests.at(0).done(200, "{\"success\":false}");
        b.handlePushBody(again);
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QVERIFY(c.challenge().isEmpty());
    }

    // The server did not decide: the request stays so the user can answer again.
    void unavailableServerKeepsRequest()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        setUp(c);
        pair(c);
        b.handlePushBody(challengePush(c, "c1"));
        for (int status : {503, 429}) {
            c.deny(QStringLiteral("c1"));
            c.requests.last().done(status, {});
            QCOMPARE(c.challenge().value(QStringLiteral("id")).toString(), QStringLiteral("c1"));
        }
        c.deny(QStringLiteral("c1"));
        c.requests.last().done(409, "{\"error\":\"already answered\"}");
        QVERIFY(c.challenge().isEmpty());
    }

    // A full queue keeps the newest push, which is the one the user is waiting for.
    void fullQueueKeepsNewestPush()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        setUp(c);
        pair(c);
        QList<QByteArray> pushes;
        for (int i = 1; i <= 9; ++i)
            pushes.append(challengePush(c, QByteArray("c" + QByteArray::number(i)).constData()));
        c.lock();
        for (const QByteArray &p : pushes)
            b.handlePushBody(p);
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.challenge().value(QStringLiteral("id")).toString(), QStringLiteral("c9"));
    }

    // The real QML: a typed setup key asks for a name and adds the account.
    void addSheetTakesASetupKey()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        setUp(c);
        QObject *root = engine.rootObjects().constFirst();
        QObject *field = nullptr;
        QTRY_VERIFY((field = root->findChild<QObject *>(QStringLiteral("otpUri"))));
        QObject *name = root->findChild<QObject *>(QStringLiteral("keyName"));
        QObject *add = root->findChild<QObject *>(QStringLiteral("addAccountButton"));
        QVERIFY(name && add);
        field->setProperty("text", QStringLiteral("otpauth://totp/A?secret=JBSWY3DPEHPK3PXP"));
        QVERIFY(!name->property("needed").toBool()); // a link names itself
        field->setProperty("text", QStringLiteral("JBSW Y3DP EHPK 3PXP"));
        QVERIFY(name->property("needed").toBool());
        QVERIFY(!add->property("enabled").toBool());
        name->setProperty("text", QStringLiteral("Forge"));
        QVERIFY(add->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        QCOMPARE(c.accounts().size(), 1);
        QCOMPARE(c.accounts().first().toMap().value(QStringLiteral("title")).toString(), QStringLiteral("Forge"));
    }

    // The real QML on phones, both ways up: nothing runs off
    // the side, controls are big enough to touch, and the signed-out pages end with the legal lines.
    // KYAUTH_TEST_CAPTURE_DIR=<dir> also saves each page, light and dark.
    void everyPageFits_data()
    {
        QTest::addColumn<QSize>("size");
        QTest::addColumn<bool>("sideways");
        QTest::newRow("phone") << QSize(360, 720) << false;
        QTest::newRow("phone on its side") << QSize(720, 360) << true;
        QTest::newRow("small phone on its side") << QSize(640, 360) << true;
        QTest::newRow("phone with its keyboard up") << QSize(360, 430) << false;
    }

    void everyPageFits()
    {
        // Walks through the pages at one phone size: first run, connecting, a request, settings, locked.
        // CHECK_PAGE fails when something leaves the screen, a control is under 44 px, a text is cut
        // short, or the legal lines are not where they belong. KYAUTH_TEST_CAPTURE_DIR saves pictures.
        QFETCH(QSize, size);
        QFETCH(bool, sideways);
        const QString captures = qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR");
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&warnings](const QList<QQmlError> &list) {
            for (const QQmlError &e : list)
                warnings << e.toString();
        });
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.setInitialProperties({{QStringLiteral("width"), size.width()}, {QStringLiteral("height"), size.height()}});
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QCOMPARE(window->size(), size);
        QCOMPARE(window->property("sideways").toBool(), sideways);

        const auto check = [&](const char *page) {
            QTest::qWait(60); // layouts settle over a polish or two
            QStringList bad;
            const std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (!item->isVisible())
                    return;
                const QString text = item->property("text").toString();
                const bool control = item->inherits("QQuickAbstractButton") || item->inherits("QQuickTextField")
                                     || item->activeFocusOnTab();
                if (control || !text.isEmpty()) {
                    const QRectF box = item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
                    const QString what = QStringLiteral("%1: %2 \"%3\" ").arg(QLatin1String(page), item->objectName(), text.left(40));
                    if (box.left() < -0.5 || box.right() > size.width() + 0.5)
                        bad << what + QStringLiteral("spans x %1 to %2").arg(box.left()).arg(box.right());
                    if (control && (box.height() < 44 || box.width() < 44))
                        bad << what + QStringLiteral("is only %1x%2").arg(box.width()).arg(box.height());
                    if (item->property("truncated").toBool() && item->objectName() != QLatin1String("accountTitle"))
                        bad << what + QStringLiteral("is cut short");
                }
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(window->contentItem());
            if (QQuickItem *line = item(window, "operatorLine")) {
                QQuickItem *eula = item(window, "eulaLink");
                QCOMPARE(eula != nullptr, bool(KY_BRAND_KROTRI));
                if (eula) {
                    const qreal bottom = eula->mapToScene(QPointF(0, eula->height())).y(), top = line->mapToScene(QPointF()).y();
                    if (bottom > top + 0.5 || top - bottom > 1)
                        bad << QStringLiteral("%1: the legal links are not directly above the operator line").arg(QLatin1String(page));
                }
                if (line->property("lineCount").toInt() != 1)
                    bad << QStringLiteral("%1: the operator line wraps").arg(QLatin1String(page));
            }
            QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QLatin1Char('\n'))));
            if (captures.isEmpty())
                return;
            for (const char *mode : {"dark", "light"}) {
                theme.setMode(QLatin1String(mode));
                QTest::qWait(30);
                QVERIFY(window->grabWindow().save(QStringLiteral("%1/%2-%3x%4-%5.png").arg(captures, QLatin1String(page))
                                                      .arg(size.width()).arg(size.height()).arg(QLatin1String(mode))));
            }
        };
#define CHECK_PAGE(name) check(name); if (QTest::currentTestFailed()) return

        CHECK_PAGE("setup");
        setUp(c);
        CHECK_PAGE("vault-empty");
        for (const char *uri : {"otpauth://totp/GitHub:alice%40example.com?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ&issuer=GitHub",
                                "otpauth://totp/Example%20Bank:alice?secret=GEZDGNBVGY3TQOJQ&issuer=Example%20Bank&digits=8",
                                "otpauth://totp/A%20service%20with%20a%20name%20far%20too%20long%20to%20fit:alice.longname%40mail.example.com?secret=MZXW6YTBOI2DGNBVGY3TQOJQGEZDGNBV"})
            QVERIFY(c.addAccount(QLatin1String(uri)));
        c.clearNotice();
        for (const char *page : {"settings", "appearance", "about", "connect", "vault"}) {
            window->setProperty("page", QLatin1String(page));
            CHECK_PAGE(page);
        }
        QVERIFY(QMetaObject::invokeMethod(item(window, "addButton"), "clicked"));
        QTRY_VERIFY(item(window, "otpUri"));
        item(window, "otpUri")->forceActiveFocus();
        item(window, "otpUri")->setProperty("text", QStringLiteral("JBSWY3DPEHPK3PXP"));
        QTest::qWait(60);
        QQuickItem *field = item(window, "otpUri");
        QVERIFY(field->mapToScene(QPointF()).y() >= 0 && field->mapToScene(QPointF(0, field->height())).y() <= size.height());
        CHECK_PAGE("add");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!item(window, "otpUri"));

        window->setProperty("page", QStringLiteral("connect"));
        QTRY_VERIFY(item(window, "pairCode"));
        if (Controller::krotri()) {
            QVERIFY(QMetaObject::invokeMethod(item(window, "connectSelfHosted"), "picked"));
            CHECK_PAGE("connect-selfhosted");
        }
        for (const char *host : {"id.krotri.app", "id.a-rather-long-host-name.example.com:8443"}) {
            item(window, "pairCode")->setProperty("text", pairingCode(QStringLiteral("https://") + QLatin1String(host)));
            QVERIFY(QMetaObject::invokeMethod(item(window, "pairButton"), "clicked"));
            QTRY_VERIFY(item(window, "confirmQuestion"));
            CHECK_PAGE(host[3] == 'k' ? "confirm-krotri" : "confirm-selfhosted");
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!item(window, "confirmQuestion"));
        }
        window->setProperty("page", QStringLiteral("vault"));

        pair(c);
        c.handlePushBody(challengePush(c, "c1"));
        QTRY_VERIFY(!c.challenge().isEmpty());
        QTest::qWait(300);
        for (const char *mode : {"dark", "light"}) {
            theme.setMode(QLatin1String(mode));
            QTest::qWait(60);
            if (!captures.isEmpty())
                QVERIFY(window->grabWindow().save(QStringLiteral("%1/request-%2x%3-%4.png").arg(captures).arg(size.width())
                                                      .arg(size.height()).arg(QLatin1String(mode))));
        }
        // Tabs sit below, or down the left side.
        const QPointF first = item(window, "nav_vault")->mapToScene(QPointF()), last = item(window, "nav_settings")->mapToScene(QPointF());
        const QPointF step = last - first;
        QVERIFY(sideways ? step.y() > 1 && qAbs(step.x()) < 0.5 : step.x() > 1 && qAbs(step.y()) < 0.5);
        c.lock();
        CHECK_PAGE("lock");
#undef CHECK_PAGE
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QLatin1Char('\n'))));
    }

    // The real QML without a pointer: Tab reaches the codes, Enter copies, Delete asks first.
    void keyboardReachesTheCodes()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        setUp(c);
        QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/x:a?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ")));
        QTRY_VERIFY(item(window, "accountCard"));
        const auto onCard = [window] { return window->activeFocusItem() == item(window, "accountCard"); };
        for (int i = 0; i < 12 && !onCard(); ++i)
            QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(onCard());
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(QGuiApplication::clipboard()->text().size(), 6);
        QTest::keyClick(window, Qt::Key_Delete);
        QTRY_VERIFY(item(window, "confirmQuestion"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!item(window, "confirmQuestion"));
        QCOMPARE(c.accounts().size(), 1);

        c.lock();
        QTRY_VERIFY(item(window, "passcode") && item(window, "passcode")->hasActiveFocus());
        for (const char ch : {'w','r','o','n','g','1'})
            QTest::keyClick(window, ch);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!c.busy() && c.attemptsLeft() == kWipeAfterFailures - 1);
        QTRY_VERIFY(item(window, "passcode")->hasActiveFocus()); // ready to type again
    }

    void connectShowsTheServerFirst_data()
    {
        QTest::addColumn<QString>("server");
        QTest::addColumn<QString>("shown");  // empty: refused
        QTest::addColumn<bool>("krotriApp");
        QTest::newRow("Krotri") << QStringLiteral("https://id.krotri.app") << QStringLiteral("https://id.krotri.app") << true;
        QTest::newRow("Krotri staging") << QStringLiteral("https://id.staging.krotri.app/") << QStringLiteral("https://id.staging.krotri.app") << true;
        QTest::newRow("self-hosted") << QStringLiteral("https://ID.example.com:8443") << QStringLiteral("https://id.example.com:8443") << false;
        QTest::newRow("look-alike suffix") << QStringLiteral("https://id.krotri.app.example.com") << QStringLiteral("https://id.krotri.app.example.com") << false;
        QTest::newRow("look-alike prefix") << QStringLiteral("https://notkrotri.app") << QStringLiteral("https://notkrotri.app") << false;
        QTest::newRow("look-alike letters") << QString::fromUtf8("https://id.kr\xd0\xbetri.app") << QStringLiteral("https://id.xn--krtri-kye.app") << false;
        QTest::newRow("http") << QStringLiteral("http://id.example.com") << QString() << false;
        QTest::newRow("http Krotri") << QStringLiteral("http://id.krotri.app") << QString() << false;
        QTest::newRow("name in the address") << QStringLiteral("https://id.krotri.app@example.com") << QString() << false;
        QTest::newRow("no server") << QString() << QString() << false;
    }

    // The real QML, both brands: any https server pairs, but only after its address was shown and
    // confirmed. A refused code never gets that far.
    void connectShowsTheServerFirst()
    {
        QFETCH(QString, server);
        QFETCH(QString, shown);
        QFETCH(bool, krotriApp);
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        setUp(c);
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        window->setProperty("page", QStringLiteral("connect"));
        QTRY_VERIFY(item(window, "pairCode"));
        QCOMPARE(item(window, "connectSelfHosted") != nullptr, Controller::krotri());
        const auto enter = [&] {
            item(window, "pairCode")->setProperty("text", pairingCode(server));
            QMetaObject::invokeMethod(item(window, "pairButton"), "clicked");
        };
        enter();
        if (shown.isEmpty()) {
            QCOMPARE(c.noticeKind(), QStringLiteral("danger"));
            QVERIFY(!item(window, "confirmQuestion"));
            c.pair(pairingCode(server)); // nor when asked directly
            QCOMPARE(c.requests.size(), 0);
            return;
        }
        QTRY_VERIFY(item(window, "confirmQuestion"));
        const QString question = item(window, "confirmQuestion")->property("text").toString();
        QVERIFY2(question.contains(QStringLiteral(" %1?\n").arg(shown)), qPrintable(question));
        QVERIFY2(question.contains(QStringLiteral("\nUser ID: u1\nName in the code, not verified: alice\n")), qPrintable(question));
        QCOMPARE(question.contains(QStringLiteral("Krotri Account")), Controller::krotri() && krotriApp);
        QCOMPARE(question.contains(QStringLiteral("self-hosted")), Controller::krotri() && !krotriApp);
        QCOMPARE(c.requests.size(), 0); // nothing sent before the answer
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!item(window, "confirmQuestion"));
        QCOMPARE(c.requests.size(), 0);

        enter();
        QTRY_VERIFY(item(window, "confirmVerb"));
        QVERIFY(QMetaObject::invokeMethod(item(window, "confirmVerb"), "clicked"));
        QCOMPARE(c.requests.size(), 1);
        const FakeController::Request r = c.requests.at(0);
        const QByteArray key = pairingKey(pairingToken), body = "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}";
        const QString origin = originOf(server);
        QCOMPARE(r.proof, pairingProof(key, origin, r.raw));
        r.done(200, body, pairingReplyProof(key, origin, r.raw, body));
        QCOMPARE(c.pairing().value(QStringLiteral("server")).toString(), origin);
        QCOMPARE(window->property("page").toString(), QStringLiteral("settings"));
        c.unpair();
        c.requests.last().done(204, {});
        QVERIFY2(c.notice().contains(origin) && !c.notice().contains(Controller::identityName()), qPrintable(c.notice()));
    }

    // The real QML: nothing typed is lost or ignored while the app works or after a no.
    void typedTextSurvives()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        // The vault is made with the first text, so a change meanwhile must not look accepted.
        QTRY_VERIFY(item(window, "newPasscode"));
        QVERIFY(item(window, "newPasscode")->isEnabled());
        c.setBusy(true);
        QVERIFY(!item(window, "newPasscode")->isEnabled());
        c.setBusy(false);
        setUp(c);

        window->setProperty("page", QStringLiteral("connect"));
        QTRY_VERIFY(item(window, "pairCode"));
        QQuickItem *code = item(window, "pairCode");
        code->setProperty("text", QStringLiteral("mistyped"));
        QVERIFY(QMetaObject::invokeMethod(item(window, "pairButton"), "clicked"));
        QCOMPARE(c.noticeKind(), QStringLiteral("danger"));
        QCOMPARE(code->property("text").toString(), QStringLiteral("mistyped"));
        const QString good = pairingCode(server);
        code->setProperty("text", good);
        c.setBusy(true);
        QVERIFY(QMetaObject::invokeMethod(code, "accepted")); // Enter asks nothing it could not do
        QTest::qWait(60);
        QVERIFY(!item(window, "confirmQuestion"));
        c.setBusy(false);
        QVERIFY(QMetaObject::invokeMethod(code, "accepted"));
        QTRY_VERIFY(item(window, "confirmQuestion"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!item(window, "confirmQuestion"));
        QCOMPARE(code->property("text").toString(), good);
        c.lock(); // and nothing stays behind the lock
        QTRY_VERIFY(!item(window, "pairCode"));
    }

    // The account the user confirmed is the one stored; until then nothing changes.
    void confirmedAccountIsTheStoredOne_data()
    {
        QTest::addColumn<QString>("username");
        QTest::addColumn<QString>("line"); // empty: the code names nobody
        QTest::newRow("named") << QStringLiteral("alice") << QStringLiteral("Name in the code, not verified: alice");
        QTest::newRow("no name") << QString() << QString();
        QTest::newRow("name posing as the ID") << QStringLiteral("alice\nUser ID: u1")
                                               << QStringLiteral("Name in the code, not verified: alice User ID: u1");
        QTest::newRow("name with a placeholder") << QStringLiteral("%1 %2") << QStringLiteral("Name in the code, not verified: %1 %2");
    }
    void confirmedAccountIsTheStoredOne()
    {
        QFETCH(QString, username);
        QFETCH(QString, line);
        ConnectPage p(*this);
        const QJsonObject data = p.c.m_vault->data;
        const QByteArray files = p.files();
        const QString id = QStringLiteral("5f0c7e0e-3d2f-4c39-9a57-0d8f5b2f6f11");
        const QString account = QStringLiteral("User ID: ") + id + (line.isEmpty() ? QString() : QLatin1Char('\n') + line);

        p.arrives(pairingCode(server, id, username));
        QTRY_VERIFY(!p.question().isEmpty());
        QVERIFY2(p.question().contains(QStringLiteral("\n\n") + account + QStringLiteral("\n\n")), qPrintable(p.question()));
        QVERIFY(!p.question().contains(QStringLiteral("unknown")));
        QTest::qWait(1100); // past a tick
        QCOMPARE(p.c.requests.size(), 0);
        QCOMPARE(p.c.m_vault->data, data);
        QCOMPARE(p.files(), files);
        QTest::keyClick(p.window, Qt::Key_Escape);
        QTRY_VERIFY(p.question().isEmpty());
        QCOMPARE(p.files(), files);

        p.arrives(pairingCode(server, id, username));
        QTRY_VERIFY(!p.question().isEmpty());
        QVERIFY(p.confirm());
        QCOMPARE(p.c.requests.size(), 1);
        QCOMPARE(p.files(), files); // nor before the server has answered
        const FakeController::Request r = p.c.requests.at(0);
        QCOMPARE(r.body.value(QStringLiteral("userId")).toString(), id);
        const QByteArray key = pairingKey(pairingToken);
        const QByteArray body = "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"" + id.toLatin1() + "\"}}";
        r.done(200, body, pairingReplyProof(key, server, r.raw, body));
        QCOMPARE(p.c.m_vault->data.value(QStringLiteral("pairing")).toObject().value(QStringLiteral("userId")).toString(), id);
        QTRY_VERIFY(item(p.window, "pairedAs"));
        QCOMPARE(item(p.window, "pairedAs")->property("text").toString(),
                 QStringLiteral("Paired with %1.\n").arg(server) + account);
    }

    // A reply for another account stores nothing, however well it is proven.
    void otherAccountIsRefused_data()
    {
        QTest::addColumn<bool>("pin");
        QTest::addColumn<QByteArray>("user");
        QTest::newRow("QR") << false << QByteArray("\"u2\"");
        QTest::newRow("PIN") << true << QByteArray("\"u2\"");
        QTest::newRow("not text") << false << QByteArray("2");
    }
    void otherAccountIsRefused()
    {
        QFETCH(bool, pin);
        QFETCH(QByteArray, user);
        ConnectPage p(*this);
        const QJsonObject data = p.c.m_vault->data;
        const QByteArray files = p.files();
        p.c.pair(pin ? QStringLiteral("kyidentity://native-pair?srv=https%3A%2F%2Fid.example.com&pin=123456&uid=u1&user=alice")
                     : pairingCode(server));
        QCOMPARE(p.c.requests.size(), 1);
        const FakeController::Request r = p.c.requests.at(0);
        const QByteArray body = "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":" + user + "}}";
        r.done(200, body, pin ? QByteArray() : pairingReplyProof(pairingKey(pairingToken), server, r.raw, body));
        QCOMPARE(p.c.noticeKind(), QStringLiteral("danger"));
        QVERIFY2(p.c.notice().contains(QStringLiteral("did not confirm the account")), qPrintable(p.c.notice()));
        QVERIFY(p.c.pairing().isEmpty());
        QCOMPARE(p.c.m_vault->data, data);
        QCOMPARE(p.files(), files);
        QVERIFY(!p.c.busy());
    }

    // A second code never changes the question on screen, nor what Connect does.
    void secondCodeWaits()
    {
        ConnectPage p(*this);
        p.arrives(pairingCode(server));
        QTRY_VERIFY(!p.question().isEmpty());
        const QString first = p.question();
        p.arrives(pairingCode(QStringLiteral("https://other.example.net"), QStringLiteral("u2"), QStringLiteral("alice")));
        QTest::qWait(60);
        QCOMPARE(p.question(), first);
        QVERIFY(p.confirm());
        QCOMPARE(p.c.requests.size(), 1);
        QVERIFY(p.c.requests.at(0).url.startsWith(server));
        QCOMPARE(p.c.requests.at(0).body.value(QStringLiteral("userId")).toString(), QStringLiteral("u1"));
    }

    // Leaving the app or locking it drops the question; coming back neither asks nor pairs.
    void questionEndsWithTheSession_data()
    {
        QTest::addColumn<bool>("suspended");
        QTest::newRow("locked") << false;
        QTest::newRow("suspended") << true;
    }
    void questionEndsWithTheSession()
    {
        QFETCH(bool, suspended);
        ConnectPage p(*this);
        const QJsonObject data = p.c.m_vault->data;
        const QByteArray files = p.files();
        p.arrives(pairingCode(server));
        QTRY_VERIFY(!p.question().isEmpty());
        if (suspended)
            emit qGuiApp->applicationStateChanged(Qt::ApplicationSuspended);
        else
            p.c.lock();
        QCOMPARE(p.c.state(), QStringLiteral("locked"));
        QTRY_VERIFY(p.question().isEmpty());
        if (suspended)
            emit qGuiApp->applicationStateChanged(Qt::ApplicationActive);
        p.arrives(pairingCode(server)); // a code that arrives while locked
        QTest::qWait(60);
        QVERIFY(p.question().isEmpty());
        QCOMPARE(p.c.requests.size(), 0);
        QCOMPARE(p.files(), files); // before unlocking, which counts the attempt
        p.c.unlock(pass);
        QTRY_COMPARE(p.c.state(), QStringLiteral("unlocked"));
        QTest::qWait(60);
        QVERIFY(p.question().isEmpty());
        QCOMPARE(p.c.requests.size(), 0);
        QCOMPARE(p.c.m_vault->data, data);
    }

    // However long the host, its end, which says whose it is, is on screen when the question opens.
    void longHostShowsItsEnd_data()
    {
        QTest::addColumn<QSize>("size");
        QTest::newRow("phone") << QSize(360, 720);
        QTest::newRow("keyboard up") << QSize(360, 430);
        QTest::newRow("on its side") << QSize(720, 360);
    }
    void longHostShowsItsEnd()
    {
        QFETCH(QSize, size);
        const QString end = QString(63, QLatin1Char('b')) + QStringLiteral(".co.example");
        QString host = QStringLiteral("id.krotri.app.");
        while (host.size() + end.size() < 238)
            host += QStringLiteral("krotri-account.");
        host += end;
        QVERIFY(host.size() > 235 && host.size() <= 253);
        ConnectPage p(*this, size);
        p.arrives(pairingCode(QStringLiteral("https://") + host + QStringLiteral(":8443"),
                              QStringLiteral("5f0c7e0e-3d2f-4c39-9a57-0d8f5b2f6f11"), QString(100, QLatin1Char('n'))));
        QTRY_VERIFY(!p.question().isEmpty());
        QTest::qWait(100);
        QVERIFY2(p.question().contains(end + QStringLiteral(":8443?\n")), qPrintable(p.question()));
        QVERIFY2(!p.question().contains(QStringLiteral("id.krotri.app")), qPrintable(p.question()));

        QQuickItem *q = item(p.window, "confirmQuestion");
        QVERIFY(!q->property("truncated").toBool());
        // The same words in the same width, up to the end of the host, tell where that end sits.
        const QString upToEnd = p.question().left(p.question().indexOf(end) + end.size());
        const QString whole = p.question();
        q->setProperty("text", upToEnd);
        const qreal endY = q->property("contentHeight").toReal();
        QVERIFY(q->property("contentWidth").toReal() <= q->width() + 0.5);
        q->setProperty("text", whole);
        QTest::qWait(60);
        const auto y = [&](qreal inside) { return q->mapToScene(QPointF(0, inside)).y(); };
        QVERIFY2(y(0) >= 0 && y(endY) <= p.window->height() - 12, qPrintable(QStringLiteral("%1 to %2").arg(y(0)).arg(y(endY))));
        if (size.height() == 720) { // and still there next to the button that accepts it
            QQuickItem *verb = item(p.window, "confirmVerb");
            QVERIFY(verb->mapToScene(QPointF(0, verb->height())).y() <= p.window->height());
        }
        const QString captures = qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR");
        if (!captures.isEmpty())
            QVERIFY(p.window->grabWindow().save(QStringLiteral("%1/longhost-%2x%3.png").arg(captures).arg(size.width()).arg(size.height())));
    }

    // The real QML: focus never lands on something scrolled out of sight.
    void focusScrollsIntoView()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.setInitialProperties({{QStringLiteral("width"), 360}, {QStringLiteral("height"), 720}});
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        setUp(c);
        window->setProperty("page", QStringLiteral("connect"));
        QTRY_VERIFY(item(window, "pairCode"));
        QQuickItem *code = item(window, "pairCode");
        code->forceActiveFocus();
        window->resize(360, 260); // an on-screen keyboard takes the rest
        const auto seen = [window](QQuickItem *i) {
            return i->mapToScene(QPointF()).y() >= 0 && i->mapToScene(QPointF(0, i->height())).y() <= window->height();
        };
        QTRY_VERIFY(seen(code));
        window->setProperty("page", QStringLiteral("appearance"));
        QTRY_VERIFY(item(window, "pair_nord-pair"));
        QQuickItem *nord = item(window, "pair_nord-pair");
        QVERIFY(!seen(nord));
        nord->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(seen(nord));
    }

    // The real QML: a confirmation never stays over the lock screen.
    void confirmationClosesOnLock()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Theme theme(dir.filePath(QStringLiteral("theme.ini")));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("controller"), &c);
        engine.rootContext()->setContextProperty(QStringLiteral("theme"), &theme);
        engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!engine.rootObjects().isEmpty());
        setUp(c);
        QObject *confirm = engine.rootObjects().constFirst()->findChild<QObject *>(QStringLiteral("confirm"));
        QVERIFY(confirm);
        QVERIFY(QMetaObject::invokeMethod(confirm, "open"));
        QTRY_VERIFY(confirm->property("visible").toBool());
        c.lock();
        QTRY_VERIFY(!confirm->property("visible").toBool());
    }

    void unpairKeepsPairingWhenSaveFails()
    {
        if (geteuid() == 0)
            QSKIP("root ignores directory permissions");
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        pair(c);
        QVERIFY(readOnly(dir.path(), true));
        c.unpair();
        c.requests.last().done(204, {});
        QVERIFY(readOnly(dir.path(), false));
        QCOMPARE(c.pairing().value(QStringLiteral("username")).toString(), QStringLiteral("alice"));
        QVERIFY(c.notice().contains(QStringLiteral("Could not save")));
    }

    // The server goes first, with a request only this phone's key can sign.
    void unpairAsksTheServerFirst_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<QByteArray>("reply");
        QTest::addColumn<bool>("paired");
        QTest::addColumn<QString>("says");
        QTest::newRow("removed") << 204 << QByteArray() << false << QStringLiteral("removed this phone");
        QTest::newRow("needed to sign in") << 409 << QByteArray("{\"error\":\"required_factor\"}") << true << QStringLiteral("Still paired");
        QTest::newRow("another refusal") << 409 << QByteArray("{\"error\":\"x\"}") << true << QStringLiteral("did not remove this phone (409)");
        QTest::newRow("older server") << 404 << QByteArray() << true << QStringLiteral("did not remove this phone (404)");
        QTest::newRow("key not known") << 401 << QByteArray() << true << QStringLiteral("did not remove this phone (401)");
        QTest::newRow("server fault") << 502 << QByteArray() << true << QStringLiteral("may or may not have removed");
        QTest::newRow("no answer") << 0 << QByteArray() << true << QStringLiteral("may or may not have removed");
    }
    void unpairAsksTheServerFirst()
    {
        QFETCH(int, status);
        QFETCH(QByteArray, reply);
        QFETCH(bool, paired);
        QFETCH(QString, says);
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        const P256Key device = pair(c);
        c.handlePushBody(challengePush(c, "c1"));
        c.unpair();
        c.unpair(); // one at a time
        QCOMPARE(c.requests.size(), 1);
        QVERIFY(!c.pairing().isEmpty()); // the key is needed until the server has answered
        const FakeController::Request r = c.requests.at(0);
        QCOMPARE(r.verb, QByteArray("POST"));
        QCOMPARE(r.url, server + QStringLiteral("/api/notifications/native/devices/d1/revoke"));
        QCOMPARE(r.body.size(), 2);
        const auto text = deviceRevokeMessage(server, QStringLiteral("d1"), qint64(r.body.value(QStringLiteral("issuedAt")).toDouble()));
        QVERIFY(verifyDer(spkiDer(device), *text, b64(r.body.value(QStringLiteral("signature")))));
        c.approve(QStringLiteral("c1"), QStringLiteral("42")); // nothing is signed for a pairing on its way out
        QCOMPARE(c.requests.size(), 1);

        r.done(status, reply);
        QVERIFY2(c.notice().contains(says) && c.notice().contains(server), qPrintable(c.notice()));
        QCOMPARE(!c.pairing().isEmpty(), paired);
        QCOMPARE(!c.challenge().isEmpty(), paired);
        const auto stored = Vault::open(dir.filePath(QStringLiteral("vault.json")), pass);
        QCOMPARE(stored->data.contains(QStringLiteral("pairing")), paired);
        const bool open = paired && !says.startsWith(QLatin1String("Still paired"));
        QCOMPARE(c.unpairOpen(), open);
        c.forgetPairing(); // refused unless the server left it open
        QCOMPARE(c.pairing().isEmpty(), !paired || open);
        if (open)
            QVERIFY2(c.notice().contains(QStringLiteral("this phone only")) && c.notice().contains(server), qPrintable(c.notice()));
        if (!paired) { // a late push of the old pairing shows and answers nothing
            c.receivePush(challengePush(c, "c2"));
            QCOMPARE(c.notified, 0);
            c.approve(QStringLiteral("c2"), QStringLiteral("42"));
            QCOMPARE(c.requests.size(), 1);
        }
    }

    // The real QML. Without the server's yes the pairing stays, and leaving it for this phone only is a choice
    // of its own, with what it can cost.
    void unpairingWithoutAYesIsAChoice()
    {
        ConnectPage p(*this);
        pair(p.c);
        emit p.c.pairingChanged();
        QTRY_COMPARE(p.window->property("page").toString(), QStringLiteral("settings"));
        QTRY_VERIFY(item(p.window, "unpairButton"));
        QVERIFY(!item(p.window, "forgetButton"));
        const auto press = [&p](const char *name) { return QMetaObject::invokeMethod(item(p.window, name), "clicked"); };
        QVERIFY(press("unpairButton"));
        QTRY_VERIFY(item(p.window, "confirmVerb"));
        QVERIFY(p.confirm());
        QTRY_COMPARE(p.c.requests.size(), 1);
        p.c.requests.at(0).done(503, {});
        QTRY_VERIFY(item(p.window, "forgetButton"));
        QCOMPARE(item(p.window, "unpairButton")->property("text").toString(), QStringLiteral("Try again"));
        QTRY_VERIFY(!item(p.window, "confirmVerb"));
        QTest::qWait(100);
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE_DIR"))
            p.window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR") + QStringLiteral("/unpair-open.png"));
        p.c.lock(); // to look in the account, say
        p.c.unlock(pass);
        QTRY_COMPARE(p.c.state(), QStringLiteral("unlocked"));
        p.window->setProperty("page", QStringLiteral("settings"));
        QTRY_VERIFY(item(p.window, "forgetButton"));
        QVERIFY(press("forgetButton"));
        QTRY_VERIFY(item(p.window, "confirmVerb"));
        QVERIFY2(p.question().contains(QStringLiteral("you can't sign in with it any more")), qPrintable(p.question()));
        QTest::qWait(100);
        if (qEnvironmentVariableIsSet("KYAUTH_TEST_CAPTURE_DIR"))
            p.window->grabWindow().save(qEnvironmentVariable("KYAUTH_TEST_CAPTURE_DIR") + QStringLiteral("/forget.png"));
        QVERIFY(!p.c.pairing().isEmpty());
        QVERIFY(p.confirm());
        QVERIFY(p.c.pairing().isEmpty());
        QCOMPARE(p.c.requests.size(), 1);
    }

    // Locked before the server answered: the pairing is sealed, so it is still there and can be ended again.
    void unpairAfterALock()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        pair(c);
        c.unpair();
        c.lock();
        c.requests.last().done(204, {});
        QVERIFY(c.notice().contains(QStringLiteral("unpair again")));
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QVERIFY(!c.pairing().isEmpty());
        c.unpair();
        c.requests.last().done(204, {}); // the server says yes to a repeat
        QVERIFY(c.pairing().isEmpty());
    }

    // An answer without a reply may have counted, and is never called "not sent".
    void lostAnswerIsNotCalledUnsent()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        pair(c);
        const auto lost = [&c](int status) {
            c.requests.last().done(status, status == 200 ? "what?" : "");
            return c.notice().contains(QStringLiteral("may or may not have arrived"));
        };
        c.handlePushBody(challengePush(c, "c1"));
        c.approve(QStringLiteral("c1"), QStringLiteral("42"));
        QVERIFY2(lost(0), qPrintable(c.notice()));
        c.deny(QStringLiteral("c1")); // second thoughts, lost as well
        QVERIFY2(lost(502), qPrintable(c.notice()));
        c.deny(QStringLiteral("c1"));
        c.requests.last().done(429, "{\"error\":\"slow down\"}");
        QVERIFY(c.notice().contains(QStringLiteral("Not sent")));
        c.deny(QStringLiteral("c1"));
        c.requests.last().done(400, "{\"error\":\"challenge_error\"}");
        QVERIFY2(c.notice().contains(QStringLiteral("Your approval may have counted")), qPrintable(c.notice()));
        QVERIFY(c.challenge().isEmpty());

        c.handlePushBody(challengePush(c, "c2"));
        c.approve(QStringLiteral("c2"), QStringLiteral("42"));
        c.requests.last().done(400, "{\"error\":\"challenge_error\"}"); // refused at once: nothing was unsure
        QVERIFY2(c.notice().contains(QStringLiteral("Not sent")), qPrintable(c.notice()));
        c.handlePushBody(challengePush(c, "c3"));
        c.approve(QStringLiteral("c3"), QStringLiteral("42"));
        QVERIFY2(lost(200), qPrintable(c.notice()));
    }

    // The same for a pairing: the server may hold a key this phone does not have.
    void lostPairingReplySaysSo()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        c.pair(pairingCode(server));
        c.requests.last().done(0, {});
        QVERIFY2(c.notice().contains(QStringLiteral("may or may not have paired")), qPrintable(c.notice()));
        QVERIFY(c.pairing().isEmpty());
    }

    // The new address may have reached the server although no answer came. When the old one returns, the
    // phone must not take the server to know it.
    void unansweredPushUpdateIsSentAgain()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        pair(c);
        const QString old = c.m_latestToken;
        c.m_latestToken = QStringLiteral("https://push.example.net/up2");
        c.refreshPushIfNeeded();
        QCOMPARE(c.requests.size(), 1);
        c.requests.at(0).done(0, {});
        c.lock(); // what is stored counts
        c.m_latestToken = old;
        c.unlock(pass);
        QTRY_COMPARE(c.requests.size(), 2);
        QCOMPARE(c.requests.at(1).body.value(QStringLiteral("pushToken")).toString(), old);
        c.requests.at(1).done(204, {});
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QCOMPARE(c.requests.size(), 2);
    }

    // The desktop rings for a request, and for a sealed push while locked. Not for anything else.
    void onlyARequestRings()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        setUp(c);
        pair(c);
        c.receivePush("not for this phone");
        QCOMPARE(c.notified, 0);
        c.receivePush(challengePush(c, "c1"));
        QCOMPARE(c.notified, 1);
        c.deny(QStringLiteral("c1"));
        c.requests.last().done(200, "{\"success\":false}");
        c.receivePush(challengePush(c, "c1")); // answered
        QCOMPARE(c.notified, 1);
        const QByteArray later = challengePush(c, "c2");
        c.lock();
        c.receivePush(later);
        QCOMPARE(c.notified, 2);
    }

    void unansweredRequestSurvivesLockAndApproveSigns()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c; // private members are reachable as a Controller
        setUp(c);
        const P256Key device = pair(c);
        b.handlePushBody(challengePush(c, "c1"));
        QCOMPARE(c.challenge().value(QStringLiteral("purpose")).toString(), QStringLiteral("login"));

        c.lock();
        QVERIFY(c.challenge().isEmpty());
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QVERIFY2(!c.challenge().isEmpty(), "the unanswered request must come back after unlocking");

        c.approve(QStringLiteral("stale"), QStringLiteral("42"));
        QVERIFY(c.requests.isEmpty()); // not the request on screen: refused
        c.approve(QStringLiteral("c1"), QStringLiteral("42"));
        QCOMPARE(c.requests.size(), 1);
        const FakeController::Request r = c.requests.at(0);
        QCOMPARE(r.url, server + QStringLiteral("/api/mfa/push/respond"));
        QCOMPARE(r.body.value(QStringLiteral("challengeId")).toString(), QStringLiteral("c1"));
        const QByteArray signedText = QByteArray("kyidentity-push-v2|https://id.example.com|u1|d1|c1|login|")
                                    + QByteArray::number(b.m_challenge->expiresAtMs) + "|approve|42";
        QVERIFY(verifyDer(spkiDer(device), signedText, b64(r.body.value(QStringLiteral("signature")))));

        r.done(200, "{\"success\":true}");
        QVERIFY(c.challenge().isEmpty());
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));
        QVERIFY2(c.challenge().isEmpty(), "an answered request must not come back");
    }

    void refreshSkippedWhileAnsweringRunsAfterwards()
    {
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c; // private members are reachable as a Controller
        setUp(c);
        const P256Key device = pair(c);
        b.handlePushBody(challengePush(c, "c2"));
        c.deny(QStringLiteral("c2"));
        QCOMPARE(c.requests.size(), 1);

        b.m_latestToken = QStringLiteral("https://push.example.net/up2"); // the distributor moved us
        b.refreshPushIfNeeded();
        QCOMPARE(c.requests.size(), 1); // busy answering: deferred

        c.requests.at(0).done(200, "{\"success\":false}");
        QCOMPARE(c.requests.size(), 2);
        const FakeController::Request r = c.requests.at(1);
        QCOMPARE(r.verb, QByteArray("PUT"));
        QCOMPARE(r.url, server + QStringLiteral("/api/notifications/native/devices/d1/push-token"));
        QCOMPARE(r.body.value(QStringLiteral("pushToken")).toString(), QStringLiteral("https://push.example.net/up2"));
        const PushCredential now = *b.currentPush();
        auto text = pushTokenMessage(server, QStringLiteral("d1"), qint64(r.body.value(QStringLiteral("issuedAt")).toDouble()), now);
        QVERIFY(verifyDer(spkiDer(device), *text, b64(r.body.value(QStringLiteral("signature")))));

        r.done(204, {});
        QCOMPARE(c.requests.size(), 2); // acknowledged: nothing left to send
    }

    void hybridPairingSignsPushResponseAndRefresh()
    {
        if (!hybridSigAvailable())
            QSKIP("OpenSSL without ML-DSA-65 support");
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        setUp(c);
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        const QString token = QStringLiteral("00112233445566778899aabbccddeeff0011223344556677");
        c.pair(QStringLiteral("{\"type\":\"kyidentity_device_pairing\",\"serverUrl\":\"https://id.example.com\","
                              "\"pairingToken\":\"%1\",\"userId\":\"u1\",\"username\":\"alice\"}")
                   .arg(token));
        QCOMPARE(c.requests.size(), 1);
        const FakeController::Request reg = c.requests.at(0);
        const QByteArray pub = b64(reg.body.value(QStringLiteral("publicKey")));
        QCOMPARE(pub.size(), 2000);
        QVERIFY(pub.startsWith(QByteArray("mldsa65+ed25519\0", 16)));

        const QByteArray key = pairingKey(token);
        const QByteArray replyBody = "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}";
        reg.done(200, replyBody, pairingReplyProof(key, server, reg.raw, replyBody));
        QCOMPARE(c.pairing().value(QStringLiteral("username")).toString(), QStringLiteral("alice"));

        // Lock and unlock to verify hybrid key survives vault persistence.
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE(c.state(), QStringLiteral("unlocked"));

        b.handlePushBody(challengePush(c, "c-hyb"));
        c.approve(QStringLiteral("c-hyb"), QStringLiteral("77"));
        QCOMPARE(c.requests.size(), 2);
        const FakeController::Request resp = c.requests.at(1);
        const QByteArray signedText = QByteArray("kyidentity-push-v2|https://id.example.com|u1|d1|c-hyb|login|")
                                    + QByteArray::number(b.m_challenge->expiresAtMs) + "|approve|77";
        const QByteArray respSig = b64(resp.body.value(QStringLiteral("signature")));
        QVERIFY(verifyHybridSig(pub, QByteArray(kHybridPushResponseLabel), signedText, respSig));
        QVERIFY(!verifyHybridSig(pub, QByteArray(kHybridPushTokenLabel), signedText, respSig));
        resp.done(200, "{\"success\":true}");

        b.m_latestToken = QStringLiteral("https://push.example.net/up2");
        b.refreshPushIfNeeded();
        QCOMPARE(c.requests.size(), 3);
        const FakeController::Request ref = c.requests.at(2);
        const PushCredential now = *b.currentPush();
        auto text = pushTokenMessage(server, QStringLiteral("d1"),
                                     qint64(ref.body.value(QStringLiteral("issuedAt")).toDouble()), now);
        QVERIFY(verifyHybridSig(pub, QByteArray(kHybridPushTokenLabel), *text,
                                b64(ref.body.value(QStringLiteral("signature")))));
        ref.done(204, {});

        c.unpair();
        const FakeController::Request end = c.requests.last();
        text = deviceRevokeMessage(server, QStringLiteral("d1"), qint64(end.body.value(QStringLiteral("issuedAt")).toDouble()));
        QVERIFY(verifyHybridSig(pub, QByteArray(kHybridDeviceRevokeLabel), *text, b64(end.body.value(QStringLiteral("signature")))));
    }

    void hybridPairingFallsBackToP256OnLegacyServer()
    {
        if (!hybridSigAvailable())
            QSKIP("OpenSSL without ML-DSA-65 support");
        QTemporaryDir dir;
        FakeController c(dir.path(), fast);
        Controller &b = c;
        setUp(c);
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        const QString token = QStringLiteral("11223344556677889900aabbccddeeff1122334455667788");
        c.pair(QStringLiteral("{\"type\":\"kyidentity_device_pairing\",\"serverUrl\":\"https://id.example.com\","
                              "\"pairingToken\":\"%1\",\"userId\":\"u1\",\"username\":\"alice\"}")
                   .arg(token));
        QCOMPARE(c.requests.size(), 1);
        QCOMPARE(b64(c.requests.at(0).body.value(QStringLiteral("publicKey"))).size(), 2000);

        // Legacy server rejects non-P-256 key before consuming the pairing token.
        c.requests.at(0).done(400, "{\"error\":\"invalid_request\",\"error_description\":\"device public key is not a valid P-256 key\"}");
        QCOMPARE(c.requests.size(), 2);
        const FakeController::Request fallback = c.requests.at(1);
        const QByteArray spki = b64(fallback.body.value(QStringLiteral("publicKey")));
        QCOMPARE(spki.size(), 91); // P-256 SPKI DER
        const QByteArray key = pairingKey(token);
        QCOMPARE(fallback.proof, pairingProof(key, server, fallback.raw));

        const QByteArray replyBody = "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}";
        fallback.done(200, replyBody, pairingReplyProof(key, server, fallback.raw, replyBody));
        QCOMPARE(c.pairing().value(QStringLiteral("username")).toString(), QStringLiteral("alice"));

        b.handlePushBody(challengePush(c, "c-p256"));
        c.approve(QStringLiteral("c-p256"), QStringLiteral("12"));
        QCOMPARE(c.requests.size(), 3);
        const FakeController::Request resp = c.requests.at(2);
        const QByteArray signedText = QByteArray("kyidentity-push-v2|https://id.example.com|u1|d1|c-p256|login|")
                                    + QByteArray::number(b.m_challenge->expiresAtMs) + "|approve|12";
        QVERIFY(verifyDer(spki, signedText, b64(resp.body.value(QStringLiteral("signature")))));
    }

    // Last: it leaves much freed memory in this process. 1,000 accounts open and save, and a file above the limit is not read, not counted and not touched.
    void sizes()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("vault.json")), state = dir.filePath(QStringLiteral("state.json"));
        FakeController c(dir.path(), fast);
        setUp(c);
        const auto fill = [&](int n) {
            QJsonArray list;
            for (int i = 0; i < n; ++i) { // the worst case: every ID the same
                QJsonObject o = parseOtpauth(QStringLiteral("otpauth://totp/Example%20Company%20%1:alice@example.com?secret=GEZDGNBVGY3TQOJQGEZDGNBV%2&issuer=Example")
                                                 .arg(i).arg(QString::number(i, 2).rightJustified(16, QLatin1Char('A')).replace(QLatin1Char('0'), QLatin1Char('A')).replace(QLatin1Char('1'), QLatin1Char('B'))))->toJson();
                o.insert(QStringLiteral("id"), QStringLiteral("same"));
                list.append(o);
            }
            c.m_vault->data.insert(QStringLiteral("totp"), list);
        };
        qint64 took[2];
        for (const int k : {0, 1}) {
            fill(k ? 4000 : 1000);
            QVERIFY(c.m_vault->save());
            QElapsedTimer timer;
            timer.start();
            QCOMPARE(c.accounts().size(), k ? 4000 : 1000);
            QVERIFY(c.addAccount(QStringLiteral("otpauth://totp/Mail?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU")));
            const QString last = c.accounts().last().toMap().value(QStringLiteral("id")).toString();
            c.removeAccount(last);
            QVERIFY(c.m_vault->known());
            took[k] = qMax<qint64>(1, timer.elapsed());
            qInfo("%d accounts: file %lld bytes, list, add and remove %lld ms", k ? 4000 : 1000, QFileInfo(path).size(), took[k]);
        }
        QVERIFY2(took[1] < 10 * qMax<qint64>(took[0], 20), "not linear"); // squared would be 16 times
        c.lock();
        c.unlock(pass);
        QTRY_COMPARE_WITH_TIMEOUT(c.state(), QStringLiteral("unlocked"), 20000);
        QVERIFY(!c.readOnly());
        QCOMPARE(c.accounts().size(), 4000);

        // Nothing is written that could not be read again.
        const QByteArray before = bytes(path);
        QVERIFY(!c.addAccount(QStringLiteral("otpauth://totp/%1?secret=KRSXG5CTMVRXEZLUKRSXG5CTMVRXEZLU").arg(QString(int(kVaultLimit), QLatin1Char('x')))));
        QVERIFY2(c.notice().contains(QStringLiteral("larger than")), qPrintable(c.notice().left(300)));
        QCOMPARE(bytes(path), before);
        c.lock();

        QFile big(path);
        QVERIFY(big.resize(kVaultLimit + 1));
        const QByteArray stateBefore = bytes(state);
        c.unlock(pass);
        QVERIFY(!c.busy() && c.vaultUnreadable());
        QVERIFY2(c.notice().contains(QStringLiteral("larger than 16 MB")), qPrintable(c.notice()));
        QCOMPARE(big.size(), kVaultLimit + 1);
        QCOMPARE(bytes(state), stateBefore);
        QVERIFY(put(path, before) && QFile::resize(state, kStateLimit + 1));
        c.unlock(pass);
        QVERIFY2(!c.busy() && c.notice().contains(state), qPrintable(c.notice()));
        QCOMPARE(QFileInfo(state).size(), kStateLimit + 1);
    }
};

QTEST_MAIN(TestController)
#include "test_controller.moc"
