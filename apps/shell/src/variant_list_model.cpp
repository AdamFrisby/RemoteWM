#include "variant_list_model.h"

#include <QSet>

static QString idOf(const QVariantMap& m) {
    return m.value(QStringLiteral("id")).toString();
}

QVariant VariantListModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    if (role == ItemRole)
        return m_rows[index.row()];
    if (role == IdRole)
        return idOf(m_rows[index.row()]);
    return {};
}

QVariantMap VariantListModel::byId(const QString& id) const {
    const int i = indexOfId(id);
    return i < 0 ? QVariantMap{} : m_rows[i];
}
int VariantListModel::indexOfId(const QString& id) const {
    for (int i = 0; i < m_rows.size(); ++i)
        if (idOf(m_rows[i]) == id)
            return i;
    return -1;
}
QVariantList VariantListModel::toList() const {
    QVariantList l;
    for (const auto& r : m_rows)
        l.push_back(r);
    return l;
}

void VariantListModel::updateRow(int row, const QVariantMap& value) {
    if (row < 0 || row >= count() || idOf(m_rows[row]) != idOf(value) || m_rows[row] == value)
        return;
    m_rows[row] = value;
    emit dataChanged(index(row), index(row), {ItemRole});
}

void VariantListModel::sync(const QVariantList& rows) {
    const int before = count();
    QSet<QString> wanted;
    for (const QVariant& v : rows)
        wanted.insert(idOf(v.toMap()));
    for (int i = static_cast<int>(m_rows.size()) - 1; i >= 0; --i) {
        if (!wanted.contains(idOf(m_rows[i]))) {
            beginRemoveRows({}, i, i);
            m_rows.removeAt(i);
            endRemoveRows();
        }
    }
    for (int i = 0; i < rows.size(); ++i) {
        const QVariantMap row = rows[i].toMap();
        const QString id = idOf(row);
        if (i < m_rows.size() && idOf(m_rows[i]) == id) {
            if (m_rows[i] != row) {
                m_rows[i] = row;
                emit dataChanged(index(i), index(i));
            }
            continue;
        }
        int from = -1;
        for (int j = i + 1; j < m_rows.size(); ++j)
            if (idOf(m_rows[j]) == id) {
                from = j;
                break;
            }
        if (from >= 0) {
            beginMoveRows({}, from, from, {}, i);
            m_rows.move(from, i);
            endMoveRows();
            if (m_rows[i] != row) {
                m_rows[i] = row;
                emit dataChanged(index(i), index(i));
            }
        } else {
            beginInsertRows({}, i, i);
            m_rows.insert(i, row);
            endInsertRows();
        }
    }
    if (before != count())
        emit countChanged();
}
