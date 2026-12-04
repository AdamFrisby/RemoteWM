#include "rws/render/frame_source_registry.h"

#include <QCoreApplication>
#include <QPointer>

namespace rws::render {

FrameSourceRegistry* FrameSourceRegistry::instance() {
    static QPointer<FrameSourceRegistry> g;
    if (!g)
        g = new FrameSourceRegistry(QCoreApplication::instance());
    return g;
}

void FrameSourceRegistry::add(const QString& id, std::shared_ptr<IFrameSource> source) {
    if (auto old = m_sources.value(id))
        old->setWakeCallback({});
    if (source) {
        QPointer<FrameSourceRegistry> self(this);
        source->setWakeCallback([self, id] {
            if (!self)
                return;
            QMetaObject::invokeMethod(
                self,
                [self, id] {
                    if (self)
                        emit self->frameReady(id);
                },
                Qt::QueuedConnection);
        });
        m_sources.insert(id, std::move(source));
    } else {
        m_sources.remove(id);
    }
    emit sourceChanged(id);
}

void FrameSourceRegistry::remove(const QString& id) {
    add(id, nullptr);
}

std::shared_ptr<IFrameSource> FrameSourceRegistry::find(const QString& id) const {
    return m_sources.value(id);
}

}  // namespace rws::render
