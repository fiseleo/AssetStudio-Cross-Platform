#include "PreviewWidget.hpp"
#include <cmath>
#include <QGraphicsPixmapItem>
#include <QWheelEvent>
#include <algorithm>

namespace assetstudio::gui {
PreviewWidget::PreviewWidget(QWidget *parent) : QGraphicsView(parent) {
    setScene(new QGraphicsScene(this));
    setDragMode(ScrollHandDrag);
    setTransformationAnchor(AnchorUnderMouse);
    setRenderHint(QPainter::SmoothPixmapTransform);
}
void PreviewWidget::display(const texture::DecodedImage &image, const QString &message, uint64_t mesh) {
    scene()->clear();
    if (mesh && renderer_)
        renderer_(mesh, *scene());
    else if (!image.rgba.empty()) {
        QImage pixels(image.rgba.data(), int(image.width), int(image.height), qsizetype(image.width) * 4,
                      QImage::Format_RGBA8888);
        scene()->addPixmap(QPixmap::fromImage(pixels.copy()));
    } else if (!message.isEmpty())
        scene()->addText(message)->setDefaultTextColor(palette().color(QPalette::Text));
    scene()->setSceneRect(scene()->itemsBoundingRect());
    fit();
}
void PreviewWidget::fit() {
    zoom_ = 1;
    resetTransform();
    if (sceneRect().width() > viewport()->width() || sceneRect().height() > viewport()->height())
        fitInView(sceneRect(), Qt::KeepAspectRatio);
}
void PreviewWidget::wheelEvent(QWheelEvent *event) {
    auto next = std::clamp(zoom_ * std::pow(1.2, event->angleDelta().y() / 120.), .05, 128.);
    scale(next / zoom_, next / zoom_);
    zoom_ = next;
    event->accept();
}
void PreviewWidget::mouseDoubleClickEvent(QMouseEvent *) { fit(); }
void PreviewWidget::resizeEvent(QResizeEvent *event) {
    QGraphicsView::resizeEvent(event);
    if (zoom_ == 1)
        fit();
}
}
