#include "PreviewWidget.hpp"
#include "ComboBoxSizing.hpp"
#ifdef ASSETSTUDIO_HAS_VULKAN_RENDERER
#include "renderer/vulkan/VulkanOffscreenRenderer.hpp"
#endif
#include <QComboBox>
#include <QGraphicsPixmapItem>
#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSlider>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <numbers>

namespace assetstudio::gui {
using namespace renderer;
namespace {
QImage pixels(const auto &image) {
    if (!image.width || !image.height || image.width > INT_MAX || image.height > INT_MAX ||
        image.rgba.size() / 4 / image.width < image.height)
        return {};
    return QImage(image.rgba.data(), int(image.width), int(image.height), qsizetype(image.width) * 4,
                  QImage::Format_RGBA8888).copy();
}

RenderMesh sphere() {
    RenderMesh mesh;
    constexpr uint32_t rings = 24, slices = 48;
    for (uint32_t y = 0; y <= rings; ++y) {
        float v = float(y) / rings, theta = v * std::numbers::pi_v<float>;
        for (uint32_t x = 0; x <= slices; ++x) {
            float u = float(x) / slices, phi = u * 2 * std::numbers::pi_v<float>;
            glm::vec3 n{std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)};
            mesh.vertices.push_back({n, n, {u, v}});
            if (x < slices && y < rings) {
                auto a = y * (slices + 1) + x, b = a + slices + 1;
                mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, b, a + 1, b + 1});
            }
        }
    }
    return mesh;
}

glm::vec4 position(const RenderVertex &vertex, const BonePalette *bones) {
    glm::vec4 p(vertex.pos, 1), sum(0);
    if (bones) {
        for (int i = 0; i < 4; ++i) {
            auto joint = vertex.bone_indices[i];
            float weight = vertex.bone_weights[i];
            if (weight > 0 && joint < bones->count && joint < BonePalette::max_bones)
                sum += weight * (bones->matrices[joint] * p);
        }
    }
    return sum.w > 0 ? sum / sum.w : p;
}

QImage wireframe(std::span<const RenderItem> items, const OrbitCamera &camera, QSize size) {
    QImage image(size, QImage::Format_RGB32);
    image.fill(QColor(32, 36, 44));
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QColor(159, 202, 238));
    auto vp = camera.proj_matrix() * camera.view_matrix();
    for (const auto &item : items) {
        const auto &mesh = item.mesh;
        auto mvp = vp * item.model;
        std::vector<std::optional<QPointF>> points(mesh.vertices.size());
        for (size_t i = 0; i < points.size(); ++i) {
            auto p = mvp * position(mesh.vertices[i], item.bones);
            if (p.w > 0 && p.z >= 0 && p.z <= p.w && std::isfinite(p.x) && std::isfinite(p.y))
                points[i] = QPointF((1 + double(p.x) / p.w) * size.width() / 2,
                                    (1 + double(p.y) / p.w) * size.height() / 2);
        }
        auto count = mesh.indices.empty() ? points.size() : mesh.indices.size();
        auto index = [&](size_t i) { return mesh.indices.empty() ? i : mesh.indices[i]; };
        for (size_t i = 0; i + 2 < count; i += 3) {
            auto a = index(i), b = index(i + 1), c = index(i + 2);
            if (a < points.size() && b < points.size() && c < points.size() && points[a] && points[b] && points[c]) {
                QPointF triangle[]{*points[a], *points[b], *points[c]};
                painter.drawPolygon(triangle, 3);
            }
        }
    }
    painter.end();
    return image;
}
}

PreviewWidget::PreviewWidget(QWidget *parent) : QGraphicsView(parent) {
    setScene(new QGraphicsScene(this));
    setDragMode(ScrollHandDrag);
    setTransformationAnchor(AnchorUnderMouse);
    setRenderHint(QPainter::SmoothPixmapTransform);

    controls_ = new QWidget(this);
    controls_->setAutoFillBackground(true);
    controls_->hide();
    auto layout = new QHBoxLayout(controls_);
    layout->setContentsMargins(4, 2, 4, 2);
    modes_ = new QComboBox;
    modes_->addItem(tr("Lit"), int(RenderMode::Lit));
    modes_->addItem(tr("Wireframe"), int(RenderMode::Wireframe));
    modes_->addItem(tr("Normals"), int(RenderMode::Normals));
    modes_->addItem(tr("UV"), int(RenderMode::UV));
    fitComboBoxWidth(modes_, 120, 240);
    auto reset = new QPushButton(tr("Reset Camera"));
    play_ = new QPushButton(tr("Play"));
    play_->setCheckable(true);
    scrub_ = new QSlider(Qt::Horizontal);
    scrub_->setRange(0, 1000);
    layout->addWidget(modes_);
    layout->addWidget(reset);
    layout->addWidget(play_);
    layout->addWidget(scrub_);
    connect(modes_, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (index >= 0)
            setRenderMode(RenderMode(modes_->itemData(index).toInt()));
    });
    connect(reset, &QPushButton::clicked, this, &PreviewWidget::resetCamera);
    timer_ = new QTimer(this);
    connect(play_, &QPushButton::toggled, this, [this](bool playing) {
        play_->setText(playing ? tr("Pause") : tr("Play"));
        if (playing && duration_ > 0) {
            elapsed_.start();
            timer_->start(16);
        } else
            timer_->stop();
    });
    connect(timer_, &QTimer::timeout, this, [this] {
        setAnimationTime(std::fmod(time_ + float(elapsed_.restart()) / 1000, duration_));
    });
    connect(scrub_, &QSlider::valueChanged, this, [this](int value) {
        setAnimationTime(float(value) / 1000 * duration_);
    });
}

void PreviewWidget::clearPreview() {
    play_->setChecked(false);
    player_.reset();
    time_ = duration_ = 0;
    scrub_->setValue(0);
    controls_->hide();
    items_.clear();
    texture_.reset();
    frame_ = {};
    view_ = View::Flat;
    scene()->clear();
    setDragMode(ScrollHandDrag);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
}

void PreviewWidget::display(const texture::DecodedImage &image, const QString &message, uint64_t mesh) {
    clearPreview();
    if (mesh && renderer_)
        renderer_(mesh, *scene());
    else if (!(frame_ = pixels(image)).isNull())
        scene()->addPixmap(QPixmap::fromImage(frame_));
    else if (!message.isEmpty())
        scene()->addText(message)->setDefaultTextColor(palette().color(QPalette::Text));
    scene()->setSceneRect(scene()->itemsBoundingRect());
    fit();
}

void PreviewWidget::setBackend(std::unique_ptr<IRenderer> backend) {
    backend_ = std::move(backend);
    enabled_ = bool(backend_);
    render();
}

void PreviewWidget::setVulkanEnabled(bool enabled) {
    enabled_ = enabled;
    render();
}

bool PreviewWidget::isVulkanActive() const noexcept {
    return enabled_ && backend_ && backend_->is_available();
}

std::string_view PreviewWidget::backendName() const noexcept {
    return isVulkanActive() ? backend_->backend_name() : "Software";
}

void PreviewWidget::setRenderMode(RenderMode mode) {
    mode_ = mode;
    QSignalBlocker block(modes_);
    modes_->setCurrentIndex(modes_->findData(int(mode)));
    if (view_ != View::Flat)
        render();
}

void PreviewWidget::displayTextureVulkan(const texture::DecodedImage &image) {
    clearPreview();
    texture_.emplace(image.width, image.height, image.rgba);
    render();
}

void PreviewWidget::displayMesh(RenderMesh mesh, MaterialParams material, const RenderTexture *texture) {
    clearPreview();
    startMesh(std::move(mesh), material, texture);
}

void PreviewWidget::startMesh(RenderMesh mesh, MaterialParams material, const RenderTexture *texture) {
    auto &item = items_.emplace_back();
    item.mesh = std::move(mesh);
    item.material = material;
    if (texture) {
        item.texture = *texture;
        item.material.has_texture = true;
    }
    if (player_)
        item.bones = std::make_unique<BonePalette>(player_->sample(0));
    startScene(View::Mesh);
}

void PreviewWidget::displayScene(std::vector<RenderItem> items) {
    clearPreview();
    items_.reserve(items.size());
    for (const auto &source : items) {
        auto &item = items_.emplace_back();
        item.mesh = source.mesh;
        item.material = source.material;
        item.model = source.model;
        if (source.texture)
            item.texture = *source.texture;
        if (source.bones)
            item.bones = std::make_unique<BonePalette>(*source.bones);
    }
    startScene(View::Scene);
}

void PreviewWidget::displayMaterial(const MaterialParams &material, const RenderTexture *texture) {
    displayMesh(sphere(), material, texture);
}

void PreviewWidget::displayAnimation(RenderMesh mesh, std::vector<Joint> rest, AnimationClip clip,
                                     MaterialParams material, const RenderTexture *texture) {
    clearPreview();
    duration_ = clip.duration;
    player_.emplace(std::move(rest), std::move(clip));
    startMesh(std::move(mesh), material, texture);
}

void PreviewWidget::setAnimationTime(float seconds) {
    if (!player_ || !std::isfinite(seconds))
        return;
    time_ = std::clamp(seconds, 0.f, duration_);
    *items_.front().bones = player_->sample(time_);
    QSignalBlocker block(scrub_);
    scrub_->setValue(duration_ > 0 ? qRound(time_ / duration_ * 1000) : 0);
    render();
}

void PreviewWidget::startScene(View view) {
    setDragMode(NoDrag);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    play_->setVisible(player_.has_value());
    play_->setEnabled(duration_ > 0);
    scrub_->setVisible(player_.has_value());
    controls_->adjustSize();
    controls_->move(4, 4);
    controls_->show();
    controls_->raise();
    view_ = view;
    resetCamera();
}

QSize PreviewWidget::renderSize() const {
    return viewport()->size().expandedTo({64, 64}).boundedTo({2048, 2048});
}

void PreviewWidget::resetCamera() {
    camera_ = {};
    if (view_ == View::Flat)
        return;
    glm::vec3 low(std::numeric_limits<float>::max()), high(-low);
    for (const auto &item : items_) {
        for (const auto &vertex : item.mesh.vertices) {
            glm::vec3 p(item.model * position(vertex, item.bones.get()));
            if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
                low = glm::min(low, p);
                high = glm::max(high, p);
            }
        }
    }
    auto size = renderSize();
    camera_.aspect = float(size.width()) / float(size.height());
    if (low.x <= high.x)
        camera_.fit_bounds(low, high);
    render();
}

void PreviewWidget::render() {
    if (view_ == View::Flat && !texture_)
        return;
    auto size = renderSize();
    camera_.aspect = float(size.width()) / float(size.height());
    RenderOptions options;
    options.width = texture_ ? texture_->width : uint32_t(size.width());
    options.height = texture_ ? texture_->height : uint32_t(size.height());
    options.background = {.125f, .14f, .17f, 1};
    options.mode = mode_;
    options.wireframe = mode_ == RenderMode::Wireframe;
    std::vector<RenderItem> views;
    views.reserve(items_.size());
    for (const auto &item : items_)
        views.push_back({item.mesh, item.material, item.model, item.texture ? &*item.texture : nullptr,
                         item.bones.get()});

    frame_ = {};
    try {
#ifdef ASSETSTUDIO_HAS_VULKAN_RENDERER
        if (enabled_ && !backend_)
            backend_ = std::make_unique<VulkanOffscreenRenderer>();
#endif
        if (isVulkanActive()) {
            if (texture_)
                frame_ = pixels(backend_->render_texture(*texture_, options));
            else if (view_ == View::Mesh)
                frame_ = pixels(backend_->render_mesh(views.front(), camera_, options));
            else
                frame_ = pixels(backend_->render_scene(views, camera_, options));
        }
    } catch (const std::exception &) {
        // A device can reject an individual mesh or texture even after initialization.
    }
    if (frame_.isNull())
        frame_ = texture_ ? pixels(*texture_) : wireframe(views, camera_, size);
    scene()->clear();
    scene()->addPixmap(QPixmap::fromImage(frame_));
    scene()->setSceneRect(frame_.rect());
    fit();
}

void PreviewWidget::fit() {
    zoom_ = 1;
    resetTransform();
    if (sceneRect().width() > viewport()->width() || sceneRect().height() > viewport()->height())
        fitInView(sceneRect(), Qt::KeepAspectRatio);
}

void PreviewWidget::wheelEvent(QWheelEvent *event) {
    if (view_ != View::Flat) {
        camera_.zoom(float(event->angleDelta().y()) / 120);
        render();
    } else {
        auto next = std::clamp(zoom_ * std::pow(1.2, event->angleDelta().y() / 120.), .05, 128.);
        scale(next / zoom_, next / zoom_);
        zoom_ = next;
    }
    event->accept();
}

void PreviewWidget::mousePressEvent(QMouseEvent *event) {
    if (view_ == View::Flat)
        return QGraphicsView::mousePressEvent(event);
    lastMouse_ = event->position();
    event->accept();
}

void PreviewWidget::mouseReleaseEvent(QMouseEvent *event) {
    if (view_ == View::Flat)
        return QGraphicsView::mouseReleaseEvent(event);
    event->accept();
}

void PreviewWidget::mouseMoveEvent(QMouseEvent *event) {
    if (view_ == View::Flat)
        return QGraphicsView::mouseMoveEvent(event);
    auto delta = event->position() - lastMouse_;
    lastMouse_ = event->position();
    float dx = float(delta.x()), dy = float(delta.y());
    if ((event->buttons() & (Qt::RightButton | Qt::MiddleButton)) ||
        ((event->buttons() & Qt::LeftButton) && (event->modifiers() & Qt::ShiftModifier))) {
        float units = 2 * camera_.distance * std::tan(camera_.fov_y / 2) / float(std::max(1, viewport()->height()));
        camera_.pan(-dx * units, dy * units);
    } else if (event->buttons() & Qt::LeftButton)
        camera_.orbit(dx * .01f, dy * .01f);
    else
        return;
    render();
    event->accept();
}

void PreviewWidget::mouseDoubleClickEvent(QMouseEvent *) {
    if (view_ != View::Flat)
        resetCamera();
    else
        fit();
}

void PreviewWidget::resizeEvent(QResizeEvent *event) {
    QGraphicsView::resizeEvent(event);
    if (view_ != View::Flat)
        render();
    else if (zoom_ == 1)
        fit();
}
}
