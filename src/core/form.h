#pragma once

#include <QJsonObject>
#include <QJsonValue>

namespace ky {

// Whether `value` has exactly the form of `form`: the same types, every member, and none that is not named
// there, at every depth. A list in `form` holds the forms an element may have. A name that ends in "?" may be
// missing; one that ends in "|" has a list of the forms its value may have.
//
// This version may replace any object in the vault. One it does not know whole was written by a newer version,
// and a change could lose what that kept in it, so such a vault is not changed at all.
bool fits(const QJsonValue &value, const QJsonValue &form);

QJsonObject vaultForm();       // what is sealed in vault.json
QJsonObject vaultHeaderForm(); // the file around it
QJsonObject stateForm();       // state.json. The count has to be written in any case: what is not named there is kept

} // namespace ky
