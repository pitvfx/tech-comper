#pragma once

#include <QImage>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "tc/core/box.h"
#include "tc/graph/node.h"
#include "tc/image/tile_view.h"

namespace tc::render {
class Evaluator;
}

namespace tc::app {

// Shows one node's image at a frame. Renders on the UI thread (through the evaluator's cache)
// when told to refresh; zoom and pan only redraw. Image coordinates are tech-comper's: origin
// bottom-left, y up, so the image's top row (highest y) is drawn at the top.
//
// Display: the chosen channel(s), times 2^exposure, then ^(1/gamma), then the sRGB curve (a
// lookup table), clamped to 8 bits. No colour management yet (OCIO later).
class ViewerWidget final : public QWidget {
    Q_OBJECT
public:
    // "RGB" shows rgba.red/green/blue; "R", "G", "B", "A" one of them as grey; any other name
    // that channel as grey.
    static constexpr const char* kRgb = "RGB";

    ViewerWidget(render::Evaluator& evaluator, QWidget* parent = nullptr);

    void setNode(graph::Node* node);
    graph::Node* node() const { return node_; }
    void setFrame(double frame);
    void setChannel(const QString& channel);
    void setExposure(double stops);
    void setGamma(double gamma);

    // Renders now (the node, frame, channel or display changed).
    void refresh();
    // Fits the image in the widget.
    void fit();

    // What the last refresh produced.
    const QImage& image() const { return image_; }
    core::Box2i imageBox() const { return box_; }  // the RoD drawn
    const QString& message() const { return message_; }
    double renderMs() const { return renderMs_; }
    QStringList channels() const { return channels_; }  // of the node shown

    // Image coordinates (continuous, y up) <-> widget coordinates.
    QPointF toWidget(QPointF image) const;
    QPointF toImage(QPointF widget) const;
    // Every channel's value at pixel (x, y), from the last render ("" outside the image).
    QString inspect(int x, int y) const;

Q_SIGNALS:
    void rendered();                    // after each refresh
    void hovered(const QString& info);  // pixel inspector line, under the cursor

protected:
    void paintEvent(QPaintEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    void rebuildDisplay();  // view_ -> image_, with the display settings
    void buildLut();

    render::Evaluator& evaluator_;
    graph::Node* node_ = nullptr;
    double frame_ = 1.0;
    QString channel_ = kRgb;
    double exposure_ = 0.0, gamma_ = 1.0;
    std::array<std::uint8_t, 4097> lut_{};  // [0, 1] in 4096 steps -> 8-bit display

    image::TileView view_;  // the last render: pinned cached tiles
    core::Box2i box_;
    QStringList channels_;
    QImage image_;
    QString message_;
    double renderMs_ = 0.0;

    double zoom_ = 1.0;
    QPointF pan_;  // widget position of image point (box_.x1, box_.y2), the top-left corner
    bool fitPending_ = true;
    bool userView_ = false;  // zoomed or panned by hand: resizes no longer re-fit
    bool panning_ = false;
    QPoint lastMouse_;
};

}  // namespace tc::app
