#pragma once

#include "brand.h"
#include "protocol.h"
#include "totp.h"
#include "vault.h"

#include <QHash>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QObject>
#include <QTimer>
#include <QVariantList>
#include <functional>
#include <optional>

class UnifiedPush;

// Everything the QML sees. Secrets live only in m_vault while unlocked.
class Controller : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)          // setup | locked | unlocked | blocked
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)
    Q_PROPERTY(QString noticeKind READ noticeKind NOTIFY noticeChanged) // danger | warning | success | info
    Q_PROPERTY(int retryIn READ retryIn NOTIFY tick)
    Q_PROPERTY(int attemptsLeft READ attemptsLeft NOTIFY tick)   // wrong passcodes left before the erase
    Q_PROPERTY(bool vaultUnreadable READ vaultUnreadable NOTIFY tick) // the last unlock could not read the vault
    Q_PROPERTY(QVariantList accounts READ accounts NOTIFY tick)
    Q_PROPERTY(int unreadableAccounts READ unreadableAccounts NOTIFY tick) // kept in the vault, not in `accounts`
    // The vault holds something this version does not know, or is a link: codes are shown and nothing is changed.
    Q_PROPERTY(bool readOnly READ readOnly NOTIFY tick)
    Q_PROPERTY(QString readOnlyWhy READ readOnlyWhy NOTIFY tick)
    // The server gave no clear yes to the last unpairing: try again, or forget the pairing here only.
    Q_PROPERTY(bool unpairOpen READ unpairOpen NOTIFY tick)
    Q_PROPERTY(QVariantMap pairing READ pairing NOTIFY pairingChanged)
    Q_PROPERTY(QString pushStatus READ pushStatus NOTIFY pushStatusChanged)
    Q_PROPERTY(QString pushState READ pushState NOTIFY pushStatusChanged)   // ready | waiting | error
    Q_PROPERTY(QVariantMap challenge READ challenge NOTIFY tick)
    // Why the app does not even open its data folder, or stopped using it; only in the state "blocked".
    Q_PROPERTY(QString blocked READ blocked NOTIFY stateChanged)
    Q_PROPERTY(bool ubuntuTouch READ ubuntuTouch CONSTANT)
    Q_PROPERTY(bool qrScanner READ qrScanner CONSTANT)
    Q_PROPERTY(QString license READ license CONSTANT)
    // Names and links of this brand build (cmake/brand.cmake). The Ky build has no legal pages.
    Q_PROPERTY(QString brandName READ brandName CONSTANT)
    Q_PROPERTY(QString identityName READ identityName CONSTANT)
    Q_PROPERTY(bool krotri READ krotri CONSTANT)
    Q_PROPERTY(QString ubuntuPushAppId READ ubuntuPushAppId CONSTANT)
    Q_PROPERTY(QString operatorLine READ operatorLine CONSTANT)
    Q_PROPERTY(QString eulaUrl READ eulaUrl CONSTANT)
    Q_PROPERTY(QString privacyUrl READ privacyUrl CONSTANT)

public:
    // `owner` is this process's hold on the folder. Without one the folder is only watched, which is for tests.
    Controller(const QString &dataDir, const ky::ScryptParams &kdf, std::shared_ptr<ky::Owner> owner = {},
               QObject *parent = nullptr);

    void startPush(); // Nura: UnifiedPush over D-Bus. Ubuntu Touch push starts from QML.

    QString state() const { return m_state; }
    bool busy() const { return m_busy; }
    QString notice() const { return m_notice; }
    QString noticeKind() const { return m_noticeKind; }
    int retryIn() const;
    int attemptsLeft() const { return qMax(0, ky::kWipeAfterFailures - m_failures); }
    bool vaultUnreadable() const { return m_vaultUnreadable; }
    QVariantList accounts() const;
    int unreadableAccounts() const;
    bool readOnly() const { return m_readOnly; }
    QString readOnlyWhy() const;
    bool unpairOpen() const { return m_unpairOpen && !pairing().isEmpty(); }
    QVariantMap pairing() const;
    QString pushStatus() const { return m_pushStatus; }
    QString pushState() const;
    QVariantMap challenge() const;
    QString blocked() const;
    bool ubuntuTouch() const;
    bool qrScanner() const;
    QString license() const;
    static QString brandName() { return QStringLiteral(KY_BRAND_NAME); }
    static QString identityName() { return QStringLiteral(KY_IDENTITY_NAME); }
    static QString ubuntuPushAppId() { return QStringLiteral(KY_CLICK_NAME "_" KY_EXECUTABLE); }
    static bool krotri() { return KY_BRAND_KROTRI; }
    static QString operatorLine() { return QStringLiteral(KY_OPERATOR_LINE); }
    static QString eulaUrl() { return QStringLiteral(KY_EULA_URL); }
    static QString privacyUrl() { return QStringLiteral(KY_PRIVACY_URL); }

    Q_INVOKABLE void createPasscode(const QString &passcode, const QString &confirm);
    Q_INVOKABLE void unlock(const QString &passcode);
    Q_INVOKABLE void lock();
    // Only after an unlock found the vault file unreadable, which is never counted towards the erase.
    Q_INVOKABLE void eraseUnreadable();
    Q_INVOKABLE bool addAccount(const QString &uri);
    Q_INVOKABLE bool addKey(const QString &name, const QString &key); // a typed Base32 setup key
    Q_INVOKABLE void removeAccount(const QString &id);
    Q_INVOKABLE void copyCode(const QString &id);
    // Where a pairing code leads, for the user to confirm: server (its origin), userId, username
    // (the code's word only), and krotri when it is Krotri's own. Empty while locked, and for a code
    // pair() would refuse (with a notice).
    Q_INVOKABLE QVariantMap readPairing(const QString &code);
    Q_INVOKABLE void pair(const QString &code);
    // Asks the server to remove this device, and forgets the pairing only once it has said yes: the account
    // may need this phone to sign in.
    Q_INVOKABLE void unpair();
    // Forgets the pairing without the server's yes. Only after unpair() did not get one.
    Q_INVOKABLE void forgetPairing();
    // `challengeId` is the request the screen showed; a replaced request is refused.
    Q_INVOKABLE void approve(const QString &challengeId, const QString &digits);
    Q_INVOKABLE void deny(const QString &challengeId);
    Q_INVOKABLE void clearNotice();
    void lookNotSaved(const ky::Result &why); // Theme::notSaved

    // Ubuntu Touch PushClient glue.
    Q_INVOKABLE void ubuntuPushToken(const QString &token);
    Q_INVOKABLE void ubuntuPushMessage(const QString &json);
    Q_INVOKABLE void ubuntuPushError(const QString &status);

signals:
    void stateChanged();
    void busyChanged();
    void noticeChanged();
    void tick();
    void pairingChanged();
    void pushStatusChanged();

private:
    void setState(const QString &s);
    // False when the data folder is no longer this copy's. Then the app is locked and "blocked" until a new start.
    bool ours();
    void setBusy(bool b);
    // `kind` only colours the notice: danger | warning | success | info.
    void say(const QString &text, const char *kind = "danger");
    void setPushStatus(const QString &s);
    // state.json, and what is in it. Refused also when a member this version needs has another form.
    ky::Content readState(QJsonObject *o);
    void loadState(); // if the file is not the one that was read or written last
    ky::Result saveState();
    void keepState(); // saveState(), again and again until the disk confirms it
    // Saves the vault. If nothing was written, restores `before` and reports it.
    ky::Result saveVault(const QJsonObject &before);
    bool refuseReadOnly(); // true, with a notice, when nothing may be changed
    // Says that something was saved, and adds it when the disk did not confirm that.
    void saySaved(const ky::Result &r, const QString &text, const char *kind = "success");
    QString diskProblem(const ky::Result &r) const;
    void clearChallenge();
    // Says `done`, and what is not. False, with nothing else changed, if the vault file could not be erased.
    bool wipe(const QString &done, const char *kind, const ky::SameVault &same);
    QString vaultPath() const { return m_dir + QStringLiteral("/vault.json"); }
    QString statePath() const { return m_dir + QStringLiteral("/state.json"); }
    bool vaultThere() const; // also when it cannot be read, or is a link to storage that is away
    void dropPairing(const QString &notice);
    QString unreadableNotice() const;
    ky::Result resetFailures(); // tried again until the disk confirms it
    void onUnlocked(ky::Vault vault);

    std::optional<ky::PushCredential> currentPush() const;
    bool handlePushBody(const QByteArray &body); // false: nothing here for the user
    void receivePush(const QByteArray &body);
    void refreshPushIfNeeded();
    void submitPairing(const ky::PairingRequest &r, const ky::PushCredential &sent, bool useHybrid);
    void respond(const QString &challengeId, bool approve, const QString &digits);

protected:
    virtual void notifyDesktop(); // virtual so tests can count
    using Done = std::function<void(int status, const QByteArray &body, const QByteArray &pairingProof)>;
    // HTTPS JSON request; status 0 means no response. A non-empty `pairingProof` is sent as
    // kPairingProofHeader, and the reply's header is handed back. Virtual so tests can answer it.
    virtual void request(const QByteArray &verb, const QString &url, const QByteArray &body,
                         const QByteArray &pairingProof, Done done);
    void requestJson(const QByteArray &verb, const QString &url, const QJsonObject &body,
                     std::function<void(int, const QByteArray &)> done);

private:
    friend class TestController;
    friend class TestChains;

    QString m_dir;
    std::shared_ptr<ky::Owner> m_owner;
    ky::ScryptParams m_kdf;
    QString m_state;
    bool m_busy = false;
    QString m_notice;
    QString m_noticeKind;
    QString m_pushStatus;
    std::optional<ky::Vault> m_vault;
    std::optional<ky::Challenge> m_challenge;
    QByteArray m_challengeBody; // its encrypted push, requeued if locked before an answer
    quint64 m_epoch = 0;        // bumped by lock(): a KDF result from an older epoch is dropped
    bool m_refreshing = false;
    QList<QByteArray> m_pending; // encrypted pushes that arrived while locked
    QHash<QString, qint64> m_answered; // challenge ID -> expiry: answered, never shown again
    QHash<QString, bool> m_unsure; // challenge ID -> approved: sent, and no word whether it arrived
    bool m_vaultUnreadable = false;
    QByteArray m_unknownFile; // ...the file, when its passcode is right and its contents are not a vault
    bool m_readOnly = false;
    bool m_linked = false; // ...because the vault is a link
    bool m_unpairOpen = false;
    QTimer m_ticker;
    QNetworkAccessManager m_net;
    UnifiedPush *m_up = nullptr;

    // state.json: not secret, readable while locked.
    QByteArray m_stateFile; // its bytes as last read or written
    bool m_stateRefused = false; // something is there that this version cannot count in
    int m_failures = 0;
    bool m_stateUnsaved = false;
    qint64 m_stateRetryMs = 0;
    qint64 m_lastFailureMs = 0;
    QString m_upToken;
    QString m_latestToken; // UnifiedPush endpoint or Ubuntu Push token
};
