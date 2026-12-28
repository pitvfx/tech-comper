#include "tc/app/viewer_widget.h"

#include "tc/graph/knob.h"

#include "tc/app/gpu_display.h"

#include "tc/app/path_editor.h"
#include "tc/app/circle_editor.h"

#include <QCoreApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QVector4D>
#include <QOpenGLFramebufferObject>
#include <QOpenGLPaintDevice>
#include <QSurfaceFormat>
#include <QWindow>
#include <QPaintEngine>
#include <QPainter>
#include <QEventLoop>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>

#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"

namespace tc::app {

// The viewer's OpenGL canvas (2026-12-08): a native child window covering the viewer (in a
// window container), painted with a QPainter on OpenGL: the display image is a texture (uploaded
// once per image by Qt's GL paint engine) that the GPU scales, and the window swaps on its own
// (no vsync wait). Rendered directly, once per event-loop turn: QOpenGLWindow's updates waited
// for the window system's update timer (~5 ms), and a QOpenGLWidget made the whole main window
// compose through OpenGL (~5.5 ms per frame at 1080p). Transparent for input: mouse and keys
// reach the viewer underneath.
class ViewerCanvas final : public QWindow {
public:
    explicit ViewerCanvas(ViewerWidget& viewer) : viewer_(viewer) {
        setSurfaceType(QSurface::OpenGLSurface);
        setFlag(Qt::WindowTransparentForInput);
        QSurfaceFormat f = QSurfaceFormat::defaultFormat();
        f.setSwapInterval(0);
        // Qt's OpenGL paint engine fills wide or translucent strokes and complex paths through the
        // stencil: without one it covered their whole bounding box (a dark box under the circle
        // overlay's shadow, 2026-12-11).
        f.setStencilBufferSize(8);
        setFormat(f);
    }
    ~ViewerCanvas() override {
        if (context_ && context_->makeCurrent(this)) {
            program_.reset();
            if (vao_) context_->extraFunctions()->glDeleteVertexArrays(1, &vao_);
            context_->doneCurrent();
        }
    }
    // A render at the next event-loop turn (repeated calls before it: one render).
    void schedule() {
        if (pending_) return;
        pending_ = true;
        QMetaObject::invokeMethod(this, [this] {
            pending_ = false;
            render();
        }, Qt::QueuedConnection);
    }
    void render() {
        if (!isExposed()) return;
        if (!context_) {
            context_ = std::make_unique<QOpenGLContext>();
            context_->setFormat(requestedFormat());
            context_->setShareContext(QOpenGLContext::globalShareContext());  // the jobs' textures
            if (!context_->create()) {
                context_.reset();
                return;
            }
        }
        if (!context_->makeCurrent(this)) return;
        const auto t0 = std::chrono::steady_clock::now();
        const qreal dpr = devicePixelRatio();
        QOpenGLPaintDevice device(size() * dpr);
        device.setDevicePixelRatio(dpr);
        {
            QPainter p(&device);
            viewer_.drawingCanvas_ = this;
            viewer_.paintScene(p);
            viewer_.drawingCanvas_ = nullptr;
        }
        context_->swapBuffers(this);
        ++viewer_.canvasPaints_;
        viewer_.canvasMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }

    // Draws texture t over target (logical pixels: the image's top row at the top), clipped to
    // clip, nearest or linear: the display image's texture uploaded by the render job, so no
    // upload here. Inside QPainter::beginNativePainting. False: draw the QImage instead.
    bool drawTexture(const GpuTexture& t, const QRectF& target, const QRectF& clip, bool smooth) {
        QOpenGLExtraFunctions* gl = context_->extraFunctions();
        if (!program_ && !programFailed_) {
            program_ = std::make_unique<QOpenGLShaderProgram>();
            const bool ok = program_->addShaderFromSourceCode(QOpenGLShader::Vertex, R"(#version 330 core
uniform vec4 rect;  // left, top, right, bottom in normalised device coordinates
out vec2 uv;
void main() {
    vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));
    uv = c;
    gl_Position = vec4(mix(rect.x, rect.z, c.x), mix(rect.y, rect.w, c.y), 0.0, 1.0);
})") && program_->addShaderFromSourceCode(QOpenGLShader::Fragment, R"(#version 330 core
uniform sampler2D image;
in vec2 uv;
out vec4 colour;
void main() { colour = vec4(texture(image, uv).rgb, 1.0); })") && program_->link();
            if (!ok) {
                program_.reset();
                programFailed_ = true;
            } else {
                gl->glGenVertexArrays(1, &vao_);
            }
        }
        if (!program_) return false;
        const double w = width(), h = height();
        const qreal dpr = devicePixelRatio();
        const QRectF c = clip & QRectF(0, 0, w, h);
        if (c.isEmpty()) return true;
        const int W = int(std::lround(w * dpr)), H = int(std::lround(h * dpr));
        const int x0 = int(std::lround(c.left() * dpr)), x1 = int(std::lround(c.right() * dpr));
        const int y0 = int(std::lround(c.top() * dpr)), y1 = int(std::lround(c.bottom() * dpr));
        gl->glViewport(0, 0, W, H);
        gl->glDisable(GL_BLEND);
        gl->glDisable(GL_DEPTH_TEST);
        gl->glDisable(GL_STENCIL_TEST);
        gl->glEnable(GL_SCISSOR_TEST);
        gl->glScissor(x0, H - y1, std::max(0, x1 - x0), std::max(0, y1 - y0));
        program_->bind();
        program_->setUniformValue("rect", QVector4D(float(target.left() / w * 2 - 1), float(1 - target.top() / h * 2),
                                                    float(target.right() / w * 2 - 1), float(1 - target.bottom() / h * 2)));
        program_->setUniformValue("image", 0);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, t.id);
        const GLint filter = smooth ? GL_LINEAR : GL_NEAREST;
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        gl->glBindVertexArray(vao_);
        gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl->glBindVertexArray(0);
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        program_->release();
        gl->glDisable(GL_SCISSOR_TEST);
        return true;
    }

    // The scene painted by OpenGL into an offscreen framebuffer of the window's size (tests).
    QImage grabFrame() {
        if (!context_ || !context_->makeCurrent(this)) return {};
        QOpenGLFramebufferObjectFormat format;
        // As the window has it (a stencil or none), so the picture is what the screen shows.
        format.setAttachment(context_->format().stencilBufferSize() > 0 ? QOpenGLFramebufferObject::CombinedDepthStencil
                                                                         : QOpenGLFramebufferObject::NoAttachment);
        QOpenGLFramebufferObject fbo(size(), format);
        fbo.bind();
        {
            QOpenGLPaintDevice device(size());
            QPainter p(&device);
            viewer_.drawingCanvas_ = this;
            viewer_.paintScene(p);
            viewer_.drawingCanvas_ = nullptr;
        }
        fbo.release();
        return fbo.toImage();
    }

protected:
    void exposeEvent(QExposeEvent*) override { render(); }
    // Input should pass through to the viewer (WindowTransparentForInput); should a window system
    // deliver some here anyway, it goes on to the viewer (the canvas covers it: same coordinates).
    bool event(QEvent* e) override {
        switch (e->type()) {
            case QEvent::MouseButtonPress:
            case QEvent::MouseButtonRelease:
            case QEvent::MouseButtonDblClick:
            case QEvent::MouseMove:
            case QEvent::Wheel:
                QCoreApplication::sendEvent(&viewer_, e);
                return true;
            default:
                return QWindow::event(e);
        }
    }

private:
    ViewerWidget& viewer_;
    std::unique_ptr<QOpenGLContext> context_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    bool programFailed_ = false;
    GLuint vao_ = 0;
    bool pending_ = false;
};


namespace {

double srgb(double v) { return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055; }

}  // namespace

ViewerWidget::ViewerWidget(render::Evaluator& evaluator, QWidget* parent) : QWidget(parent), evaluator_(evaluator) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(200, 120);
    gpu_ = GpuDisplay::instance() != nullptr;  // here, on the GUI thread
    {
        const auto config = color::Config::current();
        const std::string d = config->defaultDisplay();
        setDisplayView(QString::fromStdString(d), QString::fromStdString(config->defaultView(d)));
    }
    buildLut();
    prefetchTimer_.setSingleShot(true);
    connect(&prefetchTimer_, &QTimer::timeout, this, &ViewerWidget::startPrefetch);
    paths_ = std::make_unique<PathEditor>(*this);
    circles_ = std::make_unique<CircleEditor>(*this);
}

ViewerWidget::~ViewerWidget() {
    if (b_) b_->renderer_.stop();
    renderer_.stop();
}

void ViewerWidget::setNode(graph::Node* node) {
    if (node == node_) return;
    markKeys_.clear();
    const bool first = node_ == nullptr;
    node_ = node;
    if (first) fitPending_ = true;
    refresh();
}

void ViewerWidget::setFrame(double frame) {
    if (frame != frame_) scrubDirection_ = frame < frame_ ? -1 : 1;
    frame_ = frame;
    frameRequest_ = true;
    refresh();
    frameRequest_ = false;
}

void ViewerWidget::setChannel(const QString& channel) {
    channel_ = channel;
    redisplay();
}

void ViewerWidget::setExposure(double stops) {
    exposure_ = stops;
    buildLut();
    redisplay();
}

void ViewerWidget::setGamma(double gamma) {
    gamma_ = std::max(0.01, gamma);
    buildLut();
    redisplay();
}

bool ViewerWidget::setDisplayView(const QString& display, const QString& view) {
    const auto config = color::Config::current();
    color::Processor t;
    try {
        t = config->displayProcessor(display.toStdString(), view.toStdString());
    } catch (const std::exception&) {
        return false;
    }
    const bool changed = display_ != display || displayView_ != view;
    display_ = display;
    displayView_ = view;
    transform_ = t;
    ocio_ = !config->isBuiltin();
    // Baked once per display/view (129^3: ~2M exact evaluations on the evaluator's threads),
    // and used only where it is faster than the exact processor: cheap transforms
    // (Un-tone-mapped: a matrix and a curve) are faster exact, and exact is exact.
    baked_ = color::Processor();
    // On the GPU when it is faster than OCIO's exact CPU processor (both exact): timed here on a
    // 1024x512 ramp, the shader compiled first. Heavy views (ACES) gain; a matrix and a curve
    // (Un-tone-mapped) can be faster on the CPU, which then also gets the LUT check below.
    gpuFaster_ = false;
    if (gpu_ && GpuDisplay::enabled() && ocio_ && !t.isNoOp() && t.gpuShader()) gpuFaster_ = gpuBeatsCpu(t);
    if (ocio_ && !t.isNoOp() && !gpuFaster_) {
        color::Processor lut = t.baked(color::Processor::kLutSize, color::Processor::kLutLo, color::Processor::kLutHi,
                                       [this](int n, const std::function<void(int)>& body) { evaluator_.parallelFor(n, body); });
        // 8K pixels of a grey-to-colour ramp through both, best of three (~2 ms for ACES).
        constexpr std::size_t n = 8192;
        std::vector<float> r(n), g(n), b(n);
        auto time = [&](const color::Processor& p) {
            double best = 1e30;
            for (int k = 0; k < 3; ++k) {
                for (std::size_t i = 0; i < n; ++i) r[i] = float(i) / n * 4.0f, g[i] = float(i % 251) / 251.0f, b[i] = float(i % 97) / 97.0f * 2.0f;
                const auto t0 = std::chrono::steady_clock::now();
                p.apply(r.data(), g.data(), b.data(), n);
                best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            }
            return best;
        };
        if (lutChoice_ == LutChoice::Always || time(lut) < time(t)) baked_ = std::move(lut);
    }
    configId_ = config->id();
    buildLut();
    if (changed) Q_EMIT displayChanged();  // once the transform (and GPU or LUT choice) is set
    redisplay();
    return true;
}

void ViewerWidget::setExactDisplay(bool exact) {
    if (exact == exact_) return;
    exact_ = exact;
    redisplay();
}

QString ViewerWidget::displayPath() const {
    if (!ocio_ || transform_.isNoOp()) return "exact (the built-in sRGB curve)";
    if (displayOnGpu()) return QString("on the GPU (OCIO's shader; %1)").arg(GpuDisplay::instance()->renderer());
    if (displayBaked()) return "through the baked 129^3 LUT (faster than OCIO's CPU processor here)";
    return "with OCIO's exact CPU processor";
}

bool ViewerWidget::displayOnGpu() const { return gpu_ && gpuFaster_ && GpuDisplay::enabled() && ocio_ && !exact_ && !transform_.isNoOp(); }

bool ViewerWidget::gpuBeatsCpu(const color::Processor& t) {
    GpuDisplay* gpu = GpuDisplay::instance();
    if (!gpu) return false;
    constexpr int w = 1024, h = 512;
    constexpr std::size_t n = std::size_t(w) * h;
    std::vector<float> R(n), G(n), B(n);
    for (std::size_t i = 0; i < n; ++i)
        R[i] = float(i % w) / w * 4.0f, G[i] = float(i % 251) / 251.0f, B[i] = float((i / w) % 97) / 97.0f * 2.0f;
    auto parallel = [this](int count, const std::function<void(int)>& body) { evaluator_.parallelFor(count, body); };
    QImage image;
    if (!gpu->convert(t, R.data(), G.data(), B.data(), w, h, lut_, image, parallel)) return false;  // compiles the shader
    auto best = [](const std::function<void()>& f) {
        double ms = 1e30;
        for (int k = 0; k < 2; ++k) {
            const auto t0 = std::chrono::steady_clock::now();
            f();
            ms = std::min(ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        return ms;
    };
    const double onGpu = best([&] { gpu->convert(t, R.data(), G.data(), B.data(), w, h, lut_, image, parallel); });
    std::vector<float> r(n), g(n), b(n);
    const double onCpu = best([&] {
        r = R, g = G, b = B;
        evaluator_.parallelFor(h / 16, [&](int band) {
            const std::size_t at = std::size_t(band) * 16 * w;
            t.apply(r.data() + at, g.data() + at, b.data() + at, std::size_t(16) * w);
        });
    });
    return onGpu < onCpu;
}

ViewerWidget::Look ViewerWidget::look() const {
    const bool gpu = displayOnGpu();
    const bool useLut = !gpu && ocio_ && !exact_ && baked_.isBaked();
    return Look{channel_, exposure_, gamma_, display_, displayView_, exact_, useLut ? baked_ : transform_, ocio_, lut_, gpu};
}

bool ViewerWidget::sameLook(const Result& r) const {
    return r.channel == channel_ && r.exposure == exposure_ && r.gamma == gamma_ && r.display == display_ && r.displayView == displayView_ &&
           r.exact == exact_;
}

void ViewerWidget::redisplay() {
    if (b_ && b_->node_ && compare_ != Compare::Off) {
        b_->copyLook(*this);
        b_->redisplay();
    }
    // A cached image has no pixel values to convert again, and the pixels shown may lack the
    // channel now asked for (only the shown channels are rendered): look up or render the new look.
    if (fromCache_ || linearDifference() || (rendered_ && !hasChannelsFor(channel_))) return renderVisible();
    rebuildDisplay();
    if (rendered_ && node_) {
        try {
            shownKey_ = cacheKey(frame_, step_, shown_);
            storeInCache();
        } catch (const std::exception&) {
            shownKey_ = 0;
        }
    }
    redraw();
}

void ViewerWidget::buildLut() {
    for (std::size_t i = 0; i < lut_.size(); ++i) {
        const double v = std::pow(double(i) / 4096.0, 1.0 / gamma_);
        // OCIO's display transform comes before (display-referred values in): gamma only. The
        // built-in config's sRGB curve is folded in here.
        lut_[i] = static_cast<std::uint8_t>(std::clamp(std::lround((ocio_ ? v : srgb(v)) * 255.0), 0L, 255L));
    }
}

void ViewerWidget::refresh() {
    if (!frameRequest_) markKeys_.clear();  // not a frame change: the graph may have changed
    updateBox();
    if ((fitPending_ || !userView_) && !box_.empty()) fit();
    renderVisible();
    syncCompare(true);
}

void ViewerWidget::updateBox() {
    message_.clear();
    box_ = {};
    if (!node_) {
        message_ = "Select a node to view it.";
    } else {
        try {
            const core::Box2i rod = node_->getRegionOfDefinition(graph::RenderContext{frame_});
            if (rod.empty()) {
                message_ = "Nothing to show: the image is empty.";
                // Say why: required inputs not connected, or the first input.
                if (const auto missing = node_->missingInputs(); !missing.empty()) {
                    QStringList names;
                    for (const std::string& n : missing) names << QString("'%1'").arg(QString::fromStdString(n));
                    message_ = QString("Nothing to show: %1 %2 to be connected (or declared optional: optional input name;).")
                                   .arg(names.join(", "), missing.size() == 1 ? "needs" : "need");
                } else if (node_->inputCount() > 0) {
                    QString label = QString::fromStdString(node_->inputLabel(0));
                    if (label.isEmpty()) label = "1";
                    if (!node_->input(0))
                        message_ = QString("Nothing to show: input '%1' isn't connected.").arg(label);
                    else
                        message_ = QString("Nothing to show: input '%1' (%2) has no image.").arg(label, QString::fromStdString(node_->input(0)->name()));
                }
            }
            box_ = rod;
        } catch (const std::exception& e) {
            message_ = QString("Render failed: %1").arg(e.what());
        }
    }
}

// Compare ------------------------------------------------------------------------------------

void ViewerWidget::setCompareNode(graph::Node* node) {
    const bool wasLinear = linearDifference();
    if (!node) {
        if (b_) {
            b_->stopRendering();
            b_->renderPending_ = false;
            b_->node_ = nullptr;
            b_->clearShown();
            b_->clearCache();
        }
        compare_ = Compare::Off;
        compareOffset_ = 0;
        if (wasLinear) renderVisible();  // A alone again
        redraw();
        Q_EMIT viewMoved();
        return;
    }
    if (!b_) {
        b_ = std::make_unique<ViewerWidget>(evaluator_);
        b_->setAttribute(Qt::WA_DontShowOnScreen);
        b_->setPrefetchEnabled(false);
        connect(b_.get(), &ViewerWidget::rendered, this, [this] { redraw(); });
    }
    if (b_->node_ != node) {
        b_->stopRendering();
        b_->renderPending_ = false;
        b_->node_ = node;
        b_->clearShown();
    }
    // B never fits itself: it follows A.
    b_->userView_ = true;
    b_->fitPending_ = false;
    if (compare_ == Compare::SideBySide && !userView_) fit();
    syncCompare(true);
    if (linearDifference()) renderVisible();  // the difference is with the new B
    redraw();
}

graph::Node* ViewerWidget::compareNode() const { return b_ ? b_->node_ : nullptr; }

void ViewerWidget::setCompare(Compare mode) {
    if (mode == compare_) return;
    const bool layout = mode == Compare::SideBySide || compare_ == Compare::SideBySide;
    compare_ = mode;
    // Side by side shows both images: fit them (unless the user has a view of their own).
    if (layout && !userView_) fit();
    syncCompare(true);
    renderVisible();  // the visible part of A changes with the layout
    redraw();
    Q_EMIT viewMoved();
}

void ViewerWidget::setCompareFrameOffset(int offset) {
    if (offset == compareOffset_) return;
    compareOffset_ = offset;
    syncCompare(true);
    if (linearDifference()) renderVisible();  // B's frame is part of the difference
    redraw();
    Q_EMIT viewMoved();
}

void ViewerWidget::setCompareAbsolute(bool absolute) {
    if (absolute == compareAbsolute_) return;
    compareAbsolute_ = absolute;
    syncCompare(true);
    if (linearDifference()) renderVisible();
    redraw();
    Q_EMIT viewMoved();
}

void ViewerWidget::setWipe(double fraction) {
    wipe_ = std::clamp(fraction, 0.0, 1.0);
    redraw();
}

double ViewerWidget::wipeFraction(QPointF at) const {
    if (compare_ == Compare::WipeHorizontal) return height() > 0 ? at.y() / height() : 0.5;
    return width() > 0 ? at.x() / width() : 0.5;
}

void ViewerWidget::copyLook(const ViewerWidget& a) {
    channel_ = a.channel_;
    exposure_ = a.exposure_;
    gamma_ = a.gamma_;
    lut_ = a.lut_;
    display_ = a.display_;
    displayView_ = a.displayView_;
    transform_ = a.transform_;
    baked_ = a.baked_;
    exact_ = a.exact_;
    gpu_ = a.gpu_;
    gpuFaster_ = a.gpuFaster_;
    ocio_ = a.ocio_;
    configId_ = a.configId_;
}

double ViewerWidget::sideOffset() const {
    if (!b_ || !b_->node_ || box_.empty() || b_->box_.empty()) return 0.0;
    const double gap = std::max(8.0, std::round(0.02 * box_.width()));
    return double(box_.x2) - double(b_->box_.x1) + gap;
}

void ViewerWidget::followView(const ViewerWidget& a, double offsetX) {
    zoom_ = a.zoom_;
    pan_ = a.toWidget(QPointF(box_.x1 + offsetX, box_.y2));
}

void ViewerWidget::syncCompare(bool refresh) {
    if (!b_ || !b_->node_ || compare_ == Compare::Off) return;
    ViewerWidget& b = *b_;
    if (b.size() != size()) b.resize(size());
    b.quiet_ = linearDifference();
    b.copyLook(*this);
    b.roi_ = roi_;
    b.playing_ = playing_;
    if (refresh || b.frame_ != compareFrame(frame_)) {
        b.frame_ = compareFrame(frame_);
        b.updateBox();
        b.followView(*this, compare_ == Compare::SideBySide ? sideOffset() : 0.0);
        b.renderVisible();
        return;
    }
    b.followView(*this, compare_ == Compare::SideBySide ? sideOffset() : 0.0);
    b.viewChanged();
}

void ViewerWidget::setRoi(const core::Box2i& roi) {
    roi_ = roi.empty() ? core::Box2i{} : roi;
    renderVisible();
    syncCompare(true);
    redraw();
    Q_EMIT viewMoved();
}

QString ViewerWidget::zoomText() const {
    auto number = [](double v) {
        const double r = std::round(v * 10.0) / 10.0;
        return r == std::round(r) ? QString::number(qint64(std::llround(r))) : QString::number(r, 'f', 1);
    };
    if (zoom_ >= 1.0 - 1e-9) return number(zoom_) + ":1";
    return "1:" + number(1.0 / zoom_);
}

void ViewerWidget::zoomBy(double factor) {
    if (factor == 1.0) return;
    // The next power of two in that direction.
    const double l = std::log2(zoom_);
    const double next = factor > 1.0 ? std::floor(l + 1e-9) + 1.0 : std::ceil(l - 1e-9) - 1.0;
    setView(std::exp2(std::clamp(next, -6.0, 6.0)), toImage(QPointF(width() / 2.0, height() / 2.0)));
}

core::Box2i ViewerWidget::boxFromWidget(QPointF a, QPointF b) const {
    const QPointF p = toImage(a), q = toImage(b);
    const core::Box2i r{int(std::floor(std::min(p.x(), q.x()))), int(std::floor(std::min(p.y(), q.y()))), int(std::ceil(std::max(p.x(), q.x()))),
                        int(std::ceil(std::max(p.y(), q.y())))};
    return r.intersect(box_);
}

int ViewerWidget::wantedStep() const {
    const double screen = zoom_ * devicePixelRatioF();  // screen pixels per image pixel
    int s = 1;
    while (s < kMaxStep && 2.0 * s * screen <= 1.0) s *= 2;
    return s;
}

core::Box2i ViewerWidget::visibleBox() const {
    const QPointF a = toImage(QPointF(0, height())), b = toImage(QPointF(width(), 0));  // bottom-left, top-right
    const core::Box2i v{int(std::floor(a.x())), int(std::floor(a.y())), int(std::ceil(b.x())), int(std::ceil(b.y()))};
    return roi_.empty() ? v.intersect(box_) : v.intersect(box_).intersect(roi_);
}

core::Hash ViewerWidget::nodeKey(const graph::Node& node, double frame, bool memo) const {
    if (!memo) return evaluator_.nodeHash(node, graph::RenderContext{frame});
    const MarkKey k{&node, frame};
    if (auto it = markKeys_.find(k); it != markKeys_.end()) return it->second;
    const core::Hash h = evaluator_.nodeHash(node, graph::RenderContext{frame});
    markKeys_.emplace(k, h);
    return h;
}

core::Hash ViewerWidget::cacheKey(double frame, int step, const core::Box2i& region, bool memo) const {
    core::Hasher h;
    h.add(nodeKey(*node_, frame, memo));
    if (linearDifference() && b_ && b_->node_) {  // the difference also depends on B at its frame
        h.add(std::string_view("linear difference"));
        h.add(nodeKey(*b_->node_, compareFrame(frame), memo));
    }
    h.add(step).add(region).add(channel_.toStdString()).add(exposure_).add(gamma_);
    h.add(display_.toStdString()).add(displayView_.toStdString()).add(configId_).add(exact_).add(displayOnGpu());
    return h.value();
}

void ViewerWidget::storeInCache() {
    if (!rendered_ || image_.isNull() || shownKey_ == 0) return;
    store(shownKey_, CacheEntry{image_, channels_, shown_, sampleBox_, step_, {}, texture_});
}

void ViewerWidget::store(core::Hash key, CacheEntry entry) {
    if (entry.image.isNull() || key == 0) return;
    if (auto it = cache_.find(key); it != cache_.end()) {
        cacheBytes_ -= std::size_t(it->second.image.sizeInBytes());
        lru_.erase(it->second.lru);
        cache_.erase(it);
    }
    lru_.push_front(key);
    entry.lru = lru_.begin();
    cacheBytes_ += std::size_t(entry.image.sizeInBytes());
    cache_[key] = std::move(entry);
    while (cacheBytes_ > kCacheBytes && lru_.size() > 1) {
        auto old = cache_.find(lru_.back());
        cacheBytes_ -= std::size_t(old->second.image.sizeInBytes());
        cache_.erase(old);
        lru_.pop_back();
    }
}

void ViewerWidget::clearCache() {
    markKeys_.clear();
    prefetchFailed_.clear();
    cache_.clear();
    lru_.clear();
    cacheBytes_ = 0;
}

std::vector<int> ViewerWidget::cachedFrames(int first, int last) const {
    std::vector<int> out;
    if (!node_ || !rendered_ || cache_.empty() || last - first > 5000) return out;
    try {
        for (int f = first; f <= last; ++f)
            if (cache_.count(cacheKey(f, step_, shown_, true))) out.push_back(f);
    } catch (const std::exception&) {
        out.clear();
    }
    return out;
}

QString ViewerWidget::scriptMessage() const {
    if (auto* e = dynamic_cast<const nodes::Script*>(node_); e && !e->ok()) return "The script has errors (see Properties): it renders black.";
    return {};
}

void ViewerWidget::clearShown() {
    view_ = image::TileView();
    shown_ = sampleBox_ = {};
    rendered_ = false;
    fromCache_ = false;
    shownKey_ = 0;
    channels_.clear();
    image_ = QImage();
    texture_.reset();
}

void ViewerWidget::renderVisible(bool force) {
    if (quiet_) {  // B of a difference (linear): A's render gives its values; stop any of its own
        renderPending_ = false;
        rendering_ = false;
        renderer_.cancel();
        redraw();
        return;
    }
    renderPending_ = false;
    frameImage_ = frameRequest_;
    if (!frameRequest_) editClock_.restart();  // an edit, a view change, a hover render
    // Whatever runs now is for an older request.
    ++generation_;
    const std::uint64_t generation = generation_;
    prefetchTimer_.stop();  // an interactive request: prefetch waits until it's done
    adoptPrefetch_ = false;
    auto finishNow = [&] {  // shown without a background render
        if (!prefetchInFlight_) renderer_.cancel();  // a prefetch ahead goes on (playback from the cache)
        rendering_ = false;
        redraw();
        Q_EMIT rendered();
        schedulePrefetch(prefetchDelay());
    };
    if (!node_ || box_.empty()) {  // refresh()'s messages come with an empty box
        clearShown();
        renderMs_ = 0.0;
        return finishNow();
    }
    message_.clear();
    const graph::RenderContext ctx{frame_};
    const int step = wantedStep();
    // The visible part. Zoomed out, plus a quarter of the view on each side, so small pans only
    // redraw (samples aren't cached); at step 1 a pan views cached tiles, so no margin is needed.
    const double m = step > 1 ? 0.25 : 0.0;
    const QPointF a = toImage(QPointF(-m * width(), (1 + m) * height())), b = toImage(QPointF((1 + m) * width(), -m * height()));
    core::Box2i want = core::Box2i{int(std::floor(a.x())), int(std::floor(a.y())), int(std::ceil(b.x())), int(std::ceil(b.y()))}.intersect(box_);
    if (!roi_.empty()) want = want.intersect(roi_);  // only the region of interest renders
    if (want.empty()) {
        clearShown();
        renderMs_ = 0.0;
        return finishNow();
    }
    core::Hash key = 0;
    try {
        key = cacheKey(frame_, step, want);
    } catch (const std::exception& e) {
        clearShown();
        message_ = QString("Render failed: %1").arg(e.what());
        return finishNow();
    }
    if (auto it = cache_.find(key); !force && it != cache_.end()) {
        const auto t0 = std::chrono::steady_clock::now();
        const CacheEntry& c = it->second;
        lru_.splice(lru_.begin(), lru_, c.lru);
        view_ = image::TileView();
        image_ = c.image;
        texture_ = c.texture;
        channels_ = c.channels;
        shown_ = c.shown;
        sampleBox_ = c.sampleBox;
        step_ = c.step;
        rendered_ = fromCache_ = true;
        shownKey_ = key;
        renderMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        message_ = scriptMessage();
        return finishNow();
    }

    // In the background. The job gets copies of everything it needs except the node (which the
    // edit guard keeps unchanged while it runs) and the evaluator (thread-safe).
    rendering_ = true;
    requested_ = want;
    requestedStep_ = step;
    renderClock_.restart();
    if (prefetchInFlight_ && std::find(prefetchKeys_.begin(), prefetchKeys_.end(), key) != prefetchKeys_.end() && !force) {
        // The prefetch is rendering exactly this image (playback caught up with it): wait for it.
        adoptPrefetch_ = true;
        adoptKey_ = key;
        redraw();
        QTimer::singleShot(kIndicatorMs + 10, this, [this] { redraw(); });
        return;
    }
    prefetchInFlight_ = regionInFlight_ = false;  // the submit below cancels it
    prefetchKeys_.clear();
    const auto* viewNode = node_->inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(node_) : nullptr;
    const bool coarse = !force && !playing_ && lastFullMs_ > kCoarseAfterMs && viewNode && viewNode->rendersSampled(ctx);
    const graph::Node* node = node_;
    const double frame = frame_;
    const Look look = this->look();
    const graph::Node* other = linearDifference() && b_ ? b_->node_ : nullptr;
    const double otherFrame = compareFrame(frame_);
    render::Evaluator& evaluator = evaluator_;
    const Textures textures = jobTextures();
    renderer_.submit([=, this, &evaluator](const std::atomic<bool>& cancel) {
        const graph::RenderContext c{frame, &cancel};
        auto post = [this](Result r) {
            auto shared = std::make_shared<Result>(std::move(r));
            QMetaObject::invokeMethod(this, [this, shared] { accept(*shared); }, Qt::QueuedConnection);
        };
        try {
            if (coarse) {
                Result r = renderResult(evaluator, node, c, want, step * 4, look, other, otherFrame,
                                        textures == Textures::None ? Textures::None : Textures::Upload);
                r.generation = generation;
                r.final = false;
                post(std::move(r));
            }
            c.throwIfCancelled();
            Result r = renderResult(evaluator, node, c, want, step, look, other, otherFrame, textures);
            r.generation = generation;
            r.key = key;
            const GpuTextureRef texture = r.imagePending ? r.texture : nullptr;
            post(std::move(r));
            if (texture) {
                QImage image;
                if (GpuDisplay* gpu = GpuDisplay::instance())
                    gpu->download(*texture, image, [&evaluator](int n, const std::function<void(int)>& body) { evaluator.parallelFor(n, body); });
                QMetaObject::invokeMethod(this, [this, generation, texture, image] { imageArrived(generation, texture, image); },
                                          Qt::QueuedConnection);
            }
        } catch (const graph::RenderCancelled&) {
            // a newer request (or an edit) took over
        } catch (const std::exception& e) {
            Result r;
            r.generation = generation;
            r.error = QString::fromUtf8(e.what());
            post(std::move(r));
        }
    });
    redraw();
    // "rendering..." once it has taken a moment.
    QTimer::singleShot(kIndicatorMs + 10, this, [this] { redraw(); });
}

ViewerWidget::Result ViewerWidget::renderResult(render::Evaluator& evaluator, const graph::Node* node, const graph::RenderContext& ctx,
                                                const core::Box2i& want, int step, const Look& look, const graph::Node* other,
                                                double otherFrame, Textures textures) {
    const bool textureFirst = textures == Textures::Convert;
    const auto t0 = std::chrono::steady_clock::now();
    Result r;
    r.shown = want;
    r.sampleBox = render::Evaluator::sampleBox(want, step);
    r.step = step;
    r.channel = look.channel;
    r.exposure = look.exposure;
    r.gamma = look.gamma;
    r.display = look.display;
    r.displayView = look.view;
    r.exact = look.exact;
    // Only the channels shown (and alpha, for the inspector): a plate's other layers aren't read.
    // The channel menu lists all of them.
    const image::ChannelSet available = node ? node->getChannels(ctx) : image::ChannelSet{};
    for (const std::string& n : available) r.channels << QString::fromStdString(n);
    const image::ChannelSet fetch = fetchChannels(look.channel, available);
    // Zoomed out, a view in sample units (cached tiles of samples, not copied).
    r.view = evaluator.sampledTiles(node, ctx, want, step, fetch);
    ctx.throwIfCancelled();
    if (other) {
        const graph::RenderContext oc{otherFrame, ctx.cancel};
        const image::TileView viewB = evaluator.sampledTiles(other, oc, want, step, fetch);
        ctx.throwIfCancelled();
        r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        r.image = differenceImage(evaluator, r.view, viewB, r.sampleBox, look, textureFirst ? &r.texture : nullptr);
    } else {
        r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();  // the render alone
        r.image = displayImage(evaluator, r.view, r.sampleBox, step, look, textureFirst ? &r.texture : nullptr);
    }
    if (r.texture) r.imagePending = true;  // converted into it, not read back yet
    else if (textures != Textures::None) r.texture = uploadTexture(r.image);
    return r;
}

QImage ViewerWidget::differenceImage(render::Evaluator& evaluator, const image::TileView& a, const image::TileView& b,
                                     const core::Box2i& sb, const Look& look, GpuTextureRef* texture) {
    const int w = sb.width(), h = sb.height();
    QImage image(std::max(w, 0), std::max(h, 0), QImage::Format_RGB32);
    if (sb.empty()) return image;
    // The channel of each of red, green and blue, by name (a missing one reads 0).
    std::string names[3];
    if (look.channel == kRgb) {
        names[0] = "rgba.red", names[1] = "rgba.green", names[2] = "rgba.blue";
    } else {
        const QString name = look.channel == "R" ? "rgba.red" : look.channel == "G" ? "rgba.green" : look.channel == "B" ? "rgba.blue"
                             : look.channel == "A" ? "rgba.alpha" : look.channel;
        names[0] = names[1] = names[2] = name.toStdString();
    }
    const float gain = static_cast<float>(std::exp2(look.exposure));
    const auto quantise = [&](float v) -> std::uint32_t {
        const float s = v * 4096.0f;
        if (!(s > 0.0f)) return look.lut[0];
        return look.lut[s >= 4096.0f ? 4096 : static_cast<std::size_t>(s)];
    };
    constexpr int kBand = 16;
    const int bytesPerLine = static_cast<int>(image.bytesPerLine());
    std::uint8_t* bits = image.bits();  // detaches once, here, not per thread
    // Copies one row's values of a channel into dst (a missing channel: 0).
    auto fill = [&](const image::TileView& v, const std::string& name, int y, float* dst) {
        const int c = v.channelIndex(name);
        for (int x = sb.x1; x < sb.x2;) {
            const int end = std::min(sb.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
            const image::TileView::Pixel p = v.pixel(x, y);
            if (c >= 0 && p.planes) std::copy_n(p.planes[c] + p.offset, end - x, dst + (x - sb.x1));
            else std::fill_n(dst + (x - sb.x1), end - x, 0.0f);
            x = end;
        }
    };
    if (look.ocio && !look.transform.isNoOp() && look.gpu &&
        gpuImage(evaluator, w, h, look, [&](int r, float* R, float* G, float* B) {
            const int y = sb.y2 - 1 - r;
            std::vector<float> other(static_cast<std::size_t>(w));
            float* dst[3] = {R, G, B};
            for (int k = 0; k < 3; ++k) {
                fill(a, names[k], y, dst[k]);
                fill(b, names[k], y, other.data());
                for (int i = 0; i < w; ++i) dst[k][i] = std::fabs(dst[k][i] - other[std::size_t(i)]) * gain;
            }
        }, image, texture))
        return texture && *texture ? QImage() : image;
    evaluator.parallelFor((h + kBand - 1) / kBand, [&](int band) {
        std::vector<float> rgb(std::size_t(w) * 3), other(std::size_t(w) * 3);
        float* R = rgb.data();
        float* G = R + w;
        float* B = G + w;
        float* R2 = other.data();
        float* G2 = R2 + w;
        float* B2 = G2 + w;
        float* dst[3] = {R, G, B};
        float* src[3] = {R2, G2, B2};
        for (int r = band * kBand; r < std::min(h, (band + 1) * kBand); ++r) {
            const int y = sb.y2 - 1 - r;
            for (int k = 0; k < 3; ++k) {
                fill(a, names[k], y, dst[k]);
                fill(b, names[k], y, src[k]);
            }
            for (int i = 0; i < 3 * w; ++i) rgb[std::size_t(i)] = std::fabs(rgb[std::size_t(i)] - other[std::size_t(i)]) * gain;
            if (look.ocio && !look.transform.isNoOp()) look.transform.apply(R, G, B, std::size_t(w));
            auto* line = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::ptrdiff_t>(r) * bytesPerLine);
            for (int i = 0; i < w; ++i) line[i] = 0xff000000u | (quantise(R[i]) << 16) | (quantise(G[i]) << 8) | quantise(B[i]);
        }
    });
    return image;
}

void ViewerWidget::accept(Result& r) {
    if (r.generation != generation_ || !rendering_) return;  // superseded
    if (!r.error.isEmpty()) {
        clearShown();
        rendering_ = false;
        message_ = QString("Render failed: %1").arg(r.error);
        renderMs_ = r.ms;
        redraw();
        Q_EMIT rendered();
        schedulePrefetch(prefetchDelay());
        return;
    }
    view_ = std::move(r.view);
    shown_ = r.shown;
    sampleBox_ = r.sampleBox;
    step_ = r.step;
    channels_ = r.channels;
    image_ = r.image;
    texture_ = r.texture;
    rendered_ = true;
    fromCache_ = false;
    message_ = scriptMessage();
    // The display settings changed while it rendered: convert again with the current ones (or
    // render again when the channel now shown wasn't rendered).
    const bool sameLook = this->sameLook(r);
    if (!sameLook && !hasChannelsFor(channel_)) {
        rendering_ = false;
        return renderVisible();
    }
    if (!sameLook && linearDifference()) {
        rendering_ = false;
        return renderVisible();  // the difference's pixels need B's values too: render again
    }
    if (!sameLook) rebuildDisplay();
    if (r.final && r.imagePending && image_.isNull()) {
        // On screen from the texture; storing, rendered() and prefetch wait for the image.
        rendering_ = false;
        renderMs_ = r.ms;
        lastFullMs_ = r.ms;
        shownKey_ = r.key;
        ++imagesShown_;
        redraw();
        return;
    }
    if (!r.final) {
        shownKey_ = 0;  // previews aren't cached
        ++coarseShown_;
        redraw();
        return;
    }
    rendering_ = false;
    renderMs_ = r.ms;
    lastFullMs_ = r.ms;
    shownKey_ = r.key;
    if (!sameLook) {
        try {
            shownKey_ = cacheKey(frame_, step_, shown_);
        } catch (const std::exception&) {
            shownKey_ = 0;
        }
    }
    storeInCache();
    ++imagesShown_;
    redraw();
    Q_EMIT rendered();
    schedulePrefetch(prefetchDelay());
}

void ViewerWidget::imageArrived(std::uint64_t generation, const GpuTextureRef& texture, QImage image) {
    if (generation != generation_ || texture_ != texture || !image_.isNull() || !rendered_) return;  // superseded
    if (image.isNull() || image.width() != sampleBox_.width() || image.height() != sampleBox_.height()) {
        image_ = displayImage(evaluator_, view_, sampleBox_, step_, look());  // the read back failed
        texture_.reset();
    } else {
        image_ = std::move(image);
    }
    storeInCache();
    if (!canvasWindow_) update();
    Q_EMIT rendered();
    schedulePrefetch(prefetchDelay());
}

void ViewerWidget::setPrefetchRange(int first, int last) {
    if (first == prefetchFirst_ && last == prefetchLast_) return;
    prefetchFirst_ = first;
    prefetchLast_ = last;
    schedulePrefetch(kPrefetchIdleMs);
}

void ViewerWidget::setPrefetchEnabled(bool on) {
    prefetchEnabled_ = on;
    if (on) return schedulePrefetch(0);
    prefetchTimer_.stop();
    if (prefetchInFlight_ && !adoptPrefetch_) {  // an adopted one is the frame on screen: let it finish
        renderer_.cancel();
        prefetchInFlight_ = regionInFlight_ = false;
        prefetchKeys_.clear();
    }
}

void ViewerWidget::setPlaying(bool playing) {
    playing_ = playing;
    if (b_) b_->playing_ = playing;
    if (playing) schedulePrefetch(0);
}

int ViewerWidget::prefetchDelay() const {
    if (playing_) return 0;
    if (!frameImage_ || !editClock_.isValid()) return kPrefetchIdleMs;
    return int(std::max<qint64>(0, kPrefetchIdleMs - editClock_.elapsed()));  // the idle wait after an edit still holds
}

void ViewerWidget::schedulePrefetch(int delayMs) {
    if (!prefetchEnabled_ || (prefetchLast_ < prefetchFirst_ && !regionPrefetch_)) return;
    prefetchTimer_.start(delayMs);
}

void ViewerWidget::startPrefetch() {
    if (linearDifference()) return;  // prefetched frames would be A alone
    if (!prefetchEnabled_ || rendering_ || renderPending_ || prefetchInFlight_ || !node_ || !rendered_ || shown_.empty()) return;
    if (prefetchLast_ < prefetchFirst_) {
        startRegionPrefetch();
        return;
    }
    // The next frames without an image, from the playhead in the play direction (paused: the last
    // frame change's), wrapping around the range; the view as it is now (region, step, look).
    // Light comps: several per job, rendered in parallel.
    const int n = prefetchLast_ - prefetchFirst_ + 1;
    const int dir = playDirection_ < 0 ? -1 : playDirection_ > 0 ? 1 : scrubDirection_;
    const int start = std::clamp(int(std::lround(frame_)), prefetchFirst_, prefetchLast_) - prefetchFirst_;
    const int batch = lastFullMs_ < kPrefetchBatchMs ? kPrefetchBatch : 1;
    // Full: stop rather than push out frames near the playhead.
    const std::size_t bytes = std::size_t(sampleBox_.area()) * 4;
    if (prefetchFailed_.size() > 10000) prefetchFailed_.clear();
    std::vector<std::pair<int, core::Hash>> frames;
    for (int k = 0; k < n && int(frames.size()) < batch; ++k) {
        if (cacheBytes_ + bytes * (frames.size() + 1) > kCacheBytes) break;
        const int f = prefetchFirst_ + ((start + dir * k) % n + n) % n;
        core::Hash key = 0;
        try {
            key = cacheKey(f, step_, shown_, true);  // memoised node keys: a feedback node's chain
        } catch (const std::exception&) {          // made this scan O(range^2) hashes per frame shown
            return;
        }
        if (cache_.count(key) || prefetchFailed_.count(key)) continue;
        frames.emplace_back(f, key);
    }
    if (frames.empty()) {
        startRegionPrefetch();
        return;
    }
    prefetchInFlight_ = true;
    prefetchKeys_.clear();
    for (const auto& fk : frames) prefetchKeys_.push_back(fk.second);
    const graph::Node* node = node_;
    const core::Box2i want = shown_;
    const int step = step_;
    const Look look = this->look();
    render::Evaluator& evaluator = evaluator_;
    const Textures textures = jobTextures();
    renderer_.submit([=, this, &evaluator](const std::atomic<bool>& cancel) {
        evaluator.parallelFor(int(frames.size()), [&](int i) {
            const auto [f, key] = frames[std::size_t(i)];
            Result r;
            try {
                graph::RenderContext ctx{double(f), &cancel};
                ctx.background = true;  // its tiles never evict the interactive ones (TileCache)
                r = renderResult(evaluator, node, ctx, want, step, look, nullptr, 0.0,
                                 textures == Textures::None ? Textures::None : Textures::Upload);
            } catch (const graph::RenderCancelled&) {
                return;  // an interactive request took over
            } catch (const std::exception& e) {
                r.error = QString::fromUtf8(e.what());
            }
            r.key = key;
            r.frame = f;
            auto shared = std::make_shared<Result>(std::move(r));
            QMetaObject::invokeMethod(this, [this, shared] { acceptPrefetch(*shared); }, Qt::QueuedConnection);
        });
    });
}

bool ViewerWidget::startRegionPrefetch() {
    if (!regionPrefetch_ || playing_) return false;
    // The rest of the image (or the ROI) at the step shown, then at the next coarser step (a zoom
    // out), then the part around the view at the next finer one (a zoom in), one job each.
    core::Box2i region = box_;
    if (!roi_.empty()) region = region.intersect(roi_);
    if (region.empty()) return false;
    struct Candidate {
        int step;
        core::Box2i box;
    };
    std::vector<Candidate> candidates;
    if (shown_.intersect(region) != region) candidates.push_back({step_, region});  // else all of it is on screen (so cached)
    if (step_ * 2 <= kMaxStep) candidates.push_back({step_ * 2, region});
    if (step_ > 1 && !shown_.intersect(region).empty()) candidates.push_back({step_ / 2, shown_.intersect(region)});
    if (regionDone_.size() > 256) regionDone_.clear();
    for (const Candidate& c : candidates) {
        core::Hash key = 0;
        try {
            key = cacheKey(frame_, c.step, c.box);
        } catch (const std::exception&) {
            return false;
        }
        if (regionDone_.count(key) || prefetchFailed_.count(key)) continue;
        startRegionJob(c.step, c.box, key);
        return true;
    }
    return false;
}

void ViewerWidget::startRegionJob(int step, const core::Box2i& region, core::Hash key) {
    prefetchInFlight_ = regionInFlight_ = true;
    prefetchKeys_.clear();
    const std::uint64_t job = ++prefetchJob_;
    const graph::Node* node = node_;
    const double frame = frame_;
    const QString channel = look().channel;
    render::Evaluator& evaluator = evaluator_;
    renderer_.submit([=, this, &evaluator](const std::atomic<bool>& cancel) {
        graph::RenderContext ctx{frame, &cancel};
        ctx.background = true;  // its tiles never evict the interactive ones (TileCache)
        bool ok = true;
        try {
            const image::ChannelSet fetch = fetchChannels(channel, node->getChannels(ctx));
            (void)evaluator.sampledTiles(node, ctx, region, step, fetch);  // into the tile cache; the view is dropped
        } catch (const graph::RenderCancelled&) {
            return;  // an interactive request took over
        } catch (const std::exception&) {
            ok = false;
        }
        QMetaObject::invokeMethod(
            this,
            [this, job, key, ok, step] {
                if (job != prefetchJob_ || !regionInFlight_) return;  // cancelled meanwhile
                prefetchInFlight_ = regionInFlight_ = false;
                if (!ok) {
                    prefetchFailed_.insert(key);
                    return;
                }
                regionDone_.insert(key);
                ++regionsPrefetched_;
                regionSteps_.push_back(step);
                schedulePrefetch(0);  // the next step, if any
            },
            Qt::QueuedConnection);
    });
}

void ViewerWidget::setRegionPrefetch(bool on) {
    regionPrefetch_ = on;
    if (on) schedulePrefetch(prefetchDelay());
}

void ViewerWidget::acceptPrefetch(Result& r) {
    // In flight: one of the job's frames still expected. A frame of a job cancelled after it
    // finished is still stored when it is the image the view would show.
    const auto it = std::find(prefetchKeys_.begin(), prefetchKeys_.end(), r.key);
    const bool inFlight = prefetchInFlight_ && it != prefetchKeys_.end();
    if (inFlight) {
        prefetchKeys_.erase(it);
        if (prefetchKeys_.empty()) prefetchInFlight_ = false;
    }
    const bool jobDone = inFlight && !prefetchInFlight_;
    if (inFlight && adoptPrefetch_ && rendering_ && r.key == adoptKey_) {
        // The frame on screen was waiting for this one.
        adoptPrefetch_ = false;
        r.generation = generation_;
        r.final = true;
        accept(r);
        if (jobDone && !rendering_) schedulePrefetch(0);
        return;
    }
    if (!r.error.isEmpty()) {
        if (inFlight) prefetchFailed_.insert(r.key);  // e.g. a missing file at that frame: don't retry it
        if (jobDone) schedulePrefetch(0);
        return;
    }
    // Still the image the view would show (no edit, view or look change since it started)?
    try {
        if (cacheKey(r.frame, step_, shown_) != r.key || !sameLook(r)) {
            if (jobDone) schedulePrefetch(0);
            return;
        }
    } catch (const std::exception&) {
        return;
    }
    if (!cache_.count(r.key)) {
        store(r.key, CacheEntry{r.image, r.channels, r.shown, r.sampleBox, r.step, {}, r.texture});
        ++prefetched_;
        Q_EMIT prefetched(r.frame);
    }
    if (jobDone) schedulePrefetch(0);
}

void ViewerWidget::stopRendering() {
    markKeys_.clear();  // an edit follows: node keys change
    if (b_) b_->stopRendering();
    editClock_.restart();
    renderer_.stop();
    const bool wasPrefetching = prefetchInFlight_;
    prefetchInFlight_ = regionInFlight_ = false;
    prefetchKeys_.clear();
    adoptPrefetch_ = false;
    if (wasPrefetching && !rendering_) schedulePrefetch(kPrefetchIdleMs);
    // Cut short (or its result is still on its way): render again once the edit is done.
    if (rendering_ && !renderPending_) {
        renderPending_ = true;
        QTimer::singleShot(0, this, [this] {
            if (renderPending_) renderVisible();
        });
    }
}

bool ViewerWidget::waitForRender(int timeoutMs) {
    // Sleeps in an event loop (as the app does) until rendered() or the timeout.
    QElapsedTimer t;
    t.start();
    while (isRendering() && t.elapsed() < timeoutMs) {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        connect(this, &ViewerWidget::rendered, &loop, &QEventLoop::quit);
        timeout.start(int(std::max<qint64>(1, timeoutMs - t.elapsed())));
        loop.exec();
    }
    return !isRendering();
}

void ViewerWidget::viewChanged() {
    redraw();
    Q_EMIT viewMoved();
    syncCompare(false);
    if (quiet_ || !node_ || box_.empty() || renderPending_) return;
    const core::Box2i vis = visibleBox();
    const core::Box2i have = rendering_ ? requested_ : shown_;
    const int haveStep = rendering_ ? requestedStep_ : step_;
    if ((rendered_ || rendering_) && wantedStep() == haveStep && (vis.empty() || have.intersect(vis) == vis)) return;
    renderPending_ = true;
    QTimer::singleShot(0, this, [this] {
        if (renderPending_) renderVisible();
    });
}

void ViewerWidget::setView(double zoom, QPointF at) {
    zoom_ = std::clamp(zoom, 0.02, 64.0);
    userView_ = true;
    fitPending_ = false;
    pan_ += QPointF(width() / 2.0, height() / 2.0) - toWidget(at);
    viewChanged();
}

float ViewerWidget::value(int c, int i, int j) const { return view_.at(c, i, j); }

void ViewerWidget::rebuildDisplay() {
    image_ = rendered_ ? displayImage(evaluator_, view_, sampleBox_, step_, look()) : QImage();
    texture_.reset();  // converted here, on the UI thread: the canvas uploads it
}

bool ViewerWidget::hasChannelsFor(const QString& channel) const {
    image::ChannelSet available;
    for (const QString& c : channels_) available.insert(c.toStdString());
    const image::ChannelSet& have = view_.channels();
    for (const std::string& c : fetchChannels(channel, available))
        if (available.contains(c) && !have.contains(c)) return false;
    return true;
}

image::ChannelSet ViewerWidget::fetchChannels(const QString& channel, const image::ChannelSet& available) {
    image::ChannelSet out;
    if (channel == kRgb) {
        for (const char* c : {"rgba.red", "rgba.green", "rgba.blue"})
            if (available.contains(c)) out.insert(c);
        if (out.empty() && !available.empty()) out.insert(available[0]);  // no rgb: the first channel as grey
    } else {
        const QString name = channel == "R" ? "rgba.red" : channel == "G" ? "rgba.green" : channel == "B" ? "rgba.blue" : channel == "A" ? "rgba.alpha" : channel;
        out.insert(name.toStdString());
    }
    out.insert("rgba.alpha");
    return out;
}

bool ViewerWidget::gpuImage(render::Evaluator& evaluator, int w, int h, const Look& look,
                            const std::function<void(int r, float* R, float* G, float* B)>& row, QImage& image,
                            GpuTextureRef* texture) {
    GpuDisplay* gpu = look.gpu ? GpuDisplay::instance() : nullptr;
    if (!gpu || w <= 0 || h <= 0) return false;
    auto parallel = [&evaluator](int n, const std::function<void(int)>& body) { evaluator.parallelFor(n, body); };
    auto fill = [&](float* R, float* G, float* B) {
        constexpr int kBand = 16;
        evaluator.parallelFor((h + kBand - 1) / kBand, [&](int band) {
            for (int r = band * kBand; r < std::min(h, (band + 1) * kBand); ++r) {
                const std::size_t at = std::size_t(r) * std::size_t(w);
                row(r, R + at, G + at, B + at);
            }
        });
    };
    if (texture && (*texture = gpu->convertToTexture(look.transform, w, h, fill, look.lut))) return true;
    return gpu->convert(look.transform, w, h, fill, look.lut, image, parallel);
}

QImage ViewerWidget::displayImage(render::Evaluator& evaluator, const image::TileView& view,
                                  const core::Box2i& sampleBox, [[maybe_unused]] int step, const Look& look, GpuTextureRef* texture) {
    const QString& channel = look.channel;
    const auto& lut = look.lut;
    const double exposure = look.exposure;
    const int nch = int(view.channels().size());
    if (sampleBox.empty() || nch == 0) return QImage();
    const image::ChannelSet& names = view.channels();
    const int w = sampleBox.width(), h = sampleBox.height();
    QImage image(w, h, QImage::Format_RGB32);
    // Which channels go to red, green and blue.
    auto index = [&](const std::string& name) { return names.indexOf(name); };
    int ch[3];
    if (channel == kRgb) {
        ch[0] = index("rgba.red"), ch[1] = index("rgba.green"), ch[2] = index("rgba.blue");
        if (ch[0] < 0 && ch[1] < 0 && ch[2] < 0) ch[0] = ch[1] = ch[2] = 0;  // no rgb: the first channel as grey
    } else {
        const QString name = channel == "R" ? "rgba.red" : channel == "G" ? "rgba.green" : channel == "B" ? "rgba.blue" : channel == "A" ? "rgba.alpha" : channel;
        ch[0] = ch[1] = ch[2] = index(name.toStdString());
    }
    const float gain = static_cast<float>(std::exp2(exposure));
    auto display = [&](float v) -> std::uint32_t {
        const float s = v * gain * 4096.0f;
        if (!(s > 0.0f)) return lut[0];  // also NaN
        return lut[s >= 4096.0f ? 4096 : static_cast<std::size_t>(s)];
    };
    auto pack = [&](const float* const src[3], int i) {
        const std::uint32_t rv = src[0] ? display(src[0][i]) : lut[0];
        const std::uint32_t gv = src[1] ? display(src[1][i]) : lut[0];
        const std::uint32_t bv = src[2] ? display(src[2][i]) : lut[0];
        return 0xff000000u | (rv << 16) | (gv << 8) | bv;
    };
    // Bands of rows in parallel; along a row, one tile lookup per tile, then plain pointers.
    constexpr int kBand = 16;
    const int bytesPerLine = static_cast<int>(image.bytesPerLine());
    std::uint8_t* bits = image.bits();  // detaches once, here, not per thread
    const core::Box2i sb = sampleBox;
    if (look.ocio && !look.transform.isNoOp()) {
        // On the GPU when there is one.
        if (look.gpu && gpuImage(evaluator, w, h, look, [&](int r, float* R, float* G, float* B) {
                const int y = sb.y2 - 1 - r;
                float* dstRow[3] = {R, G, B};
                for (int x = sb.x1; x < sb.x2;) {
                    const int end = std::min(sb.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                    const image::TileView::Pixel p = view.pixel(x, y);
                    for (int k = 0; k < 3; ++k) {
                        float* d = dstRow[k] + (x - sb.x1);
                        if (ch[k] >= 0 && p.planes) {
                            const float* s = p.planes[ch[k]] + p.offset;
                            for (int i = 0; i < end - x; ++i) d[i] = s[i] * gain;
                        } else {
                            std::fill_n(d, end - x, 0.0f);
                        }
                    }
                    x = end;
                }
            }, image, texture))
            return texture && *texture ? QImage() : image;
        // OCIO: each row's rgb (exposure applied) through the display transform, then gamma and
        // 8 bits through the lut.
        auto quantise = [&](float v) -> std::uint32_t {
            const float s = v * 4096.0f;
            if (!(s > 0.0f)) return lut[0];
            return lut[s >= 4096.0f ? 4096 : static_cast<std::size_t>(s)];
        };
        evaluator.parallelFor((h + kBand - 1) / kBand, [&](int band) {
            std::vector<float> rgb(std::size_t(w) * 3);
            float* R = rgb.data();
            float* G = R + w;
            float* B = G + w;
            float* dstRow[3] = {R, G, B};
            for (int r = band * kBand; r < std::min(h, (band + 1) * kBand); ++r) {
                const int y = sb.y2 - 1 - r;
                {
                    for (int x = sb.x1; x < sb.x2;) {
                        const int end = std::min(sb.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                        const image::TileView::Pixel p = view.pixel(x, y);
                        for (int k = 0; k < 3; ++k) {
                            if (ch[k] >= 0 && p.planes) std::copy_n(p.planes[ch[k]] + p.offset, end - x, dstRow[k] + (x - sb.x1));
                            else std::fill_n(dstRow[k] + (x - sb.x1), end - x, 0.0f);
                        }
                        x = end;
                    }
                }
                for (float& v : rgb) v *= gain;
                look.transform.apply(R, G, B, std::size_t(w));
                auto* line = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::ptrdiff_t>(r) * bytesPerLine);
                for (int i = 0; i < w; ++i) line[i] = 0xff000000u | (quantise(R[i]) << 16) | (quantise(G[i]) << 8) | quantise(B[i]);
            }
        });
        return image;
    }
    evaluator.parallelFor((h + kBand - 1) / kBand, [&](int band) {
        for (int r = band * kBand; r < std::min(h, (band + 1) * kBand); ++r) {
            const int y = sb.y2 - 1 - r;  // the top row is the highest y
            auto* line = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::ptrdiff_t>(r) * bytesPerLine);
            for (int x = sb.x1; x < sb.x2;) {
                const int end = std::min(sb.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                const image::TileView::Pixel p = view.pixel(x, y);
                const float* src[3];
                for (int k = 0; k < 3; ++k) src[k] = ch[k] >= 0 && p.planes ? p.planes[ch[k]] + p.offset : nullptr;
                std::uint32_t* dst = line + (x - sb.x1);
                for (int i = 0; i < end - x; ++i) dst[i] = pack(src, i);
                x = end;
            }
        }
    });
    return image;
}

void ViewerWidget::fit() {
    fitPending_ = false;
    userView_ = false;
    if (box_.empty() || width() <= 0 || height() <= 0) {
        fitPending_ = true;
        return;
    }
    // Side by side: A and B (B shifted right) together.
    core::Box2i fb = box_;
    if (compare_ == Compare::SideBySide && b_ && b_->node_) {
        b_->frame_ = compareFrame(frame_);
        b_->updateBox();
        if (!b_->box_.empty()) {
            const int off = int(std::lround(sideOffset()));
            const core::Box2i& bb = b_->box_;
            fb = {std::min(box_.x1, bb.x1 + off), std::min(box_.y1, bb.y1), std::max(box_.x2, bb.x2 + off), std::max(box_.y2, bb.y2)};
        }
    }
    zoom_ = 0.95 * std::min(double(width()) / fb.width(), double(height()) / fb.height());
    // fb's top-left corner where it centres fb, then the pan of box_'s top-left corner.
    const QPointF corner((width() - fb.width() * zoom_) / 2, (height() - fb.height() * zoom_) / 2);
    pan_ = corner + QPointF((box_.x1 - fb.x1) * zoom_, (fb.y2 - box_.y2) * zoom_);
    redraw();
    Q_EMIT viewMoved();
}

QPointF ViewerWidget::toWidget(QPointF image) const {
    return {pan_.x() + (image.x() - box_.x1) * zoom_, pan_.y() + (box_.y2 - image.y()) * zoom_};
}

QPointF ViewerWidget::toImage(QPointF widget) const {
    return {box_.x1 + (widget.x() - pan_.x()) / zoom_, box_.y2 - (widget.y() - pan_.y()) / zoom_};
}

QPoint ViewerWidget::sampleAt(int x, int y) const {
    // Sample i's block is centred on its pixel: [i * step + 0.5 - step / 2, ... + step).
    auto s = [&](int v) { return int(std::floor((v + step_ / 2.0) / step_)); };
    return step_ == 1 ? QPoint(x, y) : QPoint(s(x), s(y));
}

QRgb ViewerWidget::displayed(int x, int y) const {
    if (image_.isNull() || !box_.contains(x, y)) return 0;
    const QPoint p = sampleAt(x, y);
    if (!sampleBox_.contains(p.x(), p.y())) return 0;
    return image_.pixel(p.x() - sampleBox_.x1, sampleBox_.y2 - 1 - p.y());
}

QString ViewerWidget::inspect(int x, int y) const {
    if (!rendered_ || !box_.contains(x, y)) return QString("x %1  y %2").arg(x).arg(y);
    const QPoint p = sampleAt(x, y);
    if (!sampleBox_.contains(p.x(), p.y())) return QString("x %1  y %2").arg(x).arg(y);
    // Zoomed out: the pixel whose value is shown here.
    QString s = QString("x %1  y %2").arg(p.x() * step_).arg(p.y() * step_);
    const image::ChannelSet& names = view_.channels();
    for (std::size_t c = 0; c < names.size(); ++c)
        s += QString("   %1 %2").arg(QString::fromStdString(names[c])).arg(double(value(int(c), p.x(), p.y())), 0, 'g', 6);
    if (step_ > 1) s += QString("   (1:%1)").arg(step_);
    return s;
}

void ViewerWidget::drawLayer(QPainter& p, const ViewerWidget& w) const {
    if (w.box_.empty()) return;
    const QRectF rod(w.toWidget(QPointF(w.box_.x1, w.box_.y2)), w.toWidget(QPointF(w.box_.x2, w.box_.y1)));
    if (!w.image_.isNull() || (drawingCanvas_ && w.texture_)) {
        // Sample blocks centred on their pixels, clipped to the RoD.
        const double o = 0.5 - w.step_ / 2.0;
        const QRectF target(w.toWidget(QPointF(w.sampleBox_.x1 * w.step_ + o, w.sampleBox_.y2 * w.step_ + o)),
                            w.toWidget(QPointF(w.sampleBox_.x2 * w.step_ + o, w.sampleBox_.y1 * w.step_ + o)));
        // On the canvas, the job's texture when there is one (no upload on this thread).
        const bool smooth = w.step_ == 1 && w.zoom_ < 1.0;
        bool drawn = false;
        if (drawingCanvas_ && w.texture_ && w.texture_->width == w.sampleBox_.width() && w.texture_->height == w.sampleBox_.height() &&
            p.compositionMode() == QPainter::CompositionMode_SourceOver) {
            QRectF clip = rod;
            if (p.hasClipping()) clip &= p.clipBoundingRect();
            p.beginNativePainting();
            drawn = drawingCanvas_->drawTexture(*w.texture_, target, clip, smooth);
            p.endNativePainting();
            if (drawn) ++const_cast<ViewerWidget*>(this)->textureDraws_;
        }
        if (!drawn && !w.image_.isNull()) {
        p.save();
        p.setClipRect(rod, p.hasClipping() ? Qt::IntersectClip : Qt::ReplaceClip);
        // Zoomed out the blocks are exact samples: no smoothing. Between 1:2 and 1:1, smooth as before.
        p.setRenderHint(QPainter::SmoothPixmapTransform, smooth);
        p.drawImage(target, w.image_);
        p.restore();
        }
    }
    p.save();
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);
    p.setPen(QPen(QColor(120, 120, 130), 1, Qt::DashLine));
    p.setBrush(Qt::NoBrush);
    p.drawRect(rod.adjusted(-0.5, -0.5, 0.5, 0.5));
    p.restore();
}

void ViewerWidget::redraw() {
    if (canvasWindow_) canvasWindow_->schedule();
    else update();
}

void ViewerWidget::setGlCanvas(bool on) { glCanvas_ = on; }

ViewerWidget::Textures ViewerWidget::jobTextures() const {
    // Only a canvas draws textures: a viewer without one (hidden, a compare B, not shown yet)
    // uploading its images paid ~1-2 ms per render for nothing.
    if (!canvasWindow_ || !glCanvas_) return Textures::None;
    // A GPU display goes into a texture shown at once; the image (for the display cache and
    // raster paints) is read back after it is up.
    return textureFirst_ && compare_ != Compare::Difference ? Textures::Convert : Textures::Upload;
}

GpuTextureRef ViewerWidget::uploadTexture(const QImage& image) {
    if (!glCanvas_ || image.isNull()) return nullptr;
    GpuDisplay* gpu = GpuDisplay::instance();
    return gpu ? gpu->upload(image) : nullptr;
}

QImage ViewerWidget::canvasGrab() { return canvasWindow_ ? canvasWindow_->grabFrame() : QImage(); }

void ViewerWidget::repaintNow() {
    if (canvasWindow_) canvasWindow_->render();
    else repaint();
}

void ViewerWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    // The canvas once the viewer is on screen (hidden B viewers never get one), when OpenGL works.
    if (!canvas_ && glCanvas_ && !testAttribute(Qt::WA_DontShowOnScreen) && GpuDisplay::instance()) {
        canvasWindow_ = new ViewerCanvas(*this);
        canvas_ = QWidget::createWindowContainer(canvasWindow_, this);
        canvas_->setAttribute(Qt::WA_TransparentForMouseEvents);
        canvas_->setFocusPolicy(Qt::NoFocus);
        canvas_->setGeometry(rect());
        canvas_->show();
    }
}

void ViewerWidget::paintEvent(QPaintEvent*) {
    // With the canvas this runs only on exposes, resizes and grab() (redraw() schedules the
    // canvas, not this): the canvas covers it on screen, and grab() can't see native windows.
    QPainter p(this);
    paintScene(p);
}

void ViewerWidget::paintScene(QPainter& p) {
    p.fillRect(rect(), QColor(24, 24, 26));
    const bool withB = b_ && b_->node_ && compare_ != Compare::Off;
    const bool horizontal = compare_ == Compare::WipeHorizontal;
    const double wipeX = horizontal ? wipe_ * height() : wipe_ * width();  // the line's position
    if (withB && isWipe()) {
        p.save();
        p.setClipRect(horizontal ? QRectF(0, 0, width(), wipeX) : QRectF(0, 0, wipeX, height()));
        drawLayer(p, *this);
        p.setClipRect(horizontal ? QRectF(0, wipeX, width(), height() - wipeX)
                                 : QRectF(wipeX, 0, width() - wipeX, height()));
        drawLayer(p, *b_);
        p.restore();
    } else if (withB && compare_ == Compare::Difference) {
        // |A - B| of the displayed images: black where they match.
        auto difference = [&](QPainter& q) {
            q.fillRect(rect(), Qt::black);
            drawLayer(q, *this);
            q.save();
            q.setCompositionMode(QPainter::CompositionMode_Difference);
            drawLayer(q, *b_);
            q.restore();
        };
        if (p.paintEngine() && p.paintEngine()->type() == QPaintEngine::Raster) {
            difference(p);
        } else {
            // Qt's OpenGL paint engine has no Difference mode: composed on the CPU, then drawn.
            ViewerCanvas* canvas = drawingCanvas_;
            drawingCanvas_ = nullptr;  // images, not textures, in the raster composition
            const qreal dpr = p.device()->devicePixelRatioF();
            QImage composed((QSizeF(size()) * dpr).toSize(), QImage::Format_RGB32);
            composed.setDevicePixelRatio(dpr);
            {
                QPainter q(&composed);
                difference(q);
            }
            drawingCanvas_ = canvas;
            p.drawImage(QPointF(0, 0), composed);
        }
    } else if (withB && compare_ == Compare::DifferenceLinear) {
        drawLayer(p, *this);  // A's image is the difference already
    } else {
        drawLayer(p, *this);
        if (withB) drawLayer(p, *b_);  // side by side
    }
    // Labels: which image is where.
    if (withB) {
        p.setPen(QColor(200, 200, 210));
        const QString a = QString::fromStdString(node_ ? node_->name() : std::string());
        const QString b = QString::fromStdString(b_->node_->name());
        const QRect r = rect().adjusted(12, 12, -12, -12);
        if (horizontal) {
            p.setPen(QPen(QColor(240, 240, 240), 1));
            p.drawLine(QPointF(0, wipeX), QPointF(width(), wipeX));
            p.drawText(QRectF(12, wipeX - 24, std::max(0.0, width() - 24.0), 20), Qt::AlignLeft | Qt::AlignVCenter, "A  " + a);
            p.drawText(QRectF(12, wipeX + 4, std::max(0.0, width() - 24.0), 20), Qt::AlignLeft | Qt::AlignVCenter, "B  " + b);
        } else if (compare_ == Compare::Wipe) {
            p.setPen(QPen(QColor(240, 240, 240), 1));
            p.drawLine(QPointF(wipeX, 0), QPointF(wipeX, height()));
            p.drawText(QRectF(0, height() - 28, std::max(0.0, wipeX - 8), 20), Qt::AlignRight | Qt::AlignVCenter, "A  " + a);
            p.drawText(QRectF(wipeX + 8, height() - 28, std::max(0.0, width() - wipeX - 8), 20), Qt::AlignLeft | Qt::AlignVCenter, "B  " + b);
        } else if (compare_ == Compare::Difference) {
            p.drawText(r, Qt::AlignBottom | Qt::AlignLeft, QString("difference  A  %1  -  B  %2").arg(a, b));
        } else if (compare_ == Compare::DifferenceLinear) {
            p.drawText(r, Qt::AlignBottom | Qt::AlignLeft, QString("difference, linear values  A  %1  -  B  %2").arg(a, b));
        } else if (!box_.empty() && !b_->box_.empty()) {
            p.drawText(toWidget(QPointF(box_.x1, box_.y1)) + QPointF(0, 16), "A  " + a);
            p.drawText(b_->toWidget(QPointF(b_->box_.x1, b_->box_.y1)) + QPointF(0, 16), "B  " + b);
        }
    }
    // The region of interest (and the one being drawn).
    auto drawRoi = [&](const QRectF& r, const QColor& c) {
        p.setPen(QPen(c, 1, Qt::DashLine));
        p.setBrush(Qt::NoBrush);
        p.drawRect(r);
    };
    if (!roi_.empty()) drawRoi(QRectF(toWidget(QPointF(roi_.x1, roi_.y2)), toWidget(QPointF(roi_.x2, roi_.y1))), QColor(240, 170, 60));
    if (roiDragging_) drawRoi(QRectF(roiStart_, roiEnd_).normalized(), QColor(240, 200, 120));
    if (pickDragging_ && QRectF(pickStart_, pickEnd_).normalized().width() >= 3) drawRoi(QRectF(pickStart_, pickEnd_).normalized(), QColor(120, 220, 160));
    if (circles_ && overlaysShown_) circles_->paint(p);
    if (paths_) paths_->paint(p);
    if ((rendering_ || (withB && b_->rendering_)) && renderClock_.isValid() && renderClock_.elapsed() >= kIndicatorMs) {
        p.setPen(QColor(150, 190, 240));
        p.drawText(rect().adjusted(12, 12, -12, -12), Qt::AlignTop | Qt::AlignRight, coarseShown_ && step_ > requestedStep_ ? "rendering (preview)..." : "rendering...");
    }
    if (!message_.isEmpty()) {
        p.setPen(QColor(230, 200, 120));
        p.drawText(rect().adjusted(12, 12, -12, -12), Qt::AlignTop | Qt::AlignLeft | Qt::TextWordWrap, message_);
    }
}

void ViewerWidget::wheelEvent(QWheelEvent* event) {
    const QPointF at = event->position();
    const QPointF anchor = toImage(at);
    zoom_ = std::clamp(zoom_ * std::pow(1.0015, event->angleDelta().y()), 0.02, 64.0);
    userView_ = true;
    // Keep the image point under the cursor in place.
    pan_ += at - toWidget(anchor);
    viewChanged();
}

void ViewerWidget::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::MiddleButton || (event->button() == Qt::LeftButton && (event->modifiers() & Qt::AltModifier))) {
        panning_ = true;
        userView_ = true;
        lastMouse_ = event->pos();
        setCursor(Qt::ClosedHandCursor);
        return;
    }
    if (event->button() == Qt::LeftButton && (event->modifiers() & Qt::ControlModifier)) {
        roiDragging_ = true;
        roiStart_ = roiEnd_ = event->position();
        redraw();
        return;
    }
    if (picking_ && event->button() == Qt::LeftButton) {
        pickDragging_ = true;
        pickStart_ = pickEnd_ = event->position();
        pickAt(pickStart_, pickEnd_);
        return;
    }
    if (circles_ && overlaysShown_ && circles_->press(event)) return;  // a circle's handle
    if (paths_ && paths_->active() && paths_->press(event)) return;  // editing a path: clicks are its
    if (event->button() == Qt::LeftButton && isWipe() && compareNode()) {
        draggingWipe_ = true;
        setWipe(wipeFraction(event->position()));
    }
}

void ViewerWidget::mouseMoveEvent(QMouseEvent* event) {
    if (pickDragging_) {
        pickEnd_ = event->position();
        pickAt(pickStart_, pickEnd_);
        redraw();
    }
    if (circles_ && overlaysShown_ && !picking_ && circles_->move(event)) return;
    if (paths_ && !picking_ && paths_->move(event)) return;
    if (panning_) {
        pan_ += event->pos() - lastMouse_;
        lastMouse_ = event->pos();
        viewChanged();
    }
    if (roiDragging_) {
        roiEnd_ = event->position();
        redraw();
    }
    if (draggingWipe_) setWipe(wipeFraction(event->position()));
    if (fromCache_ && !playing_ && !rendering_) renderVisible(true);  // the inspector needs the values
    // The inspector: the image under the cursor (both in Difference).
    const bool withB = compareNode() && compare_ != Compare::Off;
    if (withB && b_->fromCache_ && !playing_ && !b_->rendering_) b_->renderVisible(true);
    const QPointF at = toImage(event->position());
    const QString a = inspect(int(std::floor(at.x())), int(std::floor(at.y())));
    if (!withB) return Q_EMIT hovered(a);
    const QPointF bt = b_->toImage(event->position());
    const QString b = b_->inspect(int(std::floor(bt.x())), int(std::floor(bt.y())));
    switch (compare_) {
        case Compare::Wipe:
        case Compare::WipeHorizontal: {
            const bool inA = compare_ == Compare::WipeHorizontal ? event->position().y() < wipe_ * height()
                                                                 : event->position().x() < wipe_ * width();
            return Q_EMIT hovered(inA ? "A  " + a : "B  " + b);
        }
        case Compare::Difference:
        case Compare::DifferenceLinear:
            return Q_EMIT hovered("A  " + a + "\nB  " + b);
        default:
            return Q_EMIT hovered(b_->box_.contains(int(std::floor(bt.x())), int(std::floor(bt.y()))) ? "B  " + b : "A  " + a);
    }
}

void ViewerWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (pickDragging_) {
        pickDragging_ = false;
        redraw();
        return;
    }
    if (circles_ && circles_->release(event)) return;
    if (paths_ && paths_->release(event)) return;
    if (panning_) {
        panning_ = false;
        unsetCursor();
    }
    draggingWipe_ = false;
    if (roiDragging_) {
        roiDragging_ = false;
        // A click (no box) clears it.
        const QPointF d = roiEnd_ - roiStart_;
        setRoi(std::abs(d.x()) < 3 && std::abs(d.y()) < 3 ? core::Box2i{} : boxFromWidget(roiStart_, roiEnd_));
    }
}

void ViewerWidget::contextMenuEvent(QContextMenuEvent* event) {
    if (paths_ && paths_->active() && paths_->contextMenu(event)) return;
    QWidget::contextMenuEvent(event);
}

void ViewerWidget::setPathEdit(nodes::Script* node, const std::string& knob) { paths_->setTarget(node, knob); }

void ViewerWidget::setPathOverlays(std::vector<nodes::Script*> nodes) {
    paths_->setOverlays(std::move(nodes));
    redraw();
}

void ViewerWidget::endPathEdit() {
    paths_->setTarget(nullptr, {});
    Q_EMIT pathEditEnded();
}

void ViewerWidget::setOverlaysShown(bool on) {
    if (overlaysShown_ == on) return;
    overlaysShown_ = on;
    paths_->setShowOverlays(on);
    redraw();
    Q_EMIT overlaysToggled(on);
}

void ViewerWidget::setCircleOverlays(std::vector<nodes::Script*> nodes) {
    circles_->setOverlays(std::move(nodes));
    redraw();
}

void ViewerWidget::forgetNode(const graph::Node* node) {
    paths_->forget(node);
    circles_->forget(node);
}

void ViewerWidget::setColorPick(bool on) {
    if (picking_ == on) return;
    picking_ = on;
    pickDragging_ = false;
    if (on) setCursor(Qt::CrossCursor);
    else unsetCursor();
    redraw();
}

std::optional<std::vector<double>> ViewerWidget::knownValues(const graph::Knob& knob, double frame) const {
    graph::RenderContext ctx;
    ctx.frame = frame;
    ctx.measures = &evaluator_.knownMeasures();
    std::vector<double> out;
    out.reserve(std::size_t(knob.components()));
    for (int i = 0; i < knob.components(); ++i) {
        const auto v = knob.knownValue(frame, i, ctx);
        if (!v) return std::nullopt;
        out.push_back(*v);
    }
    return out;
}

std::optional<std::array<double, 4>> ViewerWidget::pickColor(const core::Box2i& box) {
    if (!node_) return std::nullopt;
    const graph::RenderContext ctx{frame_};
    const core::Box2i b = box.intersect(node_->getRegionOfDefinition(ctx));
    if (b.empty()) return std::nullopt;
    static const char* const kRgba[] = {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
    const image::ChannelSet has = node_->getChannels(ctx);
    image::ChannelSet want;
    for (const char* c : kRgba)
        if (has.contains(c)) want.insert(c);
    if (want.empty()) return std::nullopt;
    image::ImageBuffer img;
    try {
        img = evaluator_.readRegion(node_, ctx, b, want);
    } catch (const std::exception&) {
        return std::nullopt;  // the viewer shows what is wrong with the image
    }
    std::array<double, 4> sum{};
    for (int k = 0; k < 4; ++k) {
        const int c = img.channels().indexOf(kRgba[k]);
        if (c < 0) continue;
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) sum[static_cast<std::size_t>(k)] += double(img.at(c, x, y));
    }
    const double n = double(b.width()) * double(b.height());
    for (double& v : sum) v /= n;
    return sum;
}

void ViewerWidget::pickAt(QPointF a, QPointF b) {
    core::Box2i box;
    if (std::abs(a.x() - b.x()) < 3 && std::abs(a.y() - b.y()) < 3) {  // a click: the pixel under it
        const QPointF p = toImage(b);
        const int x = int(std::floor(p.x())), y = int(std::floor(p.y()));
        box = core::Box2i{x, y, x + 1, y + 1};
    } else {
        box = boxFromWidget(a, b);
    }
    try {
        if (const auto c = pickColor(box)) Q_EMIT colorPicked((*c)[0], (*c)[1], (*c)[2], (*c)[3]);
    } catch (const std::exception&) {
        // a render error: nothing picked
    }
}

bool ViewerWidget::event(QEvent* event) {
    // While a path is edited, its keys (arrows, Delete, Ctrl+A, N) come before window shortcuts
    // (the timeline's Left / Right).
    if (event->type() == QEvent::ShortcutOverride && paths_ && paths_->active()) {
        auto* k = static_cast<QKeyEvent*>(event);
        switch (k->key()) {
        case Qt::Key_Left: case Qt::Key_Right: case Qt::Key_Up: case Qt::Key_Down:
        case Qt::Key_Delete: case Qt::Key_Backspace: case Qt::Key_Escape:
            event->accept();
            return true;
        case Qt::Key_A:
            if (k->modifiers() & Qt::ControlModifier) {
                event->accept();
                return true;
            }
            break;
        case Qt::Key_N:  // a new shape (Ctrl+N stays File > New)
            if (!(k->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
                event->accept();
                return true;
            }
            break;
        default: break;
        }
    }
    return QWidget::event(event);
}

void ViewerWidget::keyPressEvent(QKeyEvent* event) {
    if (picking_ && event->key() == Qt::Key_Escape) {
        setColorPick(false);
        Q_EMIT colorPickEnded();
        return;
    }
    if (paths_ && paths_->key(event)) return;
    const auto mods = event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier);
    if ((event->key() == Qt::Key_Equal || event->key() == Qt::Key_Plus) && (mods & Qt::ControlModifier)) return zoomBy(2.0);
    if (event->key() == Qt::Key_Minus && (mods & Qt::ControlModifier)) return zoomBy(0.5);
    if (event->key() == Qt::Key_R && mods == Qt::AltModifier) return setRoi({});
    if (event->key() == Qt::Key_Q && mods == Qt::NoModifier) return setOverlaysShown(!overlaysShown_);
    if (event->key() == Qt::Key_W && mods == Qt::NoModifier) {
        if (!compareNode()) return;
        return setCompare(isWipe() ? Compare::Off : Compare::Wipe);
    }
    if (event->key() == Qt::Key_F) {
        fit();
        return viewChanged();
    }
    if (event->key() == Qt::Key_H) {  // 1:1, centred
        zoom_ = 1.0;
        userView_ = true;
        fitPending_ = false;
        pan_ = QPointF((width() - box_.width()) / 2.0, (height() - box_.height()) / 2.0);
        return viewChanged();
    }
    QWidget::keyPressEvent(event);
}

void ViewerWidget::resizeEvent(QResizeEvent*) {
    if (canvas_) canvas_->setGeometry(rect());
    if (fitPending_ || !userView_) fit();
    viewChanged();
}

}  // namespace tc::app
