#pragma once
#include "renderer/IRenderer.hpp"
#include "texture/TextureTypes.hpp"
#include <QElapsedTimer>
#include <QGraphicsView>
#include <QImage>
#include <functional>
#include <memory>
#include <optional>

class QComboBox;
class QPushButton;
class QSlider;
class QTimer;

namespace assetstudio::gui {
class PreviewWidget final : public QGraphicsView {
  public:
    explicit PreviewWidget(QWidget *parent = nullptr);
    void setRenderer(std::function<void(uint64_t, QGraphicsScene &)> renderer) {
        renderer_ = std::move(renderer);
    }
    void display(const texture::DecodedImage &, const QString &message, uint64_t mesh = 0);
    void setBackend(std::unique_ptr<renderer::IRenderer> backend);
    void setVulkanEnabled(bool enabled);
    bool isVulkanActive() const noexcept;
    std::string_view backendName() const noexcept;
    void setRenderMode(renderer::RenderMode mode);
    renderer::RenderMode renderMode() const noexcept { return mode_; }
    renderer::OrbitCamera &camera() noexcept { return camera_; }
    const renderer::OrbitCamera &camera() const noexcept { return camera_; }
    void resetCamera();
    void displayMesh(renderer::RenderMesh mesh, renderer::MaterialParams material = {},
                     const renderer::RenderTexture *texture = nullptr);
    void displayScene(std::vector<renderer::RenderItem> items);
    void displayTextureVulkan(const texture::DecodedImage &image);
    void displayMaterial(const renderer::MaterialParams &material, const renderer::RenderTexture *texture = nullptr);
    void displayAnimation(renderer::RenderMesh mesh, std::vector<renderer::Joint> rest_pose,
                          renderer::AnimationClip clip, renderer::MaterialParams material = {},
                          const renderer::RenderTexture *texture = nullptr);
    void setAnimationTime(float seconds);
    float animationTime() const noexcept { return time_; }
    QImage currentFrame() const { return frame_; }

  private:
    struct Item {
        renderer::RenderMesh mesh;
        renderer::MaterialParams material;
        glm::mat4 model{1};
        std::optional<renderer::RenderTexture> texture;
        std::unique_ptr<renderer::BonePalette> bones;
    };
    void clearPreview();
    void startMesh(renderer::RenderMesh, renderer::MaterialParams, const renderer::RenderTexture *);
    enum class View { Flat, Mesh, Scene };
    void startScene(View view);
    QSize renderSize() const;
    void render();
    void fit();
    void wheelEvent(QWheelEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseDoubleClickEvent(QMouseEvent *) override;
    void resizeEvent(QResizeEvent *) override;

    double zoom_ = 1;
    std::function<void(uint64_t, QGraphicsScene &)> renderer_;
    std::unique_ptr<renderer::IRenderer> backend_;
    bool enabled_ = true;
    View view_ = View::Flat;
    renderer::RenderMode mode_ = renderer::RenderMode::Lit;
    renderer::OrbitCamera camera_;
    std::vector<Item> items_;
    std::optional<renderer::RenderTexture> texture_;
    std::optional<renderer::AnimationPlayer> player_;
    float duration_ = 0, time_ = 0;
    QPointF lastMouse_;
    QImage frame_;
    QWidget *controls_;
    QComboBox *modes_;
    QPushButton *play_;
    QSlider *scrub_;
    QTimer *timer_;
    QElapsedTimer elapsed_;
};
}
