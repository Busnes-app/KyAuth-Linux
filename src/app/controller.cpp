#include "controller.h"
#include "form.h"
#include "keepjson.h"
#include "unifiedpush.h"

#include <QClipboard>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QPointer>
#include <QRegularExpression>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSet>
#include <QSslSocket>
#include <QSysInfo>
#include <QThread>
#include <QUrlQuery>
#include <QUuid>
#include <cerrno>

using namespace ky;

namespace {

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

constexpr qint64 kMaxReplyBytes = 64 * 1024;

QJsonObject keyJson(const P256Key &k)
{
    return {{QStringLiteral("priv"), QString::fromLatin1(k.priv.toBase64())},
            {QStringLiteral("pub"), QString::fromLatin1(k.pub.toBase64())}};
}

P256Key keyFrom(const QJsonValue &v)
{
    const QJsonObject o = v.toObject();
    return {QByteArray::fromBase64(o.value(QStringLiteral("priv")).toString().toLatin1()),
            QByteArray::fromBase64(o.value(QStringLiteral("pub")).toString().toLatin1())};
}

QJsonObject hybridKeyJson(const HybridKey &k)
{
    return {{QStringLiteral("alg"), QStringLiteral("mldsa65+ed25519")},
            {QStringLiteral("mldsaSeed"), QString::fromLatin1(k.mldsaSeed.toBase64())},
            {QStringLiteral("edSeed"), QString::fromLatin1(k.edSeed.toBase64())},
            {QStringLiteral("pub"), QString::fromLatin1(k.pub.toBase64())}};
}

std::optional<HybridKey> hybridKeyFrom(const QJsonValue &v)
{
    const QJsonObject o = v.toObject();
    if (o.value(QStringLiteral("alg")).toString() != QLatin1String("mldsa65+ed25519"))
        return std::nullopt;
    return HybridKey{QByteArray::fromBase64(o.value(QStringLiteral("mldsaSeed")).toString().toLatin1()),
                     QByteArray::fromBase64(o.value(QStringLiteral("edSeed")).toString().toLatin1()),
                     QByteArray::fromBase64(o.value(QStringLiteral("pub")).toString().toLatin1())};
}

QByteArray signDeviceMessage(const QJsonValue &keyValue, const char *hybridLabel, const QByteArray &message)
{
    if (auto hk = hybridKeyFrom(keyValue))
        return signHybridSig(*hk, QByteArray(hybridLabel), message);
    return signDer(keyFrom(keyValue), message);
}

QJsonObject pushJson(const PushCredential &p)
{
    return {{QStringLiteral("transport"), p.transport}, {QStringLiteral("token"), p.token},
            {QStringLiteral("p256dh"), p.p256dh}, {QStringLiteral("auth"), p.auth}};
}

PushCredential pushFrom(const QJsonValue &v)
{
    const QJsonObject o = v.toObject();
    return {o.value(QStringLiteral("transport")).toString(), o.value(QStringLiteral("token")).toString(),
            o.value(QStringLiteral("p256dh")).toString(), o.value(QStringLiteral("auth")).toString()};
}

// The accounts this version can read, with their place in the list. An ID that is there twice gets a new one
// here, so that removing or copying one never means the other.
struct Listed {
    int at;
    TotpEntry entry;
};
QList<Listed> readable(const QJsonArray &list)
{
    QList<Listed> out;
    QSet<QString> ids;
    QHash<QString, int> next; // where to go on counting for an ID that is there many times
    for (int i = 0; i < list.size(); ++i) {
        auto e = TotpEntry::fromJson(list.at(i).toObject());
        if (!e)
            continue;
        const QString id = e->id;
        while (ids.contains(e->id))
            e->id = id + QLatin1Char('#') + QString::number(next[id] = next.value(id, 1) + 1);
        ids.insert(e->id);
        out.append({i, *e});
    }
    return out;
}

} // namespace

Controller::Controller(const QString &dataDir, const ScryptParams &kdf, std::shared_ptr<Owner> owner, QObject *parent)
    : QObject(parent), m_dir(dataDir), m_owner(std::move(owner)), m_kdf(kdf)
{
    // Install before this dedicated manager can create any pooled connection.
    connect(&m_net, &QNetworkAccessManager::encrypted, this, [](QNetworkReply *reply) {
        // Qt guarantees no user data at this HTTP/1 signal. New connections get a
        // full handshake; this manager only pools connections checked here.
        const auto chain = reply->sslConfiguration().peerCertificateChain();
        if (chain.isEmpty())
            return reply->abort();
        for (const QSslCertificate &cert : chain)
            if (!tlsCertificateKeyAllowed(cert.toDer()))
                return reply->abort();
    });
    makeFolder(m_dir); // when it fails, the owner says why
    if (!m_owner)
        m_owner = Owner::watch(m_dir);
    if (m_owner->state() != Owner::Held) { // nothing is read, and every action wants another state
        m_state = QStringLiteral("blocked");
        return;
    }
    QFile::setPermissions(m_dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    const Result vault = finishTaken(vaultPath(), true);
    if (vault.what == Result::Beside)
        say(tr("%1 was stopped in the middle of a change and found two vaults. It uses the one in its place and kept the other "
               "here: %2. That one may hold accounts that are missing now.").arg(brandName(), vault.where), "warning");
    finishTaken(statePath());
    loadState();
    m_state = vaultThere() ? QStringLiteral("locked") : QStringLiteral("setup");
    m_pushStatus = tr("Starting push…");

    m_ticker.setInterval(1000);
    connect(&m_ticker, &QTimer::timeout, this, [this] {
        if (!ours())
            return;
        if (m_challenge && m_challenge->expiresAtMs <= nowMs())
            clearChallenge();
        if (m_lastFailureMs > nowMs()) { // the clock went back: count the delay from now
            m_lastFailureMs = nowMs();
            m_stateUnsaved = true;
        }
        if (m_stateUnsaved && nowMs() >= m_stateRetryMs) {
            const Result r = saveState();
            m_stateUnsaved = r.what != Result::Yes;
            // It is there, only not confirmed: no reason to write to a bad disk every second.
            m_stateRetryMs = r.what == Result::Unsure ? nowMs() + 60000 : 0;
        }
        for (auto it = m_answered.begin(); it != m_answered.end();)
            it = it.value() <= nowMs() ? m_answered.erase(it) : std::next(it);
        if (!m_challenge && m_vault) // expired, so nothing more to answer
            m_unsure.clear();
        emit tick();
    });
    m_ticker.start();

    // Lock whenever the app leaves the foreground.
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState s) {
        if (s != Qt::ApplicationActive)
            lock();
    });
}

bool Controller::vaultThere() const
{
    for (const QString &path : {vaultPath(), takenName(vaultPath())}) // the disk may not have put it back yet
        if (const QFileInfo f(path); f.exists() || f.isSymLink())
            return true;
    return false;
}

bool Controller::ours()
{
    if (m_owner->holds())
        return true;
    if (m_state != QLatin1String("blocked")) {
        m_ticker.stop();
        lock();
        m_pending.clear();
        clearNotice();
        setState(QStringLiteral("blocked"));
    }
    return false;
}

QString Controller::blocked() const
{
    if (m_owner->state() == Owner::Held)
        return {};
    if (m_owner->state() == Owner::Lost)
        return tr("%1 stopped, because its lock file or its data folder was deleted or replaced while it was open. Another copy of "
                  "%1 may have done that and may be using your vault. Close every copy of %1, then start it again. Nothing was "
                  "changed here since.").arg(brandName());
    if (m_owner->inTheWay() == QDir::cleanPath(m_dir))
        return tr("%1's data folder is a link, and %1 does not follow it: it could lead to another app's data. Nothing was opened or "
                  "changed. If you made the link, put the folder itself in its place: %2.").arg(brandName(), m_owner->inTheWay());
    if (m_owner->state() == Owner::Running)
        return tr("%1 is already open, perhaps still in the version before an update. Close it or restart the phone, "
                  "then start %1 again. Nothing was opened here.").arg(brandName());
    if (!m_owner->inTheWay().isEmpty())
        return tr("%1 needs a lock file here, but this is something else, so it was left alone: %2. Look at it, and move it "
                  "away if %1 is not running. Nothing was opened or changed.").arg(brandName(), m_owner->inTheWay());
    return tr("%1 could not lock its data folder, so it did not open your vault: two copies at work could lose your "
              "codes. Nothing was changed. %2").arg(brandName(), diskProblem({Result::No, m_owner->error()}));
}

bool Controller::ubuntuTouch() const
{
#ifdef KYAUTH_UBUNTU_TOUCH
    return true;
#else
    return false;
#endif
}

QString Controller::license() const
{
    QFile f(QStringLiteral(":/LICENSE.txt")); // QML's XMLHttpRequest may not read resources
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

bool Controller::qrScanner() const
{
#ifdef KYAUTH_QR
    return true;
#else
    return false;
#endif
}

// ---- state.json ---------------------------------------------------------------------------

Content Controller::readState(QJsonObject *o)
{
    Content c = readFile(statePath(), kStateLimit, false);
    *o = QJsonDocument::fromJson(c.bytes).object();
    QJsonObject known; // more than this is kept when the file is written
    for (const char *name : {"failures", "lastFailureMs", "unifiedPushToken", "pushToken"})
        if (o->contains(QLatin1String(name)))
            known.insert(QLatin1String(name), o->value(QLatin1String(name)));
    // Nothing of ours in it and something else: it is another file, whatever its name.
    const bool object = c.bytes.isEmpty() || (QJsonDocument::fromJson(c.bytes).isObject() && (o->isEmpty() || !known.isEmpty()));
    if (c.what == Content::Fine && (!c.own || !object || !fits(known, stateForm())))
        c.what = Content::Refused;
    return c;
}

void Controller::loadState()
{
    QJsonObject o;
    const Content c = readState(&o);
    m_stateRefused = c.what == Content::Refused;
    if (c.what != Content::Fine || c.bytes == m_stateFile)
        return;
    m_stateFile = c.bytes;
    m_failures = qBound(0, o.value(QStringLiteral("failures")).toInt(), int(kWipeAfterFailures));
    m_lastFailureMs = qint64(qBound(0.0, o.value(QStringLiteral("lastFailureMs")).toDouble(), 9e15));
    m_upToken = o.value(QStringLiteral("unifiedPushToken")).toString();
    m_latestToken = o.value(QStringLiteral("pushToken")).toString();
}

Result Controller::saveState()
{
    QJsonObject o;
    const Content now = readState(&o); // what is there now, with everything a newer version may keep in it
    m_stateRefused = now.what == Content::Refused;
    if (m_stateRefused)
        return {Result::InTheWay, 0, statePath()};
    o.insert(QStringLiteral("failures"), m_failures);
    o.insert(QStringLiteral("lastFailureMs"), double(m_lastFailureMs));
    o.insert(QStringLiteral("unifiedPushToken"), m_upToken);
    o.insert(QStringLiteral("pushToken"), m_latestToken);
    const QByteArray file = keepJson(o, now.bytes);
    const Result r = file.size() > kStateLimit
        ? Result{Result::No, EFBIG}
        : writeFile(statePath(), file, {m_owner, now.what == Content::Missing ? nullptr : &now.bytes});
    if (r)
        m_stateFile = file;
    return r;
}

void Controller::keepState()
{
    m_stateUnsaved = saveState().what != Result::Yes;
    m_stateRetryMs = 0;
}

QString Controller::diskProblem(const Result &r) const
{
    const int error = r.error;
    if (r.what == Result::InTheWay && r.where == statePath())
        return tr("%1 counts wrong passcodes in this file, but cannot tell what is in it, so it was left alone: %2. If a newer %1 "
                  "wrote it, install the newest one. Otherwise move the file away.").arg(brandName(), r.where);
    if (r.what == Result::InTheWay)
        return tr("This is not a file that %1 made, so it was left alone: %2. Look at it, and move it away if you do not need it.")
            .arg(brandName(), r.where);
    if (error == EFBIG)
        return tr("It would become larger than %1 can read.").arg(brandName());
    if (error == ENOSPC || error == EDQUOT)
        return tr("The storage is full. Free some and try again.");
    if (error == 0)
        return tr("%1's data folder is in use by another copy of %1, or was replaced. Close every copy and start %1 again.")
            .arg(brandName());
    return tr("The phone's storage reports an error: %1. Restart the phone and try again. If it stays, the storage "
              "may be failing: copy the folder %2 to another device.").arg(qt_error_string(error), m_dir);
}

void Controller::saySaved(const Result &r, const QString &text, const char *kind)
{
    if (r.what == Result::Unsure)
        return say(tr("%1 The change is saved, but a loss of power could undo it. %2").arg(text, diskProblem(r)), "warning");
    if (r.what == Result::Beside)
        return say(tr("%1 But another copy of %2 saved the vault in the same moment. What it saved was kept here: %3. It may hold "
                      "accounts that are missing now. Close that copy.").arg(text, brandName(), r.where), "warning");
    say(text, kind);
}

// ---- lock ---------------------------------------------------------------------------------

int Controller::retryIn() const
{
    const qint64 until = m_lastFailureMs + qint64(retryDelaySeconds(m_failures)) * 1000;
    const qint64 now = nowMs();
    if (now < m_lastFailureMs) // clock went backwards: wait the full delay from now
        return retryDelaySeconds(m_failures);
    return until > now ? int((until - now + 999) / 1000) : 0;
}

void Controller::createPasscode(const QString &passcode, const QString &confirm)
{
    if (m_state != QLatin1String("setup") || m_busy || !ours())
        return;
    const QString problem = passcodeProblem(passcode);
    if (!problem.isEmpty())
        return say(problem);
    if (passcode != confirm)
        return say(tr("The passcodes do not match."));
    loadState();
    if (m_stateRefused)
        return say(tr("Could not create the vault. %1").arg(diskProblem({Result::InTheWay, 0, statePath()})));
    if (vaultThere()) { // it came back while this page was open: never write over it
        setState(QStringLiteral("locked"));
        return say(tr("There is already a vault here. Unlock it with its own passcode."), "warning");
    }
    setBusy(true);
    QPointer<Controller> self(this);
    const QString path = vaultPath();
    const ScryptParams kdf = m_kdf;
    const quint64 epoch = m_epoch;
    QThread *t = QThread::create([self, path, passcode, kdf, epoch] {
        const QJsonObject data{{QStringLiteral("deviceIdentifier"), QUuid::createUuid().toString(QUuid::WithoutBraces)},
                               {QStringLiteral("pushKey"), keyJson(generateP256())},
                               {QStringLiteral("pushAuth"), QString::fromLatin1(randomBytes(16).toBase64())},
                               {QStringLiteral("totp"), QJsonArray()}};
        auto v = Vault::make(path, passcode, kdf, data);
        QMetaObject::invokeMethod(qGuiApp, [self, v, epoch]() mutable {
            if (!self)
                return;
            self->setBusy(false);
            if (!v)
                return self->say(tr("Could not create the vault. Close other apps to free memory and try again."));
            if (!self->ours())
                return v->clearKey();
            // A new vault starts with every attempt, saved for certain before the vault exists, so a count
            // left by an erased or deleted vault can never carry over.
            const int failuresBefore = std::exchange(self->m_failures, 0);
            const qint64 lastFailureBefore = std::exchange(self->m_lastFailureMs, 0);
            Result r = self->saveState();
            const bool ready = r.what == Result::Yes;
            if (ready)
                r = v->save(self->m_owner);
            if (!ready || !r) {
                v->clearKey();
                self->m_failures = failuresBefore;
                self->m_lastFailureMs = lastFailureBefore;
                self->keepState();
                if (r.what != Result::Taken)
                    return self->say(tr("Could not create the vault. %1").arg(self->diskProblem(r)));
                self->setState(QStringLiteral("locked")); // it appeared while the key was being made
                return self->say(tr("There is already a vault here. Unlock it with its own passcode."), "warning");
            }
            if (r.what == Result::Unsure)
                self->saySaved(r, tr("Created the vault."));
            if (self->m_epoch != epoch) { // left the foreground meanwhile
                v->clearKey();
                return self->setState(QStringLiteral("locked"));
            }
            self->onUnlocked(*v);
        });
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start();
}

void Controller::unlock(const QString &passcode)
{
    if (m_state != QLatin1String("locked") || m_busy || retryIn() > 0 || !ours())
        return;
    loadState(); // a copy that was still running may have counted
    if (m_stateRefused)
        return say(tr("The passcode was not checked and not counted. %1").arg(diskProblem({Result::InTheWay, 0, statePath()})));
    if (retryIn() > 0)
        return emit tick();
    const QString path = vaultPath();
    // A file that cannot be read never gets as far as a passcode check, so it is never counted.
    finishTaken(path);
    m_unknownFile.clear();
    if (!Vault::readable(path)) {
        m_vaultUnreadable = true;
        emit tick();
        return say(unreadableNotice());
    }
    m_vaultUnreadable = false;
    emit tick();
    setBusy(true);
    QPointer<Controller> self(this);
    const quint64 epoch = m_epoch;
    QThread *t = QThread::create([self, path, passcode, epoch] {
        auto v = Vault::derive(path, passcode);
        QMetaObject::invokeMethod(qGuiApp, [self, v, epoch]() mutable {
            if (!self)
                return;
            self->setBusy(false);
            // Until the tag is checked below, nothing is known about the passcode, so neither a
            // failed derivation nor leaving the foreground counts as an attempt.
            if (!v)
                return self->say(tr("Could not check the passcode, so it was not counted. "
                                    "Close other apps to free memory and try again."));
            if (!self->ours() || self->m_epoch != epoch) { // or left the foreground meanwhile: unlock again
                v->clearKey();
                return;
            }
            if (!v->unchanged()) {
                v->clearKey();
                return self->say(tr("The vault changed meanwhile, so the passcode was not checked. Try again."), "warning");
            }
            // Count the attempt before checking it, so killing the app cannot skip the count. Nor may a loss
            // of power, so a count the disk did not confirm is not enough.
            const int failuresBefore = self->m_failures;
            const qint64 lastFailureBefore = self->m_lastFailureMs;
            ++self->m_failures;
            self->m_lastFailureMs = nowMs();
            const Result counted = self->saveState();
            if (counted.what != Result::Yes) {
                self->m_failures = failuresBefore; // not checked, so not counted
                self->m_lastFailureMs = lastFailureBefore;
                if (counted) // take it back, or trying again and again would add up to an erase
                    self->keepState();
                v->clearKey();
                emit self->tick();
                return self->say(tr("The passcode was not checked and not counted, because the attempt could not be recorded. %1")
                                     .arg(self->diskProblem(counted)));
            }
            if (v->unseal()) {
                // Not open before the disk has the reset for certain. Otherwise a restart brings back the wrong
                // passcodes before this one, and the next wrong one could erase the vault.
                if (const Result reset = self->resetFailures(); reset.what != Result::Yes) {
                    v->clearKey();
                    emit self->tick();
                    return self->say(tr("The passcode is right, but %1 stays locked, because the count of wrong passcodes could not be "
                                        "reset for certain. Until it is, those before still count after a restart. Try again. %2")
                                         .arg(self->brandName(), self->diskProblem(reset)));
                }
                if (v->data.isEmpty()) { // the right passcode, but no vault inside: saving would write over it
                    v->clearKey();
                    self->m_vaultUnreadable = true;
                    self->m_unknownFile = v->file();
                    emit self->tick();
                    return self->say(tr("The passcode is right, but this %1 cannot read what the vault holds. Nothing was "
                                        "changed. Install the newest %1.").arg(self->brandName()));
                }
                return self->onUnlocked(*v);
            }
            v->clearKey();
            if (self->m_failures >= kWipeAfterFailures) {
                self->wipe(tr("Too many wrong passcodes. %1 erased its data.").arg(self->brandName()), "danger",
                           [was = v->file()](const Content &c) { return c.what == Content::Fine && c.bytes == was; });
                return;
            }
            emit self->tick();
            self->say(tr("Wrong passcode. %n attempt(s) left before %1 erases its data.", nullptr,
                         kWipeAfterFailures - self->m_failures).arg(self->brandName()));
        });
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start();
}

Result Controller::resetFailures()
{
    m_failures = 0;
    m_lastFailureMs = 0;
    const Result r = saveState();
    m_stateUnsaved = r.what != Result::Yes; // the ticker tries again
    m_stateRetryMs = 0;
    return r;
}

void Controller::onUnlocked(Vault vault)
{
    m_vault = std::move(vault);
    m_linked = QFileInfo(vaultPath()).isSymLink();
    m_readOnly = m_linked || !m_vault->known() || !fits(QJsonDocument::fromJson(m_stateFile).object(), stateForm());
    setState(QStringLiteral("unlocked"));
    emit pairingChanged();
    const QList<QByteArray> pending = std::exchange(m_pending, {});
    for (const QByteArray &body : pending)
        handlePushBody(body);
    refreshPushIfNeeded();
    emit tick();
}

void Controller::lock()
{
    ++m_epoch;
    if (m_vault)
        m_vault->clearKey();
    m_vault.reset();
    m_readOnly = m_linked = false;
    if (m_challenge && m_pending.size() < 8)
        m_pending.prepend(m_challengeBody); // re-checked, expiry included, on unlock
    clearChallenge();
    if (m_state == QLatin1String("unlocked")) {
        clearNotice(); // it may name an account
        setState(QStringLiteral("locked"));
    }
    emit pairingChanged();
    emit tick();
}

QString Controller::unreadableNotice() const
{
    if (Vault::tooLarge(vaultPath()))
        return tr("The vault file is larger than %1 MB, more than %2 ever writes, so it was not read. The passcode was not checked "
                  "and nothing was changed.").arg(kVaultLimit >> 20).arg(brandName());
    return tr("Could not read the vault file, so the passcode was not checked and nothing was erased. "
              "If you installed an older %1, install the newest one. Otherwise erase %1 and start over.").arg(brandName());
}

void Controller::eraseUnreadable()
{
    if (m_state != QLatin1String("locked") || m_busy || !m_vaultUnreadable || !ours())
        return;
    finishTaken(vaultPath());
    if (m_unknownFile.isEmpty() && Vault::readable(vaultPath())) { // its storage is back
        m_vaultUnreadable = false;
        emit tick();
        return say(tr("The vault can be read again, so nothing was erased. Unlock it."), "warning");
    }
    wipe(tr("%1 erased its data.").arg(brandName()), "info", [was = m_unknownFile](const Content &c) {
        return was.isEmpty() ? !Vault::readable(c) : c.what == Content::Fine && c.bytes == was;
    });
}

bool Controller::wipe(const QString &done, const char *kind, const SameVault &same)
{
    lock();
    // First what may fail: until the vault is gone, the count of wrong passcodes and the rest stay.
    const Removal vault = removeVault(vaultPath(), m_owner, same);
    if (vault.what == Result::Changed) { // the count stays too: it goes on for the vault that is there now
        m_vaultUnreadable = false;
        m_unknownFile.clear();
        say(tr("Another copy of %1 saved the vault in the same moment, so that vault was not erased. Close that copy, then "
               "unlock %1.").arg(brandName()), "warning");
        emit tick();
        return false;
    }
    if (!vault) {
        say(tr("Could not erase the vault file. %1").arg(diskProblem({vault.what, vault.error, vault.where.isEmpty() ? vaultPath() : vault.where})));
        emit tick();
        return false;
    }
    if (m_up)
        m_up->unregister();
    // If a loss of power could bring the vault back, its count of wrong passcodes has to be there.
    QJsonObject o;
    bool stateLeft = false;
    if (vault.what == Result::Yes) {
        const Content state = readState(&o);
        stateLeft = state.what == Content::Refused || (state.what == Content::Fine && !removePlain(statePath(), m_owner));
        if (!stateLeft)
            m_stateFile.clear();
    }
    m_stateUnsaved = false;
    m_failures = 0;
    m_lastFailureMs = 0;
    m_upToken.clear();
    m_latestToken.clear();
    m_pending.clear();
    m_vaultUnreadable = m_unpairOpen = false;
    m_unknownFile.clear();
    setState(QStringLiteral("setup"));
    setPushStatus(tr("Push stopped. Restart %1 after setting it up again.").arg(brandName()));
    // Said even after an erase that is certain: this app deletes only the file it made.
    QStringList left;
    if (!vault.target.isEmpty())
        left << tr("The vault was only a link. The file it leads to is still there, with your codes in it: %1.").arg(vault.target);
    if (vault.otherName)
        left << tr("The vault file has another name on this phone, and your codes are still in it there. Search your copies and backups.");
    if (!vault.copies.isEmpty())
        left << tr("These may be copies of the vault, with your codes in them, and were not deleted: %1.").arg(vault.copies.join(QStringLiteral(", ")));
    if (stateLeft)
        left << tr("This was not deleted either; it holds no codes: %1.").arg(statePath());
    QString text = done;
    if (!left.isEmpty())
        text = tr("%1 But not everything is gone. %2 Delete what you do not need yourself.").arg(text, left.join(QLatin1Char(' ')));
    if (vault.what == Result::Unsure)
        text = tr("%1 A loss of power could bring the vault back. %2").arg(text, diskProblem({vault.what, vault.error}));
    say(text, text == done ? kind : "warning");
    return true;
}

QString Controller::readOnlyWhy() const
{
    if (m_linked)
        return tr("%1's vault is a link, so nothing is changed in the file it leads to: %2. To change it here, put the file itself "
                  "in the place of the link.").arg(brandName(), QFileInfo(vaultPath()).symLinkTarget());
    return tr("A newer version of %1 wrote this vault, so this one changes nothing in it. Install the newest %1.").arg(brandName());
}

bool Controller::refuseReadOnly()
{
    if (m_readOnly)
        say(readOnlyWhy());
    return m_readOnly;
}

Result Controller::saveVault(const QJsonObject &before)
{
    const Result r = m_readOnly ? Result{} : m_vault->save(m_owner);
    if (r.what == Result::Beside) // also when the caller says nothing
        saySaved(r, tr("Saved."));
    if (r)
        return r;
    m_vault->data = before;
    if (!refuseReadOnly())
        say(r.what == Result::Changed
                ? tr("Another copy of %1 changed the vault, so nothing was changed here. Close that copy, then lock and unlock %1.").arg(brandName())
                : tr("Could not save, so nothing was changed. %1").arg(diskProblem(r)));
    emit pairingChanged();
    emit tick();
    return r;
}

void Controller::clearChallenge()
{
    m_challenge.reset();
    m_challengeBody.clear();
}

// ---- TOTP ---------------------------------------------------------------------------------

QVariantList Controller::accounts() const
{
    QVariantList out;
    if (!m_vault)
        return out;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const Listed &listed : readable(m_vault->data.value(QStringLiteral("totp")).toArray())) {
        const TotpEntry *e = &listed.entry;
        out.append(QVariantMap{{QStringLiteral("id"), e->id},
                               {QStringLiteral("title"), e->title},
                               {QStringLiteral("code"), displayCode(totpCode(*e, now))},
                               {QStringLiteral("requiresReenrolment"), e->secret.size() < kMinTotpSecretBytes},
                               {QStringLiteral("shortKey"), e->secret.size() >= kMinTotpSecretBytes
                                                                && e->secret.size() < kRecommendedTotpSecretBytes},
                               {QStringLiteral("remaining"), int(e->period - now % e->period)},
                               {QStringLiteral("period"), e->period}});
    }
    return out;
}

int Controller::unreadableAccounts() const
{
    int n = 0;
    if (m_vault)
        for (const QJsonValue &v : m_vault->data.value(QStringLiteral("totp")).toArray())
            n += !TotpEntry::fromJson(v.toObject());
    return n;
}

bool Controller::addAccount(const QString &uri)
{
    if (refuseReadOnly())
        return false;
    auto e = parseOtpauth(uri);
    if (!m_vault || !e) {
        say(tr("Use a valid otpauth://totp link or setup key with at least 80 bits (16 Base32 characters). "
               "If the secret is too short, set up two-step verification again with the account provider."));
        return false;
    }
    const QJsonObject before = m_vault->data;
    QJsonArray list = m_vault->data.value(QStringLiteral("totp")).toArray();
    // Same codes means the same account, whatever its label.
    for (const QJsonValue &v : list) {
        const auto old = TotpEntry::fromJson(v.toObject());
        if (old && old->secret == e->secret && old->algorithm == e->algorithm && old->digits == e->digits
            && old->period == e->period) {
            say(tr("%1 is already in your vault.").arg(old->title), "warning");
            return false;
        }
    }
    list.append(e->toJson());
    m_vault->data.insert(QStringLiteral("totp"), list);
    const Result r = saveVault(before);
    if (!r)
        return false;
    saySaved(r, tr("Added %1.").arg(e->title));
    emit tick();
    return true;
}

bool Controller::addKey(const QString &name, const QString &key)
{
    if (name.trimmed().isEmpty()) {
        say(tr("Name the account."));
        return false;
    }
    QUrl uri;
    uri.setScheme(QStringLiteral("otpauth"));
    uri.setHost(QStringLiteral("totp"));
    uri.setPath(QLatin1Char('/') + name.trimmed(), QUrl::DecodedMode);
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("secret"), QString(key).remove(QRegularExpression(QStringLiteral("[\\s-]"))));
    uri.setQuery(q);
    return addAccount(uri.toString(QUrl::FullyEncoded));
}

void Controller::removeAccount(const QString &id)
{
    if (!m_vault)
        return;
    const QJsonObject before = m_vault->data;
    QJsonArray list = m_vault->data.value(QStringLiteral("totp")).toArray();
    for (const Listed &listed : readable(list)) {
        if (listed.entry.id != id)
            continue;
        list.removeAt(listed.at);
        m_vault->data.insert(QStringLiteral("totp"), list);
        const Result r = saveVault(before);
        if (r && r.what != Result::Yes)
            saySaved(r, tr("Removed %1.").arg(listed.entry.title));
        break;
    }
    emit tick();
}

void Controller::copyCode(const QString &id)
{
    for (const QVariant &v : accounts()) {
        const QVariantMap a = v.toMap();
        if (a.value(QStringLiteral("id")).toString() != id)
            continue;
        const QString copied = a.value(QStringLiteral("code")).toString().remove(QLatin1Char(' '));
        if (copied.isEmpty()) {
            say(tr("This secret is too short. Set up two-step verification again with the account provider."), "warning");
            return;
        }
        QGuiApplication::clipboard()->setText(copied);
        say(tr("Code copied. It is cleared from the clipboard in 30 seconds."), "success");
        QTimer::singleShot(30000, this, [this, copied] {
            if (QGuiApplication::clipboard()->text() == copied)
                QGuiApplication::clipboard()->clear();
        });
    }
}

// ---- Push ---------------------------------------------------------------------------------

void Controller::startPush()
{
    if (ubuntuTouch())
        return;
    m_up = new UnifiedPush(this);
    connect(m_up, &UnifiedPush::failed, this, &Controller::setPushStatus);
    connect(m_up, &UnifiedPush::newEndpoint, this, [this](const QString &endpoint) {
        m_latestToken = endpoint;
        keepState();
        setPushStatus(tr("Ready"));
        refreshPushIfNeeded();
    });
    connect(m_up, &UnifiedPush::unregistered, this, [this] {
        m_latestToken.clear();
        keepState();
        setPushStatus(tr("The push distributor removed %1. Restart %1 to register again.").arg(brandName()));
    });
    connect(m_up, &UnifiedPush::received, this, &Controller::receivePush);
    if (m_upToken.isEmpty()) {
        m_upToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
        keepState();
    }
    if (!m_latestToken.isEmpty())
        setPushStatus(tr("Ready"));
    m_up->start(m_upToken);
}

void Controller::ubuntuPushToken(const QString &token)
{
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9+/=_.:-]{1,512}$"));
    if (!valid.match(token).hasMatch())
        return setPushStatus(tr("Ubuntu Push returned an unusable token."));
    m_latestToken = token;
    keepState();
    setPushStatus(tr("Ready"));
    refreshPushIfNeeded();
}

void Controller::ubuntuPushMessage(const QString &json)
{
    const QJsonObject o = QJsonDocument::fromJson(json.toUtf8()).object();
    auto body = fromB64url(o.value(QStringLiteral("kyauth")).toString().toLatin1());
    if (body && !body->isEmpty() && body->size() <= 4096)
        handlePushBody(*body);
}

void Controller::ubuntuPushError(const QString &status)
{
    setPushStatus(tr("Ubuntu Push error: %1").arg(status.left(100)));
}

std::optional<PushCredential> Controller::currentPush() const
{
    if (!m_vault || m_latestToken.isEmpty())
        return std::nullopt;
    const P256Key key = keyFrom(m_vault->data.value(QStringLiteral("pushKey")));
    const QByteArray auth = QByteArray::fromBase64(m_vault->data.value(QStringLiteral("pushAuth")).toString().toLatin1());
    return PushCredential{ubuntuTouch() ? QStringLiteral("ubuntupush") : QStringLiteral("unifiedpush"),
                          m_latestToken, QString::fromLatin1(b64url(key.pub)), QString::fromLatin1(b64url(auth))};
}

void Controller::receivePush(const QByteArray &body)
{
    if (handlePushBody(body))
        notifyDesktop();
}

bool Controller::handlePushBody(const QByteArray &body)
{
    if (!m_vault) {
        if (m_pending.size() >= 8) // keep the newest: it is the one the user is waiting for
            m_pending.removeFirst();
        m_pending.append(body);
        return true; // sealed until the unlock, so it counts as a request
    }
    const QJsonObject p = m_vault->data.value(QStringLiteral("pairing")).toObject();
    if (p.isEmpty())
        return false;
    auto plain = webPushDecrypt(keyFrom(m_vault->data.value(QStringLiteral("pushKey"))),
                                QByteArray::fromBase64(m_vault->data.value(QStringLiteral("pushAuth")).toString().toLatin1()),
                                body);
    if (!plain)
        return false;
    auto c = parseChallenge(*plain, p.value(QStringLiteral("deviceId")).toString(),
                            p.value(QStringLiteral("userId")).toString(), nowMs());
    if (!c || m_answered.contains(c->challengeId))
        return false;
    m_challenge = c;
    m_challengeBody = body;
    emit tick();
    return true;
}

void Controller::refreshPushIfNeeded()
{
    // Pairing and answering call this again when they finish, so a skipped refresh resumes.
    if (!m_vault || m_busy || m_refreshing || m_readOnly)
        return;
    const QJsonObject p = m_vault->data.value(QStringLiteral("pairing")).toObject();
    auto push = currentPush();
    if (p.isEmpty() || !push || *push == pushFrom(p.value(QStringLiteral("push"))))
        return;
    const QString server = p.value(QStringLiteral("serverUrl")).toString();
    const QString deviceId = p.value(QStringLiteral("deviceId")).toString();
    const qint64 issuedAt = nowMs();
    auto msg = pushTokenMessage(originOf(server), deviceId, issuedAt, *push);
    if (!msg)
        return;
    const QByteArray sig = signDeviceMessage(p.value(QStringLiteral("key")), kHybridPushTokenLabel, *msg);
    if (sig.isEmpty())
        return setPushStatus(tr("Could not sign the push update."));
    QJsonObject body{{QStringLiteral("pushToken"), push->token},
                     {QStringLiteral("pushTransport"), push->transport},
                     {QStringLiteral("pushP256dh"), push->p256dh},
                     {QStringLiteral("pushAuth"), push->auth},
                     {QStringLiteral("issuedAt"), double(issuedAt)},
                     {QStringLiteral("signature"), QString::fromLatin1(sig.toBase64())}};
    const QString url = server + QStringLiteral("/api/notifications/native/devices/")
                      + QString::fromLatin1(QUrl::toPercentEncoding(deviceId)) + QStringLiteral("/push-token");
    const PushCredential sent = *push;
    if (p.contains(QStringLiteral("push"))) {
        // Without an answer nobody knows which one the server holds, so from here on it is unknown.
        const QJsonObject before = m_vault->data;
        QJsonObject unknown = p;
        unknown.remove(QStringLiteral("push"));
        m_vault->data.insert(QStringLiteral("pairing"), unknown);
        if (!saveVault(before))
            return;
    }
    m_refreshing = true;
    requestJson("PUT", url, body, [this, sent, deviceId](int status, const QByteArray &reply) {
        m_refreshing = false;
        if (status < 200 || status > 299)
            return setPushStatus(tr("Could not update push on the server: %1").arg(serverError(status, reply)));
        if (!m_vault)
            return;
        QJsonObject p = m_vault->data.value(QStringLiteral("pairing")).toObject();
        if (p.value(QStringLiteral("deviceId")).toString() != deviceId)
            return; // re-paired meanwhile
        const QJsonObject before = m_vault->data;
        p.insert(QStringLiteral("push"), pushJson(sent));
        m_vault->data.insert(QStringLiteral("pairing"), p);
        if (!saveVault(before))
            return;
        setPushStatus(tr("Ready"));
        refreshPushIfNeeded(); // the token may have changed again while this was in flight
    });
}

void Controller::notifyDesktop()
{
    // Fixed text: nothing about the request leaves the app.
    QDBusInterface n(QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
                     QStringLiteral("org.freedesktop.Notifications"));
    n.asyncCall(QStringLiteral("Notify"), brandName(), 0u, QStringLiteral(KY_APP_ID),
                tr("Sign-in request"), tr("Open %1 to approve or deny.").arg(brandName()), QStringList(),
                QVariantMap{{QStringLiteral("desktop-entry"), QStringLiteral(KY_APP_ID)},
                            {QStringLiteral("urgency"), QVariant::fromValue(uchar(2))}},
                -1);
}

// ---- Pairing ------------------------------------------------------------------------------

QVariantMap Controller::pairing() const
{
    if (!m_vault)
        return {};
    const QJsonObject p = m_vault->data.value(QStringLiteral("pairing")).toObject();
    if (p.isEmpty())
        return {};
    return {{QStringLiteral("server"), shownOrigin(p.value(QStringLiteral("serverUrl")).toString())},
            {QStringLiteral("userId"), p.value(QStringLiteral("userId")).toString()},
            {QStringLiteral("username"), p.value(QStringLiteral("username")).toString()}};
}

QVariantMap Controller::readPairing(const QString &code)
{
    if (!m_vault)
        return {};
    QString error;
    const auto req = parsePairing(code, QDateTime::currentSecsSinceEpoch(), &error);
    if (!req) {
        say(error);
        return {};
    }
    const QString host = QUrl(originOf(req->serverUrl)).host(QUrl::FullyEncoded);
    return {{QStringLiteral("server"), shownOrigin(req->serverUrl)},
            {QStringLiteral("userId"), req->userId},
            {QStringLiteral("username"), req->username},
            {QStringLiteral("krotri"), krotri() && host.endsWith(QLatin1String(".krotri.app"))}};
}

void Controller::pair(const QString &code)
{
    if (!m_vault || m_busy || refuseReadOnly())
        return;
    QString error;
    auto req = parsePairing(code, QDateTime::currentSecsSinceEpoch(), &error);
    if (!req)
        return say(error);
    auto push = currentPush();
    if (!push)
        return say(tr("Push is not ready yet: %1").arg(m_pushStatus), "warning");
    submitPairing(*req, *push, hybridSigAvailable());
}

void Controller::submitPairing(const PairingRequest &r, const PushCredential &sent, bool useHybrid)
{
    if (!m_vault)
        return say(tr("Locked before pairing finished. Pair again."), "warning");

    QByteArray pubBytes;
    QJsonObject storedKey;
    if (useHybrid) {
        if (auto hk = generateHybridSig()) {
            pubBytes = hk->pub;
            storedKey = hybridKeyJson(*hk);
        } else {
            useHybrid = false;
        }
    }
    if (!useHybrid) {
        const P256Key key = generateP256();
        pubBytes = spkiDer(key);
        storedKey = keyJson(key);
    }

    const QString deviceName = tr("%1 on %2").arg(brandName(), QSysInfo::machineHostName().left(60));
    // Serialized once: the proof covers these exact bytes.
    const QByteArray body = QJsonDocument(registrationBody(
                                              r, deviceName,
                                              m_vault->data.value(QStringLiteral("deviceIdentifier")).toString(),
                                              pubBytes, sent))
                                .toJson(QJsonDocument::Compact);
    const QString origin = originOf(r.serverUrl);
    const QByteArray proofKey = r.pairingToken.isEmpty() ? QByteArray() : pairingKey(r.pairingToken);
    setBusy(true);
    request("POST", r.registrationUrl, body, proofKey.isEmpty() ? QByteArray() : pairingProof(proofKey, origin, body),
            [this, r, storedKey, useHybrid, sent, body, origin, proofKey](int status, const QByteArray &reply,
                                                                          const QByteArray &replyProof) {
        setBusy(false);
        // Older servers only accept P-256 SPKI and reject before consuming the pairing token.
        if (useHybrid && status == 400
            && serverError(status, reply).contains(QStringLiteral("P-256"), Qt::CaseInsensitive))
            return submitPairing(r, sent, false);
        if (!proofKey.isEmpty() && status >= 200 && status <= 299
            && !pairingReplyVerified(proofKey, origin, body, reply, replyProof))
            return say(tr("The server's pairing reply could not be verified."));
        QString error;
        const auto deviceId = parseRegistration(status, reply, r.userId, &error);
        if (!deviceId && (status == 0 || status >= 500)) // it may have paired: a new code replaces that
            return say(tr("%1 may or may not have paired this phone. Make a new code there and pair again. (%2)")
                           .arg(shownOrigin(origin), error));
        if (!deviceId)
            return say(tr("Pairing failed: %1").arg(error));
        if (!m_vault)
            return say(tr("Locked before pairing finished. Pair again."), "warning");
        const QJsonObject before = m_vault->data;
        m_vault->data.insert(QStringLiteral("pairing"),
                             QJsonObject{{QStringLiteral("serverUrl"), r.serverUrl},
                                         {QStringLiteral("username"), r.username},
                                         {QStringLiteral("deviceId"), *deviceId},
                                         {QStringLiteral("userId"), r.userId},
                                         {QStringLiteral("key"), storedKey},
                                         {QStringLiteral("push"), pushJson(sent)}});
        const Result saved = saveVault(before);
        if (!saved) // the server is a step ahead
            return say(tr("%1 paired this phone, but the phone could not save it: %2 Then make a new code and pair again.")
                           .arg(shownOrigin(origin), m_notice));
        m_unpairOpen = false;
        clearChallenge();
        saySaved(saved, tr("Paired. Sign-in requests will appear here."));
        emit pairingChanged();
        refreshPushIfNeeded(); // the endpoint may have changed while pairing
    });
}

void Controller::unpair()
{
    if (!m_vault || m_busy || refuseReadOnly())
        return;
    const QJsonObject p = m_vault->data.value(QStringLiteral("pairing")).toObject();
    if (p.isEmpty())
        return;
    const QString server = p.value(QStringLiteral("serverUrl")).toString(), shown = shownOrigin(server);
    const QString deviceId = p.value(QStringLiteral("deviceId")).toString();
    const auto stillPaired = [this](const QString &why) {
        m_unpairOpen = true;
        emit tick();
        say(tr("Still paired on this phone. %1").arg(why), "warning");
    };
    const qint64 issuedAt = nowMs();
    const auto msg = deviceRevokeMessage(originOf(server), deviceId, issuedAt);
    const QByteArray sig =
        msg ? signDeviceMessage(p.value(QStringLiteral("key")), kHybridDeviceRevokeLabel, *msg) : QByteArray();
    if (sig.isEmpty())
        return stillPaired(tr("It could not sign the request to %1. Remove this phone in your account there.").arg(shown));
    const QString url = server + QStringLiteral("/api/notifications/native/devices/")
                      + QString::fromLatin1(QUrl::toPercentEncoding(deviceId)) + QStringLiteral("/revoke");
    setBusy(true);
    say(tr("Asking %1 to remove this phone…").arg(shown), "info");
    // The server first: it needs the key that goes with the pairing. It says yes again to a repeat.
    requestJson("POST", url, {{QStringLiteral("issuedAt"), double(issuedAt)},
                              {QStringLiteral("signature"), QString::fromLatin1(sig.toBase64())}},
                [this, shown, stillPaired](int status, const QByteArray &reply) {
        setBusy(false);
        if (!m_vault)
            return say(tr("Locked before unpairing finished. Unlock and unpair again."), "warning");
        if (status == 409 && QJsonDocument::fromJson(reply).object().value(QStringLiteral("error")).toString()
                                 == QLatin1String("required_factor")) {
            m_unpairOpen = false; // a clear answer
            emit tick();
            return say(tr("Still paired: your account needs this phone to sign in. Add another way to sign in at %1 "
                          "first, then unpair.").arg(shown), "warning");
        }
        if (status >= 200 && status <= 299)
            return dropPairing(tr("Unpaired. %1 removed this phone.").arg(shown));
        if (status == 0 || status >= 500)
            return stillPaired(tr("%1 gave no clear answer, so it may or may not have removed this phone. Your account may "
                                  "still need it to sign in.").arg(shown));
        stillPaired(tr("%1 did not remove this phone (%2). Your account may still need it to sign in.").arg(shown).arg(status));
    });
}

void Controller::forgetPairing()
{
    if (!m_vault || m_busy || !unpairOpen() || refuseReadOnly())
        return;
    const QString server = m_vault->data.value(QStringLiteral("pairing")).toObject().value(QStringLiteral("serverUrl")).toString();
    dropPairing(tr("Removed from this phone only. %1 may still list it: remove it in your account there.").arg(shownOrigin(server)));
}

void Controller::dropPairing(const QString &notice)
{
    const QJsonObject before = m_vault->data;
    m_vault->data.remove(QStringLiteral("pairing"));
    const Result r = saveVault(before);
    if (!r)
        return say(tr("This phone still holds the pairing: %1 Then unpair again.").arg(m_notice));
    m_unpairOpen = false;
    clearChallenge();
    saySaved(r, notice, "info");
    emit pairingChanged();
    emit tick();
}

// ---- Push MFA -----------------------------------------------------------------------------

QVariantMap Controller::challenge() const
{
    if (!m_challenge)
        return {};
    return {{QStringLiteral("id"), m_challenge->challengeId},
            {QStringLiteral("purpose"), m_challenge->purpose},
            {QStringLiteral("title"), m_challenge->title},
            {QStringLiteral("body"), m_challenge->body},
            {QStringLiteral("expiresIn"), int(qMax<qint64>(0, (m_challenge->expiresAtMs - nowMs()) / 1000))}};
}

void Controller::approve(const QString &challengeId, const QString &digits)
{
    static const QRegularExpression twoDigits(QStringLiteral("^\\d{2}$"));
    if (!twoDigits.match(digits).hasMatch())
        return say(tr("Type the 2-digit number shown on the sign-in screen."), "warning");
    respond(challengeId, true, digits);
}

void Controller::deny(const QString &challengeId) { respond(challengeId, false, {}); }

void Controller::respond(const QString &challengeId, bool approve, const QString &digits)
{
    if (!m_vault || !m_challenge || m_busy)
        return;
    if (m_challenge->challengeId != challengeId)
        return say(tr("A newer request replaced that one. Check the number again."), "warning");
    const QJsonObject p = m_vault->data.value(QStringLiteral("pairing")).toObject();
    const QString server = p.value(QStringLiteral("serverUrl")).toString();
    const QString deviceId = p.value(QStringLiteral("deviceId")).toString();
    const Challenge c = *m_challenge;
    const QByteArray pushed = m_challengeBody;
    auto msg = pushResponseMessage(originOf(server), p.value(QStringLiteral("userId")).toString(), deviceId, c,
                                   approve, digits);
    const QByteArray sig =
        msg ? signDeviceMessage(p.value(QStringLiteral("key")), kHybridPushResponseLabel, *msg) : QByteArray();
    if (sig.isEmpty())
        return say(tr("Could not sign the answer."));
    const QJsonObject body{{QStringLiteral("challengeId"), c.challengeId},
                           {QStringLiteral("deviceId"), deviceId},
                           {QStringLiteral("selectedDigits"), approve ? digits : QString()},
                           {QStringLiteral("approve"), approve},
                           {QStringLiteral("signature"), QString::fromLatin1(sig.toBase64())}};
    setBusy(true);
    requestJson("POST", server + QStringLiteral("/api/mfa/push/respond"), body,
            [this, c, pushed, approve](int status, const QByteArray &reply) {
                setBusy(false);
                QString error;
                const Decision d = parseDecision(status, reply, c.challengeId, &error);
                // Answered (or refused) by the server: never offer it again, even if a lock requeued it.
                // Keep it when the server did not decide: no response, 429 or 5xx.
                if (status > 0 && status < 500 && status != 429) {
                    m_answered.insert(c.challengeId, c.expiresAtMs); // and any re-delivery of it
                    m_pending.removeAll(pushed); // frees its queue slot now
                    if (m_challenge && m_challenge->challengeId == c.challengeId)
                        clearChallenge();
                }
                std::optional<bool> sentBefore; // an earlier answer to it got no reply
                if (status != 429 && m_unsure.contains(c.challengeId))
                    sentBefore = m_unsure.take(c.challengeId);
                emit tick();
                refreshPushIfNeeded();
                if (d == Decision::Error && (status == 0 || status >= 500 || (status >= 200 && status <= 299))) {
                    // An approval is never forgotten for a later "no" that got lost as well.
                    m_unsure.insert(c.challengeId, approve || sentBefore.value_or(false));
                    return say(tr("Your answer may or may not have arrived: look at the sign-in screen. (%1)").arg(error));
                }
                if (d == Decision::Error && sentBefore)
                    return say(*sentBefore ? tr("The server took no second answer. Your approval may have counted. "
                                                "If you did not mean it, end that session in your account.")
                                           : tr("The server took no second answer. Your first one, a denial, may have counted."),
                               "warning");
                if (d == Decision::Error)
                    return say(tr("Not sent: %1").arg(error));
                if (!approve)
                    return say(tr("Denied."), "info");
                if (d == Decision::Approved)
                    return say(tr("Approved."), "success");
                say(tr("Not approved. The number did not match; sign in again."));
            });
}

// ---- Plumbing -----------------------------------------------------------------------------

void Controller::requestJson(const QByteArray &verb, const QString &url, const QJsonObject &body,
                             std::function<void(int, const QByteArray &)> done)
{
    request(verb, url, QJsonDocument(body).toJson(QJsonDocument::Compact), {},
            [done](int status, const QByteArray &reply, const QByteArray &) { done(status, reply); });
}

void Controller::request(const QByteArray &verb, const QString &url, const QByteArray &body,
                         const QByteArray &pairingProof, Done done)
{
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
    req.setRawHeader("Accept", "application/json");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    // Qt 5.15's pre-data encrypted signal is only reliable for HTTP/1.
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    req.setTransferTimeout(10000);
    if (!pairingProof.isEmpty())
        req.setRawHeader(kPairingProofHeader, pairingProof);
    if (req.url().scheme() != QLatin1String("https"))
        return done(0, {}, {});
    const auto unavailableTls = [this, &done] {
        const QString error = tr("Secure networking is unavailable. Install Qt's OpenSSL 3 TLS backend.");
        say(error);
        done(0, QJsonDocument(QJsonObject{{QStringLiteral("error"), error}}).toJson(QJsonDocument::Compact), {});
    };
#if QT_VERSION >= QT_VERSION_CHECK(6, 1, 0)
    if (QSslSocket::activeBackend() != QLatin1String("openssl")
        && !QSslSocket::setActiveBackend(QStringLiteral("openssl")))
        return unavailableTls();
#endif
    // Qt 5.15/6.0 select their backend at build time. Check QtNetwork's actual
    // runtime, not the independent OpenSSL::Crypto library used by the vault.
    if (!QSslSocket::supportsSsl()
        || !QSslSocket::sslLibraryVersionString().startsWith(QLatin1String("OpenSSL "))
        || QSslSocket::sslLibraryVersionNumber() < 0x30000000L)
        return unavailableTls();
    QSslConfiguration tls = req.sslConfiguration();
    tls.setProtocol(QSsl::TlsV1_2OrLater);
    // Keep OpenSSL's default groups: >=3.5 offers X25519MLKEM768 alongside
    // classical groups. A classical-only curve list here would disable PQ TLS.
    tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
    // Level 2 enforces exchange/signature strength, but newer OpenSSL estimates
    // RSA-2047 as 112 bits. Enforce literal certificate sizes as well.
    tls.setBackendConfigurationOption(QByteArrayLiteral("CipherString"),
                                      QByteArrayLiteral("DEFAULT@SECLEVEL=2"));
    QList<QSslCertificate> anchors;
    for (const QSslCertificate &cert : tls.caCertificates())
        if (tlsCertificateKeyAllowed(cert.toDer()))
            anchors.append(cert);
    // Also disables on-demand roots: no omitted weak anchor can enter the chain.
    // An empty explicit list remains empty, rather than falling back to OS trust.
    tls.setCaCertificates(anchors);
    tls.setSessionTicket(QByteArray());
    tls.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
    tls.setSslOption(QSsl::SslOptionDisableSessionPersistence, true);
    tls.setSslOption(QSsl::SslOptionDisableSessionTickets, true);
    req.setSslConfiguration(tls);
    QNetworkReply *reply = m_net.sendCustomRequest(req, verb, body);
    // Qt buffers a body until it finishes, and the transfer timeout only catches silence:
    // bound both the size and the total time, so a bad server can neither fill memory nor hold `busy`.
    reply->setReadBufferSize(kMaxReplyBytes + 1);
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received, qint64) {
        if (received > kMaxReplyBytes)
            reply->abort();
    });
    QTimer::singleShot(30000, reply, &QNetworkReply::abort);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        reply->deleteLater();
        const QByteArray body = reply->isReadable() ? reply->read(kMaxReplyBytes + 1) : QByteArray();
        if (reply->error() == QNetworkReply::OperationCanceledError || body.size() > kMaxReplyBytes)
            return done(0, {}, {});
        done(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), body,
             reply->rawHeader(kPairingProofHeader));
    });
}

void Controller::setState(const QString &s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit stateChanged();
}

void Controller::setBusy(bool b)
{
    if (m_busy == b)
        return;
    m_busy = b;
    emit busyChanged();
}

void Controller::say(const QString &text, const char *kind)
{
    m_notice = text;
    m_noticeKind = QLatin1String(kind);
    emit noticeChanged();
}

void Controller::lookNotSaved(const Result &why)
{
    say(tr("The look stays only until %1 closes. %2").arg(brandName(), diskProblem(why)), "warning");
}

void Controller::clearNotice() { say({}, "info"); }

QString Controller::pushState() const
{
    if (m_pushStatus.isEmpty() || m_pushStatus == tr("Starting push…"))
        return QStringLiteral("waiting");
    return m_pushStatus == tr("Ready") ? QStringLiteral("ready") : QStringLiteral("error");
}

void Controller::setPushStatus(const QString &s)
{
    if (m_pushStatus == s)
        return;
    m_pushStatus = s;
    emit pushStatusChanged();
}
