#include "form.h"

#include <QJsonArray>
#include <QJsonDocument>

namespace ky {
namespace {
QJsonObject parse(const char *text) { return QJsonDocument::fromJson(QByteArray(text).replace('\'', '"')).object(); }

bool fitsOne(const QJsonValue &value, const QJsonArray &forms)
{
    for (const QJsonValue &form : forms)
        if (fits(value, form))
            return true;
    return false;
}
} // namespace

bool fits(const QJsonValue &value, const QJsonValue &form)
{
    if (value.type() != form.type())
        return false;
    if (form.isArray()) {
        const QJsonArray list = value.toArray(), forms = form.toArray();
        for (const QJsonValue &v : list)
            if (!fitsOne(v, forms))
                return false;
        return true;
    }
    if (!form.isObject())
        return true;
    const QJsonObject o = value.toObject(), names = form.toObject();
    int known = 0;
    for (auto it = names.begin(); it != names.end(); ++it) {
        QString name = it.key();
        const bool optional = name.endsWith(QLatin1Char('?')), several = name.endsWith(QLatin1Char('|'));
        if (optional || several)
            name.chop(1);
        const QJsonValue v = o.value(name);
        if (v.isUndefined() && optional)
            continue;
        if (several ? !fitsOne(v, it.value().toArray()) : !fits(v, it.value()))
            return false;
        ++known;
    }
    return known == o.size();
}

QJsonObject vaultForm()
{
    return parse("{'deviceIdentifier':'','pushAuth':'','pushKey':{'priv':'','pub':''},"
                 "'totp':[{'id':'','title':'','issuer':'','secret':'','algorithm':'','digits':0,'period':0}],"
                 "'pairing?':{'serverUrl':'','username':'','deviceId':'','userId':'',"
                 "'key|':[{'priv':'','pub':''},{'alg':'','mldsaSeed':'','edSeed':'','pub':''}],"
                 "'push?':{'transport':'','token':'','p256dh':'','auth':''}}}");
}

QJsonObject vaultHeaderForm()
{
    return parse("{'v':0,'kdf':{'alg':'','n':0,'r':0,'p':0,'salt':''},'data':''}");
}

QJsonObject stateForm()
{
    return parse("{'failures?':0,'lastFailureMs?':0,'unifiedPushToken?':'','pushToken?':''}");
}

} // namespace ky
