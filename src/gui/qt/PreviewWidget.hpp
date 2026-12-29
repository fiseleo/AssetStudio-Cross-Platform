#pragma once
#include "texture/TextureTypes.hpp"
#include <QGraphicsView>
#include <functional>

namespace assetstudio::gui {
class PreviewWidget final : public QGraphicsView {
    double zoom_ = 1;
    std::function<void(uint64_t, QGraphicsScene &)> renderer_;
    void fit();
    void wheelEvent(QWheelEvent *) override;
    void mouseDoubleClickEvent(QMouseEvent *) override;
    void resizeEvent(QResizeEvent *) override;
  public:
    explicit PreviewWidget(QWidget *parent = nullptr);
    void setRenderer(std::function<void(uint64_t, QGraphicsScene &)> renderer) {
        renderer_ = std::move(renderer);
    }
    void display(const texture::DecodedImage &, const QString &message, uint64_t mesh = 0);
};
}
