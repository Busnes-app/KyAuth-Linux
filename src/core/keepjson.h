#pragma once

#include <QByteArray>
#include <QJsonValue>

namespace ky {

// JSON text for `now` in which every part that says the same as in `was` keeps its bytes. Qt's own text
// would reorder what a newer version wrote, and round its large numbers.
QByteArray keepJson(const QJsonValue &now, const QByteArray &was);

} // namespace ky
