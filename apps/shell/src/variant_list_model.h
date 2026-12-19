// List model of QVariantMap rows keyed by "id". sync() diffs against the current rows so QML delegates
// (tiles, seamless windows) survive unrelated updates.
#pragma once
#include <QAbstractListModel>
#include <QPoint>
#include <QVariantList>
#include <QVariantMap>

class VariantListModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
public:
    enum Roles { ItemRole = Qt::UserRole + 1, IdRole, FramePositionRole };
    explicit VariantListModel(QObject* parent = nullptr) : QAbstractListModel(parent) {}
    int rowCount(const QModelIndex& parent = {}) const override {
        return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
    }
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override {
        return {{ItemRole, "item"}, {IdRole, "itemId"}, {FramePositionRole, "framePosition"}};
    }
    void previewPosition(int row, QPoint position);
    bool syncStack(const QHash<QString, int>& layers, const QString& active);
    int count() const { return static_cast<int>(m_rows.size()); }
    void updateRow(int row, const QVariantMap& value);
    void sync(const QVariantList& rows);
    const QVector<QVariantMap>& rows() const { return m_rows; }
    Q_INVOKABLE QVariantMap get(int row) const { return row >= 0 && row < m_rows.size() ? m_rows[row] : QVariantMap{}; }
    Q_INVOKABLE QVariantMap byId(const QString& id) const;
    Q_INVOKABLE int indexOfId(const QString& id) const;
    Q_INVOKABLE QVariantList toList() const;
signals:
    void countChanged();

private:
    QVector<QVariantMap> m_rows;
    QHash<QString, QPoint> m_preview;
};
