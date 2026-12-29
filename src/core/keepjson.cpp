#include "keepjson.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QVector>

namespace ky {
namespace {

QJsonValue parse(const QByteArray &text) { return QJsonDocument::fromJson('[' + text + ']').array().at(0); }

QByteArray print(const QJsonValue &v)
{
    const QByteArray list = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
    return list.mid(1, list.size() - 2);
}

// Cuts the inside of an object or a list at `at`, outside of strings and of anything nested.
QVector<QByteArray> cut(const QByteArray &text, char at)
{
    QVector<QByteArray> parts;
    int depth = 0, from = 0;
    bool quoted = false, escaped = false;
    for (int i = 0; i < text.size(); ++i) {
        const char c = text.at(i);
        if (escaped) {
            escaped = false;
        } else if (quoted) {
            if (c == '\\')
                escaped = true;
            else
                quoted = c != '"';
        } else if (c == '"') {
            quoted = true;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            --depth;
        } else if (c == at && depth == 0) {
            parts << text.mid(from, i - from).trimmed();
            from = i + 1;
        }
    }
    const QByteArray last = text.mid(from).trimmed();
    if (!last.isEmpty())
        parts << last;
    return parts;
}

QByteArray inside(const QByteArray &text)
{
    const QByteArray t = text.trimmed();
    return t.mid(1, t.size() - 2);
}

} // namespace

QByteArray keepJson(const QJsonValue &now, const QByteArray &was)
{
    const QJsonValue before = was.isEmpty() ? QJsonValue(QJsonValue::Undefined) : parse(was);
    if (!before.isUndefined() && before == now)
        return was;
    QByteArray out;
    const auto add = [&out](const QByteArray &part) {
        if (!out.isEmpty())
            out += ',';
        out += part;
    };
    if (now.isObject() && before.isObject()) {
        const QJsonObject o = now.toObject();
        QVector<QByteArray> names, values;
        QStringList keys;
        for (const QByteArray &member : cut(inside(was), ',')) {
            const QVector<QByteArray> halves = cut(member, ':');
            names << halves.at(0);
            values << member.mid(member.indexOf(':', halves.at(0).size()) + 1).trimmed();
            keys << parse(halves.at(0)).toString();
        }
        QHash<QString, int> last; // a name that is there twice counts the last time; the others stay
        for (int i = 0; i < keys.size(); ++i)
            last.insert(keys.at(i), i);
        for (int i = 0; i < keys.size(); ++i)
            if (o.contains(keys.at(i)))
                add(names.at(i) + ':' + (last.value(keys.at(i)) == i ? keepJson(o.value(keys.at(i)), values.at(i)) : values.at(i)));
        for (auto it = o.begin(); it != o.end(); ++it)
            if (!last.contains(it.key()))
                add(print(it.key()) + ':' + print(it.value()));
        return '{' + out + '}';
    }
    if (now.isArray() && before.isArray()) {
        QHash<QByteArray, QList<QByteArray>> parts; // the old bytes of each value, in their order
        for (const QByteArray &part : cut(inside(was), ','))
            parts[print(parse(part))] << part;
        for (const QJsonValue &v : now.toArray()) {
            const QByteArray plain = print(v);
            const auto it = parts.find(plain);
            add(it == parts.end() || it->isEmpty() ? plain : it->takeFirst());
        }
        return '[' + out + ']';
    }
    return print(now);
}

} // namespace ky
