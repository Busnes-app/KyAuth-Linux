// Every change that takes more than one step on the disk or the server, stopped at each step: it fails, it
// works and says that it failed, or nothing reaches the disk from there on, as when the process ends. Then
// the app starts again on what is left.
#include "disk_steps.h"

#include "controller.h"

#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

using namespace ky;

namespace {
const QString pass = QStringLiteral("402917");
const QString server = QStringLiteral("https://id.example.com");
const QString token = QStringLiteral("00112233445566778899aabbccddeeff0011223344556677");
const QString key = QStringLiteral("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ");
const ScryptParams fast{1024, 8, 1};

class FakeController : public Controller {
public:
    using Controller::Controller;
    struct Request {
        QString url;
        QByteArray body;
        Done reply;
    };
    QList<Request> requests;

protected:
    void notifyDesktop() override {}
    void request(const QByteArray &, const QString &url, const QByteArray &body, const QByteArray &, Done done) override
    {
        requests.append({url, body, std::move(done)});
    }
};

QByteArray bytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
} // namespace

class TestChains : public QObject {
    Q_OBJECT

    // The account titles, whether it is paired, and what the server is known to know: all a chain can change.
    static QStringList holds(const QJsonObject &vault)
    {
        QStringList out;
        for (const QJsonValue &v : vault.value(QStringLiteral("totp")).toArray())
            out << v.toObject().value(QStringLiteral("title")).toString();
        const QJsonObject p = vault.value(QStringLiteral("pairing")).toObject();
        out << (p.isEmpty() ? QStringLiteral("not paired")
                            : p.value(QStringLiteral("deviceId")).toString() + QLatin1Char(' ')
                                  + p.value(QStringLiteral("push")).toObject().value(QStringLiteral("token")).toString(QStringLiteral("unknown")));
        return out;
    }

    static bool unlock(FakeController &c, const QString &passcode = pass)
    {
        c.unlock(passcode);
        return QTest::qWaitFor([&c] { return !c.busy(); }, 10000);
    }

    static void answer(FakeController &c, int status, const QByteArray &body = {})
    {
        const auto r = c.requests.takeLast();
        const bool pairing = r.url.endsWith(QLatin1String("/register"));
        r.reply(status, body, pairing ? pairingReplyProof(pairingKey(token), server, r.body, body) : QByteArray());
    }

    static QString pairingCode()
    {
        return QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("kyidentity_device_pairing")},
                                                           {QStringLiteral("serverUrl"), server},
                                                           {QStringLiteral("pairingToken"), token},
                                                           {QStringLiteral("userId"), QStringLiteral("u1")},
                                                           {QStringLiteral("username"), QStringLiteral("alice")}}).toJson());
    }
    static void pair(FakeController &c)
    {
        c.pair(pairingCode());
        answer(c, 200, "{\"success\":true,\"deviceId\":\"d1\",\"device\":{\"userId\":\"u1\"}}");
    }

    static int failuresIn(const QString &folder)
    {
        return QJsonDocument::fromJson(bytes(folder + QStringLiteral("/state.json"))).object()
            .value(QStringLiteral("failures")).toInt();
    }

    // A folder with a vault: one account, and paired if wanted.
    static bool fill(const QString &folder, bool paired, int failures)
    {
        FakeController c(folder, fast, Owner::of(folder));
        c.createPasscode(pass, pass);
        if (!QTest::qWaitFor([&c] { return c.state() == QLatin1String("unlocked"); }, 10000))
            return false;
        c.m_latestToken = QStringLiteral("https://push.example.net/up1");
        const bool added = c.addAccount(QStringLiteral("otpauth://totp/Bank?secret=") + key);
        if (paired)
            pair(c);
        c.m_failures = failures;
        return added && c.saveState();
    }

    struct Chain {
        const char *name;
        bool paired;
        int failures;
        bool unlocked;
        std::function<void(FakeController &)> act;
        QStringList before, after; // what the vault holds; empty: there is none
    };

    QList<Chain> chains() const
    {
        const QString bank = QStringLiteral("Bank"), mail = QStringLiteral("Mail"), alone = QStringLiteral("not paired"),
                      paired = QStringLiteral("d1 https://push.example.net/up1");
        const auto wait = [](FakeController &c) { QTRY_VERIFY(!c.busy()); };
        return {
            {"set up", false, 0, false, [wait](FakeController &c) { c.createPasscode(pass, pass); wait(c); }, {}, {alone}},
            {"unlock", false, 2, false, [](FakeController &c) { unlock(c); }, {bank, alone}, {bank, alone}},
            {"wrong passcode", false, 1, false, [](FakeController &c) { unlock(c, QStringLiteral("999999x")); }, {bank, alone}, {bank, alone}},
            {"last wrong passcode", false, 4, false, [](FakeController &c) { unlock(c, QStringLiteral("999999x")); }, {bank, alone}, {}},
            {"add", false, 0, true, [](FakeController &c) { c.addAccount(QStringLiteral("otpauth://totp/Mail?secret=A") + key.mid(1)); },
             {bank, alone}, {bank, mail, alone}},
            {"remove", false, 0, true, [](FakeController &c) { c.removeAccount(c.accounts().at(0).toMap().value(QStringLiteral("id")).toString()); },
             {bank, alone}, {alone}},
            {"pair", false, 0, true, [](FakeController &c) { pair(c); }, {bank, alone}, {bank, paired}},
            {"unpair", true, 0, true, [](FakeController &c) { c.unpair(); answer(c, 204); }, {bank, paired}, {bank, alone}},
            {"remove from this phone", true, 0, true, [](FakeController &c) { c.unpair(); answer(c, 0); c.forgetPairing(); },
             {bank, paired}, {bank, alone}},
        };
    }

private slots:
    void init() { steps::healthy(); }
    void cleanup() { steps::healthy(); }

    void theDiskAtEveryStep_data()
    {
        QTest::addColumn<int>("chain");
        QTest::addColumn<int>("how");
        const char *const ways[] = {"fails", "works and says no", "ends"};
        const auto all = chains();
        for (int i = 0; i < all.size(); ++i)
            for (int how = 0; how < 3; ++how)
                QTest::newRow(qPrintable(QStringLiteral("%1, %2").arg(QLatin1String(all.at(i).name), QLatin1String(ways[how])))) << i << how;
    }
    void theDiskAtEveryStep()
    {
        QFETCH(int, chain);
        QFETCH(int, how);
        const Chain t = chains().at(chain);
        const bool wrong = QByteArray(t.name).contains("wrong"), erase = t.after.isEmpty();
        QTemporaryDir seed;
        QVERIFY(t.before.isEmpty() || fill(seed.path(), t.paired, t.failures));
        int at = 0;
        bool more = true;
        for (; more; ++at) {
            QTemporaryDir dir;
            for (const QString &f : QDir(seed.path()).entryList(QDir::Files))
                QVERIFY(QFile::copy(seed.filePath(f), dir.filePath(f)));
            const QString vault = dir.filePath(QStringLiteral("vault.json"));
            QByteArray where;
            bool certain;
            {
                FakeController c(dir.path(), fast, Owner::of(dir.path()));
                c.m_ticker.stop();
                QVERIFY(!t.unlocked || (unlock(c) && c.state() == QLatin1String("unlocked")));
                steps::spoil(at, steps::How(how));
                t.act(c);
                more = steps::reached();
                const QByteArray name = steps::seen.value(at);
                where = QByteArray::number(at) + ' ' + name + ": " + c.notice().toUtf8();
                steps::healthy();
                const QString said = c.notice();
                certain = !said.contains(QStringLiteral("loss of power"));
                QVERIFY2(!more || !said.isEmpty() || c.noticeKind() != QLatin1String("danger"), where.constData());

                // What the app holds and says is what the disk holds.
                // A process that ended with the vault taken away left it for the next start.
                const QString held = how == steps::Ends && !QFile::exists(vault) ? takenName(vault) : vault;
                const bool there = QFile::exists(held);
                const auto stored = there ? Vault::open(held, pass) : std::nullopt;
                QVERIFY2(!there || stored, where.constData());
                const QStringList now = there ? holds(stored->data) : QStringList();
                QVERIFY2(now == t.before || now == t.after, where.constData());
                if (QByteArray(t.name) == "unlock") // open only once the disk has the reset for certain
                    QVERIFY2((c.state() == QLatin1String("unlocked")) == (failuresIn(dir.path()) == 0 && certain && !c.m_stateUnsaved),
                             where.constData());
                if (c.m_vault)
                    QVERIFY2(c.m_vault->data == stored->data, where.constData());
                QVERIFY2(there == (c.state() != QLatin1String("setup")), where.constData());
                if (t.before != t.after) {
                    const bool no = said.contains(QStringLiteral("Could not")) || said.contains(QStringLiteral("could not save"))
                        || said.contains(QStringLiteral("nothing was changed")) || said.contains(QStringLiteral("not checked"));
                    QVERIFY2((now == t.before) == no, where.constData());
                }
                // A folder the disk did not confirm is said, not checked against, or written again. Only the old count
                // may go without a word, once its vault is gone for certain.
                const bool folder = more && name.endsWith("the folder");
                if (folder && !(erase && certain && !QFile::exists(dir.filePath(QStringLiteral("state.json")))))
                    QVERIFY2(!certain || c.m_stateUnsaved || said.contains(QStringLiteral("not checked"))
                                 || said.contains(QStringLiteral("Could not")) || said.contains(QStringLiteral("not everything is gone")),
                             where.constData());
                // A passcode is checked only when its attempt is on the disk for certain.
                if (wrong && !said.contains(QStringLiteral("not checked")) && there)
                    QVERIFY2(failuresIn(dir.path()) == t.failures + 1, where.constData());
                if (wrong && said.contains(QStringLiteral("not checked")) && how != steps::Ends)
                    QVERIFY2(failuresIn(dir.path()) == t.failures, where.constData()); // and no try is lost for it
                if (erase && !there && !certain) // it could come back, so its count stays
                    QVERIFY2(failuresIn(dir.path()) == kWipeAfterFailures, where.constData());
            }
            // The next start.
            FakeController next(dir.path(), fast, Owner::of(dir.path()));
            QCOMPARE(next.m_owner->state(), Owner::Held);
            QVERIFY2(!QFile::exists(takenName(vault)), where.constData());
            if (next.state() == QLatin1String("setup")) {
                QVERIFY2(t.before.isEmpty() || t.after.isEmpty(), where.constData());
                next.createPasscode(pass, pass);
                QTRY_VERIFY(!next.busy());
                QCOMPARE(next.state(), QStringLiteral("unlocked"));
                QCOMPARE(failuresIn(dir.path()), 0);
            } else {
                QVERIFY2(next.m_failures <= t.failures + 1, where.constData());
                next.m_lastFailureMs = 0; // no waiting here
                QVERIFY(next.saveState());
                QVERIFY2(unlock(next) && next.state() == QLatin1String("unlocked"), where.constData());
                QVERIFY(!next.readOnly());
                const QStringList now = holds(next.m_vault->data);
                QVERIFY2(now == t.before || now == t.after, where.constData());
            }
            QVERIFY(QDir(dir.path()).entryList({QStringLiteral("vault.json.*")}, QDir::Files).isEmpty() || how == steps::Ends);
        }
        QVERIFY2(at > 6, QByteArray::number(at).constData()); // the chain has steps at all
    }

    // Another copy saves during a change that says nothing itself, and its vault cannot go back in place.
    void aSaveBesideIsNamed()
    {
        QTemporaryDir dir;
        QVERIFY(fill(dir.path(), false, 0));
        FakeController c(dir.path(), fast, Owner::of(dir.path()));
        QVERIFY(unlock(c));
        const QString vault = dir.filePath(QStringLiteral("vault.json"));
        const QByteArray theirs = bytes(vault) + ' ';
        steps::healthy();
        steps::meanwhile = [&](const QByteArray &step) {
            if (step != "swap")
                return;
            QFile f(vault);
            if (steps::seen.count("swap") == 1)
                QVERIFY(QFile::remove(vault) && f.open(QIODevice::WriteOnly) && f.write(theirs) == theirs.size());
            else
                steps::only = "swap";
        };
        const Result r = c.saveVault(c.m_vault->data);
        steps::healthy();
        QCOMPARE(r.what, Result::Beside);
        QCOMPARE(bytes(r.where), theirs);
        QVERIFY2(c.notice().contains(r.where), qPrintable(c.notice()));
    }

    // Another copy saves a vault just before an erase: after the last wrong passcode, or of a file that cannot be read.
    // That vault stays, the person is told, and it opens.
    void anEraseLeavesANewerVault()
    {
        for (const bool unreadable : {false, true}) {
            QTemporaryDir dir, other;
            QVERIFY(fill(dir.path(), false, 4) && fill(other.path(), true, 0));
            const QString vault = dir.filePath(QStringLiteral("vault.json"));
            const QByteArray theirs = bytes(other.filePath(QStringLiteral("vault.json")));
            const auto save = [&](const QByteArray &text) {
                QFile f(vault);
                QVERIFY(QFile::remove(vault) && f.open(QIODevice::WriteOnly) && f.write(text) == text.size());
            };
            if (unreadable)
                save("{}");
            FakeController c(dir.path(), fast, Owner::of(dir.path()));
            c.m_ticker.stop();
            if (unreadable)
                QVERIFY(unlock(c));
            steps::healthy();
            steps::meanwhile = [&](const QByteArray &step) {
                if (step == "take" && steps::seen.count("take") == 1)
                    save(theirs);
            };
            if (unreadable)
                c.eraseUnreadable();
            else
                QVERIFY(unlock(c, QStringLiteral("999999x")));
            QCOMPARE(steps::seen.count("take"), 1);
            steps::healthy();
            QCOMPARE(bytes(vault), theirs);
            QCOMPARE(c.state(), QStringLiteral("locked"));
            QVERIFY2(c.notice().contains(QStringLiteral("was not erased")), qPrintable(c.notice()));
            QCOMPARE(failuresIn(dir.path()), unreadable ? 4 : int(kWipeAfterFailures));
            c.m_lastFailureMs = 0; // no waiting here
            QVERIFY(c.saveState() && unlock(c));
            QCOMPARE(c.state(), QStringLiteral("unlocked"));
            QVERIFY(!c.pairing().isEmpty());
        }
    }

    // A process ended with the vault taken away. Alone it goes back in place. Beside another vault it is kept and named.
    void aTakenVaultIsFoundAtTheStart()
    {
        for (const bool another : {false, true}) {
            QTemporaryDir dir;
            QVERIFY(fill(dir.path(), false, 2));
            const QString vault = dir.filePath(QStringLiteral("vault.json"));
            const QByteArray first = bytes(vault);
            QVERIFY(QFile::rename(vault, takenName(vault)));
            QVERIFY(!another || QFile::copy(takenName(vault), vault));
            FakeController c(dir.path(), fast, Owner::of(dir.path()));
            QCOMPARE(c.state(), QStringLiteral("locked"));
            QCOMPARE(c.m_failures, 2);
            QCOMPARE(bytes(vault), first);
            const QString aside = vault + QStringLiteral(".other-copy");
            QCOMPARE(QFile::exists(aside), another);
            QCOMPARE(c.notice().contains(aside), another);
            QVERIFY(!QFile::exists(takenName(vault)));
        }
    }

    // Four wrong passcodes, the right one, and a disk that does not take the reset. The vault stays closed and says so,
    // so nobody goes on in the belief that the four are forgotten.
    void theResetComesBeforeTheVault()
    {
        for (const char *step : {"swap", "sync the folder"}) {
            QTemporaryDir dir;
            QVERIFY(fill(dir.path(), false, 4));
            FakeController c(dir.path(), fast, Owner::of(dir.path()));
            c.m_ticker.stop();
            steps::healthy();
            const QByteArray bad = QByteArray(step);
            steps::meanwhile = [bad](const QByteArray &now) { // the count of this try is saved, the reset is not
                if (now == bad && steps::seen.count(bad) == 2)
                    steps::only = bad;
            };
            QVERIFY(unlock(c));
            steps::healthy();
            QCOMPARE(c.state(), QStringLiteral("locked"));
            QVERIFY(!c.m_vault);
            QVERIFY2(c.notice().contains(QStringLiteral("stays locked")) && c.notice().contains(QStringLiteral("storage reports an error")),
                     qPrintable(c.notice()));
            QCOMPARE(c.noticeKind(), QStringLiteral("danger"));
            QVERIFY(QFile::exists(dir.filePath(QStringLiteral("vault.json"))));
            QVERIFY(unlock(c)); // the disk works again
            QCOMPARE(c.state(), QStringLiteral("unlocked"));
            QCOMPARE(failuresIn(dir.path()), 0);
            c.lock();
            QVERIFY(unlock(c, QStringLiteral("999999x")));
            QCOMPARE(c.state(), QStringLiteral("locked"));
            QCOMPARE(failuresIn(dir.path()), 1);
        }
    }

    // A server step gets no answer, whether or not the server did it, or the process ends while waiting.
    void theServerAtEveryStep_data()
    {
        QTest::addColumn<bool>("ends");
        QTest::newRow("no answer") << false;
        QTest::newRow("ends") << true;
    }
    void theServerAtEveryStep()
    {
        QFETCH(bool, ends);
        const auto waits = [ends](FakeController &c, const char *says) {
            if (ends)
                return c.requests.size() == 1;
            answer(c, 0);
            return c.notice().contains(QLatin1String(says));
        };
        const QStringList alone{QStringLiteral("Bank"), QStringLiteral("not paired")};
        const QStringList paired{QStringLiteral("Bank"), QStringLiteral("d1 https://push.example.net/up1")};

        { // Pair: nothing is kept that may not exist there, and a new code replaces what does.
            QTemporaryDir dir;
            QVERIFY(fill(dir.path(), false, 0));
            {
                FakeController c(dir.path(), fast, Owner::of(dir.path()));
                QVERIFY(unlock(c));
                c.pair(pairingCode());
                QVERIFY(waits(c, "may or may not have paired"));
            }
            FakeController next(dir.path(), fast, Owner::of(dir.path()));
            QVERIFY(unlock(next));
            QCOMPARE(holds(next.m_vault->data), alone);
            pair(next);
            QCOMPARE(holds(next.m_vault->data), paired);
        }
        { // Unpair: the key stays until the server has said yes, which it does again to a repeat.
            QTemporaryDir dir;
            QVERIFY(fill(dir.path(), true, 0));
            {
                FakeController c(dir.path(), fast, Owner::of(dir.path()));
                QVERIFY(unlock(c));
                c.unpair();
                QVERIFY(waits(c, "Still paired on this phone"));
            }
            FakeController next(dir.path(), fast, Owner::of(dir.path()));
            QVERIFY(unlock(next));
            QCOMPARE(holds(next.m_vault->data), paired);
            next.unpair();
            answer(next, 204);
            QCOMPARE(holds(next.m_vault->data), alone);
        }
        { // A new push address: it is unknown on the disk before it is sent, and sent again.
            QTemporaryDir dir;
            QVERIFY(fill(dir.path(), true, 0));
            {
                FakeController c(dir.path(), fast, Owner::of(dir.path()));
                QVERIFY(unlock(c));
                c.ubuntuPushToken(QStringLiteral("https://push.example.net/up2"));
                QCOMPARE(c.requests.size(), 1);
                if (!ends)
                    answer(c, 0);
                QVERIFY(holds(Vault::open(dir.filePath(QStringLiteral("vault.json")), pass)->data).last().endsWith(QLatin1String("unknown")));
            }
            FakeController next(dir.path(), fast, Owner::of(dir.path()));
            QVERIFY(unlock(next));
            QCOMPARE(next.requests.size(), 1);
        }
        { // Approve: nothing of it is on the disk. Without an answer it can be answered again, here or after
          // the server has sent the request once more; the server takes one answer.
            QTemporaryDir dir;
            QVERIFY(fill(dir.path(), true, 0));
            QByteArray push;
            {
                FakeController c(dir.path(), fast, Owner::of(dir.path()));
                QVERIFY(unlock(c));
                const auto raw = [&c](const char *name) {
                    return QByteArray::fromBase64(c.m_vault->data.value(QStringLiteral("pushKey")).toObject().value(QLatin1String(name)).toString().toLatin1());
                };
                push = webPushEncrypt(raw("pub"), QByteArray::fromBase64(c.m_vault->data.value(QStringLiteral("pushAuth")).toString().toLatin1()),
                    QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("mfa_challenge")}, {QStringLiteral("challengeId"), QStringLiteral("c1")},
                                              {QStringLiteral("deviceId"), QStringLiteral("d1")}, {QStringLiteral("deviceUserId"), QStringLiteral("u1")},
                                              {QStringLiteral("purpose"), QStringLiteral("login")},
                                              {QStringLiteral("expiresAtEpochMs"), QString::number(QDateTime::currentMSecsSinceEpoch() + 300000)}}).toJson());
                c.handlePushBody(push);
                steps::healthy();
                c.approve(QStringLiteral("c1"), QStringLiteral("42"));
                QCOMPARE(steps::count, 0);
                QVERIFY(waits(c, "may or may not have arrived"));
            }
            FakeController next(dir.path(), fast, Owner::of(dir.path()));
            QVERIFY(unlock(next));
            QVERIFY(next.challenge().isEmpty());
            next.handlePushBody(push);
            QCOMPARE(next.challenge().value(QStringLiteral("id")).toString(), QStringLiteral("c1"));
        }
    }
};

QTEST_MAIN(TestChains)
#include "test_chains.moc"
