// Process-wide map surfaceId -> IFrameSource. Backends register sources (test pattern now, shared-memory
// ring readers later); RemoteSurfaceItem instances look them up by id and are woken through frameReady().
#pragma once
#include <QHash>
#include <QObject>
#include <QString>
#include <memory>

#include "remotewm/render/frame_source.h"

namespace remotewm::render {

class FrameSourceRegistry : public QObject {
    Q_OBJECT
public:
    static FrameSourceRegistry* instance();
    void add(const QString& surfaceId, std::shared_ptr<IFrameSource> source);
    void remove(const QString& surfaceId);
    std::shared_ptr<IFrameSource> find(const QString& surfaceId) const;

signals:
    void sourceChanged(const QString& surfaceId);  // added / replaced / removed
    void frameReady(const QString& surfaceId);     // always delivered on the registry (GUI) thread

private:
    explicit FrameSourceRegistry(QObject* parent = nullptr) : QObject(parent) {}
    QHash<QString, std::shared_ptr<IFrameSource>> m_sources;
};

}  // namespace remotewm::render
