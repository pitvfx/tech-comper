#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QWidget>

#include <array>
#include <functional>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <vector>

#include "tc/app/gpu_display.h"
#include "tc/color/color.h"
#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/image/image_buffer.h"
#include "tc/graph/node.h"
#include "tc/image/tile_view.h"
#include "tc/render/render_thread.h"

namespace tc::render {
class Evaluator;
}

namespace tc::nodes {
class Script;
}

namespace tc::graph {
class Knob;
}

namespace tc::app {

class ViewerCanvas;

class PathEditor;
class CircleEditor;

// Shows one node's image at a frame. Renders in the background (its own render::RenderThread,
// through the evaluator's cache) when told to refresh, and when zooming or panning brings in pixels
// it hasn't rendered; the UI never waits for pixels. A newer request cancels the render running, and
// the last image stays on screen (with "rendering..." after a moment) until the new one arrives.
// Nodes must not change while a render reads them: the graph's edit guard calls stopRendering()
// (see MainWindow). Image coordinates are tech-comper's: origin bottom-left, y up, so the image's
// top row (highest y) is drawn at the top.
//
// Coarse first: when the last full render took longer than kCoarseAfterMs and the node renders
// sampled (Script gathers), a request renders at 4x the step first (exact samples, 1/16 of the
// pixels) and shows it, then the full step. Not while playing.
//
// Prefetch: while it has nothing interactive to do, it renders the frames of the prefetch range
// that the display cache doesn't have, as the view is now, into the display cache: from the
// playhead in the play direction (paused: the direction of the last frame change), wrapping
// around, one frame at a time, until every frame is in or the cache is full (it never pushes frames
// out). It starts at once while playing and after an image a frame change asked for (scrubbing:
// the frames ahead stay valid), else kPrefetchIdleMs after the last edit or view change (their
// images would be dropped by the next drag step). Any interactive render cancels it (~0.3 ms
// measured); a request for the frame being prefetched waits for that render instead.
//
// Region prefetch (2026-12-07): once the frames are in (or without a range), paused and idle, it
// renders the rest of the image (the RoD, or the region of interest) at the frame and step shown
// into the tile cache, so a pan or a zoom back to this step views cached tiles. Once per view
// (node key, frame, step, channels); interactive renders cancel it like any prefetch.
//
// It renders what's visible (zoomed out, plus a margin of a quarter of the view on each side, so
// small pans only redraw). Zoomed out it renders every step-th pixel only (step = the largest power of two,
// up to 64, with step image pixels per screen pixel or fewer): exact pixel values of the image,
// shown as blocks (Evaluator::sampled). Zoomed in (step 1) it views cached tiles.
//
// Display: the chosen channel(s) (one channel as grey in all three), times 2^exposure in the
// working space, then the display transform of the chosen OCIO display and view
// (color::Config::current()), then ^(1/gamma), clamped to 8 bits. With the built-in sRGB config
// the transform is the sRGB curve, folded with gamma into one lookup table (exact, as before OCIO).
// An OCIO display transform is baked into a 129^3 LUT when chosen (color::Processor::baked: ~5x
// faster, approximate: a few percent of values off by an 8-bit step, more near clips);
// setExactDisplay(true) uses OCIO's exact processor instead.
class ViewerWidget final : public QWidget {
    Q_OBJECT
public:
    // "RGB" shows rgba.red/green/blue; "R", "G", "B", "A" one of them as grey; any other name
    // that channel as grey.
    static constexpr const char* kRgb = "RGB";
    // The channels rendered to show `channel` ("RGB", R/G/B/A or a channel name) of a node with
    // `available` channels: the shown ones and rgba.alpha (the inspector lists them).
    static image::ChannelSet fetchChannels(const QString& channel, const image::ChannelSet& available);
    // The pixels shown have every channel `channel` needs (channels_ lists the node's).
    bool hasChannelsFor(const QString& channel) const;

    ViewerWidget(render::Evaluator& evaluator, QWidget* parent = nullptr);
    ~ViewerWidget() override;

    static constexpr double kCoarseAfterMs = 50.0;
    static constexpr int kPrefetchIdleMs = 300;
    // Light comps (the last full render under kPrefetchBatchMs) prefetch kPrefetchBatch frames
    // per job, rendered in parallel: one memory-bound frame doesn't fill the threads (2026-11-29,
    // 1080p fitted, 3x3 blur and grade: 9.5 -> 7.2 ms per frame).
    static constexpr int kPrefetchBatch = 3;
    static constexpr double kPrefetchBatchMs = 25.0;
    // "rendering..." shows when a render has run this long.
    static constexpr int kIndicatorMs = 150;

    void setNode(graph::Node* node);
    graph::Node* node() const { return node_; }
    void setFrame(double frame);
    void setChannel(const QString& channel);
    void setExposure(double stops);
    void setGamma(double gamma);
    // The OCIO display and view (of color::Config::current()); defaults: the config's. False, and
    // nothing changes, if the config doesn't have them.
    bool setDisplayView(const QString& display, const QString& view);
    const QString& display() const { return display_; }
    const QString& displayView() const { return displayView_; }
    // OCIO's exact processor instead of the baked LUT (off by default; for QC).
    void setExactDisplay(bool exact);
    bool exactDisplay() const { return exact_; }
    // The display transform in use is the baked LUT.
    bool displayBaked() const { return !displayOnGpu() && ocio_ && !exact_ && baked_.isBaked(); }
    // The display transform runs on the GPU (OCIO's shader; 2026-12-08): an OCIO view that isn't a
    // no-op, Exact off, OpenGL available (GpuDisplay), and the GPU timed faster than OCIO's exact
    // CPU processor when the view was chosen. Exact uses OCIO's CPU processor.
    bool displayOnGpu() const;
    // How the display transform runs now, for tooltips: "on the GPU (...)", "through the baked
    // ... LUT", "with OCIO's exact CPU processor".
    QString displayPath() const;
    // When a baked LUT is used: Auto (the default) times it against the exact processor when a
    // view is chosen and keeps the faster (a Debug build's LUT code is slower than OCIO's
    // optimised library); Always (tests) uses it whenever OCIO's transform isn't a no-op.
    enum class LutChoice { Auto, Always };
    static void setLutChoice(LutChoice choice) { lutChoice_ = choice; }

    // Repaints the viewer (its OpenGL canvas too: use this, not update()).
    void redraw();
    // Paints the image(s) and overlays (the canvas's paintGL, else paintEvent).
    void paintScene(QPainter& p);
    // Viewers shown after this get an OpenGL canvas (default on; tests and A/B benchmarks turn
    // it off). Needs OpenGL 4.0 (GpuDisplay::instance()); without it the viewer paints itself.
    static void setGlCanvas(bool on);
    bool hasGlCanvas() const { return canvas_ != nullptr; }
    // Repaints at once (the canvas or the widget): benchmarks.
    void repaintNow();
    int canvasPaints() const { return canvasPaints_; }  // canvas renders (tests, benchmarks)
    double canvasMs() const { return canvasMs_; }        // the last canvas render's time on the UI thread
    int textureDraws() const { return textureDraws_; }   // images drawn from the jobs' textures (tests)
    // A GPU display's texture shown before its image is read back (on by default; off for A/B).
    static void setTextureFirst(bool on) { textureFirst_ = on; }
    int imagesShown() const { return imagesShown_; }      // final renders put on screen (benchmarks)
    QImage canvasGrab();  // the canvas's scene painted by OpenGL (tests); null without a canvas

    // Renders (the node, frame, channel or display changed): starts a background render, or shows
    // the display cache's image at once.
    void refresh();
    // Cancels the background render and waits until it has stopped (a strip of rows at most):
    // afterwards nothing reads the nodes. The graph's edit guard. A render it cut short starts
    // again in the next event-loop turn.
    void stopRendering();
    // A render is running or queued (results not shown yet).
    bool isRendering() const { return rendering_ || renderPending_; }
    // Processes events until the current render is shown (tests, benchmarks); false on timeout.
    bool waitForRender(int timeoutMs = 120000);
    // Coarse previews shown since construction (tests).
    int coarseShown() const { return coarseShown_; }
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
    // While playing, hovering doesn't render cached frames again, and prefetch starts at once.
    void setPlaying(bool playing);
    // The prefetch order: 1 forward, -1 backwards (0: paused, the last frame change's direction).
    void setPlayDirection(int direction) { playDirection_ = direction; }
    // Frames to prefetch (first > last: none; the default).
    void setPrefetchRange(int first, int last);
    // On by default (it does nothing without a range).
    void setPrefetchEnabled(bool on);
    bool prefetchEnabled() const { return prefetchEnabled_; }
    // A prefetch render is running or about to start.
    bool isPrefetching() const { return prefetchInFlight_ || prefetchTimer_.isActive(); }
    // A prefetch render runs (or its result is on its way); not just scheduled.
    bool prefetchRunning() const { return prefetchInFlight_; }
    // Frames prefetched into the display cache since construction (tests, benchmarks).
    int prefetchedFrames() const { return prefetched_; }
    // Region prefetch (on by default; off for A/B benchmarks), and how many it finished.
    void setRegionPrefetch(bool on);
    bool regionPrefetch() const { return regionPrefetch_; }
    int regionsPrefetched() const { return regionsPrefetched_; }
    // The steps of the regions prefetched, in order (tests).
    const std::vector<int>& regionSteps() const { return regionSteps_; }
    void clearCache();
    const QString& message() const { return message_; }
    double renderMs() const { return renderMs_; }
    QStringList channels() const { return channels_; }  // of the node shown

    // Compare (A = node(), B = compareNode()): B renders like A (its own background renders and
    // display cache, the same look, frame and region of interest) in a hidden viewer that maps
    // image points as A does, and A draws it: Wipe (A left of a vertical line dragged with the
    // mouse, B right; W toggles), Difference (|A - B| of the displayed images: black where they
    // match), SideBySide (B to the right of A, fitted together), WipeHorizontal (A above a
    // horizontal line, B below) or DifferenceLinear (|A - B| of the scene-linear values, at each
    // pixel, displayed with the look: the job renders B's values with A's, so it costs B's render
    // too; B's frame is A's plus the offset). The inspector shows the values of the image under
    // the cursor (both in Difference and DifferenceLinear).
    enum class Compare { Off, Wipe, Difference, SideBySide, WipeHorizontal, DifferenceLinear };
    bool isWipe() const { return compare_ == Compare::Wipe || compare_ == Compare::WipeHorizontal; }
    bool linearDifference() const { return compare_ == Compare::DifferenceLinear; }
    // Whether B renders its own image (not while A's difference (linear) renders it).
    bool quiet() const { return quiet_; }
    void setCompareNode(graph::Node* node);  // null: no B (compare off)
    graph::Node* compareNode() const;
    void setCompare(Compare mode);
    Compare compare() const { return compare_; }
    // B shows A's frame plus this offset (-1: the previous frame; 0: the same frame). Reset when B goes.
    void setCompareFrameOffset(int offset);
    int compareFrameOffset() const { return compareOffset_; }
    // B's frame is the offset from A's frame, or (absolute) the offset itself as a frame number.
    void setCompareAbsolute(bool absolute);
    bool compareAbsolute() const { return compareAbsolute_; }
    // The frame B shows while A shows `frame`.
    double compareFrame(double frame) const { return compareAbsolute_ ? double(compareOffset_) : frame + compareOffset_; }
    void setWipe(double fraction);  // the wipe line, 0..1 of the width (of the height when horizontal)
    double wipe() const { return wipe_; }
    ViewerWidget* compareViewer() const { return b_.get(); }  // B's (hidden) viewer
    // The region of interest, in image pixels: only it renders (Ctrl+drag draws one, Alt+R clears).
    // Empty: none.
    void setRoi(const core::Box2i& roi);
    const core::Box2i& roi() const { return roi_; }
    // The zoom as a ratio of screen to image pixels: "1:1", "1:4", "2:1", "1:2.5".
    QString zoomText() const;
    double zoom() const { return zoom_; }
    // Zooms around the view's centre by `factor`, snapped to a power of two (Ctrl+= / Ctrl+-).
    void zoomBy(double factor);

    // Path params (path_editor.h): the path edited in the viewer (null: none) and the nodes whose
    // paths are drawn faintly (the open panels'). Escape ends editing (pathEditEnded).
    void setPathEdit(nodes::Script* node, const std::string& knob);
    void setPathOverlays(std::vector<nodes::Script*> nodes);
    PathEditor* pathEditor() const { return paths_.get(); }
    // Circle params (circle_editor.h) of these nodes (the open panels') are drawn with handles.
    void setCircleOverlays(std::vector<nodes::Script*> nodes);
    CircleEditor* circleEditor() const { return circles_.get(); }
    // Overlays (Q, View > Show overlays): the circles' handles and the open panels' paths; hidden,
    // they don't draw or take clicks (a path being edited still shows). Not saved.
    void setOverlaysShown(bool on);
    bool overlaysShown() const { return overlaysShown_; }
    void endPathEdit();  // the editor's Escape: emits pathEditEnded
    void forgetNode(const graph::Node* node);  // a node going away: no path of it is edited or drawn
    // Eyedropper (2026-12-07): while on, a left click picks the viewed node's rgba at that pixel
    // and a drag the average over the box (scene-linear values, the frame shown, full resolution),
    // emitting colorPicked as it goes; Escape ends it (colorPickEnded).
    void setColorPick(bool on);
    bool colorPicking() const { return picking_; }
    // The average rgba of the viewed node over `box` (clipped to its RoD; missing channels 0), at
    // the frame shown. Nothing without a node or pixels there.
    std::optional<std::array<double, 4>> pickColor(const core::Box2i& box);
    double frame() const { return frame_; }
    // A knob's values at `frame`, or nothing while one waits for a measured value (overlays: never
    // measured here).
    std::optional<std::vector<double>> knownValues(const graph::Knob& knob, double frame) const;

    // Image coordinates (continuous, y up) <-> widget coordinates.
    QPointF toWidget(QPointF image) const;
    QPointF toImage(QPointF widget) const;
    // Every channel's value at pixel (x, y), from the last render ("x .. y .." alone outside the
    // image). Zoomed out, the values of the sample shown there, labelled with that pixel's position.
    QString inspect(int x, int y) const;

Q_SIGNALS:
    void rendered();                    // after each refresh, once its final image shows (or failed)
    void hovered(const QString& info);  // pixel inspector line, under the cursor
    void prefetched(int frame);         // a frame's image went into the display cache in the background
    void viewMoved();                   // zoom or pan changed (the zoom readout)
    void overlaysToggled(bool shown);  // setOverlaysShown changed it
    void pathEditEnded();               // Escape while editing a path
    void colorPicked(double r, double g, double b, double a);  // the eyedropper's pick (scene-linear)
    void colorPickEnded();              // Escape while picking
    void displayChanged();              // the OCIO display or view changed (setDisplayView)

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    // A background render's result, posted to the UI thread.
    struct Result {
        std::uint64_t generation = 0;
        bool final = true;  // false: the coarse preview
        image::TileView view;         // in sample units at step > 1
        core::Box2i shown, sampleBox;
        int step = 1;
        QStringList channels;
        QImage image;
        GpuTextureRef texture;  // image as a texture (the canvas draws it), if uploaded
        bool imagePending = false;  // only the texture (the GPU display's): the image comes after
        QString channel;  // the display settings the image was made with
        double exposure = 0.0, gamma = 1.0;
        QString display, displayView;
        bool exact = false;
        core::Hash key = 0;
        int frame = 0;  // prefetch: the frame it is of
        QString error;
        double ms = 0.0;
    };
    struct Look {
        QString channel;
        double exposure = 0.0, gamma = 1.0;
        QString display, view;
        bool exact = false;
        color::Processor transform;  // the display transform; no-op with the built-in config (in the lut)
        bool ocio = false;           // the lut is gamma only, after `transform`
        std::array<std::uint8_t, 4097> lut{};
        bool gpu = false;            // `transform` on the GPU (GpuDisplay), the CPU if that fails
    };
    // One render of `want` at `step` and its display image (on the render thread).
    // With `other` (linear difference), B's values at otherFrame are subtracted before the display.
    // Textures: None (no canvas draws it: hidden or B viewers, tests), Upload (the display image
    // uploaded for the canvas), Convert (a GPU display converted into a texture, read back after).
    enum class Textures { None, Upload, Convert };
    Textures jobTextures() const;  // what a render job does with textures, from the viewer's state now (UI thread)
    static Result renderResult(render::Evaluator& evaluator, const graph::Node* node, const graph::RenderContext& ctx,
                               const core::Box2i& want, int step, const Look& look, const graph::Node* other = nullptr,
                               double otherFrame = 0.0, Textures textures = Textures::None);
    // |a - b| of the shown channels' scene-linear values, times the exposure, through the look.
    static QImage differenceImage(render::Evaluator& evaluator, const image::TileView& a, const image::TileView& b,
                                  const core::Box2i& sampleBox, const Look& look, GpuTextureRef* texture = nullptr);
    void accept(Result& r);
    // A texture-first result's image, read back by its job (null: it failed, converted here).
    void imageArrived(std::uint64_t generation, const GpuTextureRef& texture, QImage image);
    void acceptPrefetch(Result& r);
    void schedulePrefetch(int delayMs);
    void startPrefetch();
    void clearShown();
    QString scriptMessage() const;  // "The script has errors ..." for a broken Script, else empty
    // The GPU path (2026-12-08): row(r, R, G, B) writes image row r's scene-linear rgb (exposure
    // applied), gathered in parallel bands into planes reused per thread, then converted at once
    // on the GPU. False: the caller converts on the CPU.
    static bool gpuImage(render::Evaluator& evaluator, int w, int h, const Look& look,
                         const std::function<void(int r, float* R, float* G, float* B)>& row, QImage& image,
                         GpuTextureRef* texture = nullptr);
    // view -> a display image with the given settings, in parallel bands.
    static QImage displayImage(render::Evaluator& evaluator, const image::TileView& view,
                               const core::Box2i& sampleBox, int step, const Look& look, GpuTextureRef* texture = nullptr);
    Look look() const;
    bool sameLook(const Result& r) const;
    void rebuildDisplay();  // view_ -> image_, with the display settings
    void redisplay();       // after a display setting changed
    void buildLut();
    // Renders what's visible now (at the step the zoom asks for); from the display cache when it
    // has the image, unless `force` (the inspector needs the values).
    void renderVisible(bool force = false);
    // `memo`: take node keys from markKeys_ (the timeline's marks only: real lookups hash afresh).
    core::Hash cacheKey(double frame, int step, const core::Box2i& region, bool memo = false) const;
    core::Hash nodeKey(const graph::Node& node, double frame, bool memo) const;
    // Node keys per (node, frame) for cachedFrames, cleared by every edit (stopRendering): the marks
    // asked for the key of every frame of the range after each frame shown, and a feedback node's
    // key at frame f hashes its chain back to the start, so the range cost O(range^2) hashes.
    struct MarkKey {
        const graph::Node* node;
        double frame;
        bool operator==(const MarkKey& o) const { return node == o.node && frame == o.frame; }
    };
    struct MarkKeyHash {
        std::size_t operator()(const MarkKey& k) const { return std::hash<const void*>()(k.node) ^ std::hash<double>()(k.frame) * 31; }
    };
    mutable std::unordered_map<MarkKey, core::Hash, MarkKeyHash> markKeys_;
    void storeInCache();
    struct CacheEntry;
    void store(core::Hash key, CacheEntry entry);
    // After a zoom, pan or resize: renders later in this event-loop turn if new pixels show.
    void viewChanged();
    int wantedStep() const;
    core::Box2i visibleBox() const;  // image pixels on screen, in the RoD
    // The sample (sample units) whose block holds image pixel (x, y).
    QPoint sampleAt(int x, int y) const;
    // Copies of the channel values of sample (i, j) (sample units): from view_.
    float value(int c, int i, int j) const;
    void updateBox();  // box_ and the messages, from the node at the frame
    // B follows A (this): look, region of interest, the view mapping, and (refresh) the frame.
    void syncCompare(bool refresh);
    // This viewer maps image point p where `a` maps p + (offsetX, 0).
    void followView(const ViewerWidget& a, double offsetX);
    void copyLook(const ViewerWidget& a);
    double sideOffset() const;  // SideBySide: B's image points are drawn this far right (image pixels)
    void drawLayer(QPainter& p, const ViewerWidget& w) const;
    QWidget* canvas_ = nullptr;  // the OpenGL canvas's container (see paintScene), else null
    ViewerCanvas* canvasWindow_ = nullptr;  // the canvas window, owned by canvas_
    friend class ViewerCanvas;
    int canvasPaints_ = 0;
    double canvasMs_ = 0.0;
    int textureDraws_ = 0;
    ViewerCanvas* drawingCanvas_ = nullptr;  // set while the canvas paints (drawLayer's textures)
    static inline bool glCanvas_ = true;
    static inline bool textureFirst_ = true;
    int imagesShown_ = 0;
    // image as a texture for the canvas (render jobs: off the UI thread); null without OpenGL.
    static GpuTextureRef uploadTexture(const QImage& image);  // for the canvas: textures for its native draws
    core::Box2i boxFromWidget(QPointF a, QPointF b) const;     // image pixels under a widget rectangle

    std::unique_ptr<ViewerWidget> b_;
    std::unique_ptr<PathEditor> paths_;
    std::unique_ptr<CircleEditor> circles_;
    bool overlaysShown_ = true;
    Compare compare_ = Compare::Off;
    double wipe_ = 0.5;
    bool draggingWipe_ = false;
    double wipeFraction(QPointF at) const;  // where a point is across the wipe (0..1)
    core::Box2i roi_;
    bool roiDragging_ = false;
    QPointF roiStart_, roiEnd_;
    bool picking_ = false, pickDragging_ = false;
    QPointF pickStart_, pickEnd_;
    void pickAt(QPointF a, QPointF b);  // picks the pixels under the widget rectangle a..b (a point: one pixel)

    render::Evaluator& evaluator_;
    graph::Node* node_ = nullptr;
    double frame_ = 1.0;
    int compareOffset_ = 0;  // B's frame = frame_ + compareOffset_ (absolute: compareOffset_ itself)
    bool compareAbsolute_ = false;
    // B under the difference (linear) mode: A's job renders B's values, so B renders nothing itself.
    bool quiet_ = false;
    QString channel_ = kRgb;
    double exposure_ = 0.0, gamma_ = 1.0;
    std::array<std::uint8_t, 4097> lut_{};  // [0, 1] in 4096 steps -> 8-bit display
    QString display_, displayView_;
    color::Processor transform_;  // working space -> display_ / displayView_
    color::Processor baked_;      // transform_ as a 3D LUT (OCIO configs)
    static inline LutChoice lutChoice_ = LutChoice::Auto;
    bool exact_ = false;
    bool gpu_ = false;            // GpuDisplay::instance() was there when this viewer was made
    bool gpuFaster_ = false;      // the display view is faster on the GPU (see setDisplayView)
    bool gpuBeatsCpu(const color::Processor& t);
    bool ocio_ = false;           // transform_ is OCIO's (else the built-in sRGB curve, in lut_)
    std::string configId_;

    image::TileView view_;        // the last render, in sample units at step > 1: pinned cached tiles
    core::Box2i box_;             // the RoD
    core::Box2i shown_;           // the rendered region (full resolution, in the RoD)
    core::Box2i sampleBox_;       // shown_ in sample units
    int step_ = 1;
    bool renderPending_ = false;
    bool rendering_ = false;        // a background render for generation_ hasn't delivered its final image
    std::uint64_t generation_ = 0;  // of the latest request; older results are dropped
    core::Box2i requested_;         // what the running render will show (full resolution) ...
    int requestedStep_ = 1;         // ... at this step
    double lastFullMs_ = 0.0;       // the last full render's time (coarse first above kCoarseAfterMs)
    int coarseShown_ = 0;
    bool prefetchEnabled_ = true;
    int prefetchFirst_ = 1, prefetchLast_ = 0;
    int playDirection_ = 0;
    int scrubDirection_ = 1;          // paused: the direction of the last frame change
    bool frameRequest_ = false;       // set during setFrame's refresh
    bool frameImage_ = false;         // the last request came from a frame change only
    QElapsedTimer editClock_;         // since the last edit (stopRendering) or view change
    int prefetchDelay() const;
    bool prefetchInFlight_ = false;  // a prefetch job runs (or its results are on their way)
    bool adoptPrefetch_ = false;     // the request on screen waits for that job's image of it
    std::vector<core::Hash> prefetchKeys_;  // the job's frames still to arrive
    core::Hash adoptKey_ = 0;
    int prefetched_ = 0;
    std::unordered_set<core::Hash> prefetchFailed_;  // keys whose render failed: not retried
    QTimer prefetchTimer_;
    bool regionPrefetch_ = true;
    bool regionInFlight_ = false;   // the running prefetch job is a region's
    std::uint64_t prefetchJob_ = 0;  // region jobs, so a stale one's completion is ignored
    std::unordered_set<core::Hash> regionDone_;  // regions prefetched (cacheKey of each)
    int regionsPrefetched_ = 0;
    std::vector<int> regionSteps_;
    bool startRegionPrefetch();
    void startRegionJob(int step, const core::Box2i& region, core::Hash key);
    static constexpr int kMaxStep = 64;  // the coarsest step the viewer renders at
    QElapsedTimer renderClock_;
    bool rendered_ = false;  // shown_ / step_ are valid for the node and frame
    bool fromCache_ = false;  // image_ came from the display cache: view_ is empty
    bool playing_ = false;
    core::Hash shownKey_ = 0;
    struct CacheEntry {
        QImage image;
        QStringList channels;
        core::Box2i shown, sampleBox;
        int step = 1;
        std::list<core::Hash>::iterator lru;
        GpuTextureRef texture;
    };
    std::unordered_map<core::Hash, CacheEntry> cache_;
    std::list<core::Hash> lru_;  // most recent first
    std::size_t cacheBytes_ = 0;
    QStringList channels_;
    QImage image_;
    GpuTextureRef texture_;  // image_ on the GPU (null: the canvas uploads image_ itself)
    QString message_;
    double renderMs_ = 0.0;

    double zoom_ = 1.0;
    QPointF pan_;  // widget position of image point (box_.x1, box_.y2), the top-left corner
    bool fitPending_ = true;
    bool userView_ = false;  // zoomed or panned by hand: resizes no longer re-fit
    bool panning_ = false;
    QPoint lastMouse_;

    render::RenderThread renderer_;  // last: stopped (in the destructor) before the rest goes
};

}  // namespace tc::app
