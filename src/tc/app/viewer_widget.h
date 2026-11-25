#pragma once

#include <QImage>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <array>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <optional>
#include <vector>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/image/image_buffer.h"
#include "tc/graph/node.h"
#include "tc/image/tile_view.h"

namespace tc::render {
class Evaluator;
}

namespace tc::app {

// Shows one node's image at a frame. Renders on the UI thread (through the evaluator's cache)
// when told to refresh, and when zooming or panning brings in pixels it hasn't rendered. Image
// coordinates are tech-comper's: origin bottom-left, y up, so the image's top row (highest y) is
// drawn at the top.
//
// It renders what's visible (zoomed out, plus a margin of a quarter of the view on each side, so
// small pans only redraw). Zoomed out it renders every step-th pixel only (step = the largest power of two,
// up to 64, with step image pixels per screen pixel or fewer): exact pixel values of the image,
// shown as blocks (Evaluator::sampled). Zoomed in (step 1) it views cached tiles.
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

    // What the last render produced. image() holds the rendered samples, top row first: its pixel
    // (i, h - 1 - j) is image pixel (i * step, j * step) relative to renderedBox().
    const QImage& image() const { return image_; }
    core::Box2i imageBox() const { return box_; }  // the node's RoD
    core::Box2i renderedBox() const { return shown_; }  // the pixels rendered (in the RoD), full resolution
    int step() const { return step_; }  // 1 = every pixel
    // The displayed colour of image pixel (x, y): its sample's (0 if not rendered).
    QRgb displayed(int x, int y) const;
    // Sets the zoom (screen pixels per image pixel) keeping image point `at` (y up) at the view's centre.
    void setView(double zoom, QPointF at);

    // Display cache: finished images by (the node's cache key at the frame, the visible region and
    // step, channel, exposure, gamma), up to kCacheBytes, least recently used first out. A frame
    // shown again (playback, scrubbing back) is a lookup, not a render. Its pixel values aren't
    // kept: hovering over a cached image renders it again (not while playing) for the inspector.
    static constexpr std::size_t kCacheBytes = std::size_t{512} << 20;
    // Frames of [first, last] the cache can show as the view is now (the timeline marks them).
    std::vector<int> cachedFrames(int first, int last) const;
    // The last refresh came from the display cache.
    bool fromCache() const { return fromCache_; }
    // While playing, hovering doesn't render cached frames again.
    void setPlaying(bool playing) { playing_ = playing; }
    void clearCache();
    const QString& message() const { return message_; }
    double renderMs() const { return renderMs_; }
    QStringList channels() const { return channels_; }  // of the node shown

    // Image coordinates (continuous, y up) <-> widget coordinates.
    QPointF toWidget(QPointF image) const;
    QPointF toImage(QPointF widget) const;
    // Every channel's value at pixel (x, y), from the last render ("x .. y .." alone outside the
    // image). Zoomed out, the values of the sample shown there, labelled with that pixel's position.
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
    void rebuildDisplay();  // view_ / samples_ -> image_, with the display settings
    void redisplay();       // after a display setting changed
    void buildLut();
    // Renders what's visible now (at the step the zoom asks for); from the display cache when it
    // has the image, unless `force` (the inspector needs the values).
    void renderVisible(bool force = false);
    core::Hash cacheKey(double frame, int step, const core::Box2i& region) const;
    void storeInCache();
    // After a zoom, pan or resize: renders later in this event-loop turn if new pixels show.
    void viewChanged();
    int wantedStep() const;
    core::Box2i visibleBox() const;  // image pixels on screen, in the RoD
    // The sample (sample units) whose block holds image pixel (x, y).
    QPoint sampleAt(int x, int y) const;
    // Copies of the channel values of sample (i, j) (sample units): from view_ or samples_.
    float value(int c, int i, int j) const;

    render::Evaluator& evaluator_;
    graph::Node* node_ = nullptr;
    double frame_ = 1.0;
    QString channel_ = kRgb;
    double exposure_ = 0.0, gamma_ = 1.0;
    std::array<std::uint8_t, 4097> lut_{};  // [0, 1] in 4096 steps -> 8-bit display

    image::TileView view_;       // the last render at step 1: pinned cached tiles
    image::ImageBuffer samples_;  // the last render at step > 1, in sample units
    core::Box2i box_;             // the RoD
    core::Box2i shown_;           // the rendered region (full resolution, in the RoD)
    core::Box2i sampleBox_;       // shown_ in sample units
    int step_ = 1;
    bool renderPending_ = false;
    bool rendered_ = false;  // shown_ / step_ are valid for the node and frame
    bool fromCache_ = false;  // image_ came from the display cache: view_ / samples_ are empty
    bool playing_ = false;
    core::Hash shownKey_ = 0;
    struct CacheEntry {
        QImage image;
        QStringList channels;
        core::Box2i shown, sampleBox;
        int step = 1;
        std::list<core::Hash>::iterator lru;
    };
    std::unordered_map<core::Hash, CacheEntry> cache_;
    std::list<core::Hash> lru_;  // most recent first
    std::size_t cacheBytes_ = 0;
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
