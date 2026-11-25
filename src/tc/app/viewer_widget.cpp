#include "tc/app/viewer_widget.h"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>

#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

namespace tc::app {

namespace {

double srgb(double v) { return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055; }

}  // namespace

ViewerWidget::ViewerWidget(render::Evaluator& evaluator, QWidget* parent) : QWidget(parent), evaluator_(evaluator) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(200, 120);
    buildLut();
}

void ViewerWidget::setNode(graph::Node* node) {
    if (node == node_) return;
    const bool first = node_ == nullptr;
    node_ = node;
    if (first) fitPending_ = true;
    refresh();
}

void ViewerWidget::setFrame(double frame) {
    frame_ = frame;
    refresh();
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

void ViewerWidget::redisplay() {
    // A cached image has no pixel values to convert again: look up or render the new look.
    if (fromCache_) return renderVisible();
    rebuildDisplay();
    if (rendered_ && node_) {
        try {
            shownKey_ = cacheKey(frame_, step_, shown_);
            storeInCache();
        } catch (const std::exception&) {
            shownKey_ = 0;
        }
    }
    update();
}

void ViewerWidget::buildLut() {
    for (std::size_t i = 0; i < lut_.size(); ++i) {
        const double v = std::pow(double(i) / 4096.0, 1.0 / gamma_);
        lut_[i] = static_cast<std::uint8_t>(std::clamp(std::lround(srgb(v) * 255.0), 0L, 255L));
    }
}

void ViewerWidget::refresh() {
    message_.clear();
    view_ = image::TileView();
    samples_ = image::ImageBuffer();
    box_ = shown_ = sampleBox_ = {};
    rendered_ = false;
    channels_.clear();
    renderMs_ = 0.0;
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
    if ((fitPending_ || !userView_) && !box_.empty()) fit();
    renderVisible();
}

int ViewerWidget::wantedStep() const {
    const double screen = zoom_ * devicePixelRatioF();  // screen pixels per image pixel
    int s = 1;
    while (s < 64 && 2.0 * s * screen <= 1.0) s *= 2;
    return s;
}

core::Box2i ViewerWidget::visibleBox() const {
    const QPointF a = toImage(QPointF(0, height())), b = toImage(QPointF(width(), 0));  // bottom-left, top-right
    const core::Box2i v{int(std::floor(a.x())), int(std::floor(a.y())), int(std::ceil(b.x())), int(std::ceil(b.y()))};
    return v.intersect(box_);
}

core::Hash ViewerWidget::cacheKey(double frame, int step, const core::Box2i& region) const {
    core::Hasher h;
    h.add(evaluator_.nodeHash(*node_, graph::RenderContext{frame}));
    h.add(step).add(region).add(channel_.toStdString()).add(exposure_).add(gamma_);
    return h.value();
}

void ViewerWidget::storeInCache() {
    if (!rendered_ || image_.isNull() || shownKey_ == 0) return;
    if (auto it = cache_.find(shownKey_); it != cache_.end()) {
        cacheBytes_ -= std::size_t(it->second.image.sizeInBytes());
        lru_.erase(it->second.lru);
        cache_.erase(it);
    }
    lru_.push_front(shownKey_);
    cache_[shownKey_] = CacheEntry{image_, channels_, shown_, sampleBox_, step_, lru_.begin()};
    cacheBytes_ += std::size_t(image_.sizeInBytes());
    while (cacheBytes_ > kCacheBytes && lru_.size() > 1) {
        auto old = cache_.find(lru_.back());
        cacheBytes_ -= std::size_t(old->second.image.sizeInBytes());
        cache_.erase(old);
        lru_.pop_back();
    }
}

void ViewerWidget::clearCache() {
    cache_.clear();
    lru_.clear();
    cacheBytes_ = 0;
}

std::vector<int> ViewerWidget::cachedFrames(int first, int last) const {
    std::vector<int> out;
    if (!node_ || !rendered_ || cache_.empty() || last - first > 5000) return out;
    try {
        for (int f = first; f <= last; ++f)
            if (cache_.count(cacheKey(f, step_, shown_))) out.push_back(f);
    } catch (const std::exception&) {
        out.clear();
    }
    return out;
}

void ViewerWidget::renderVisible(bool force) {
    renderPending_ = false;
    view_ = image::TileView();
    samples_ = image::ImageBuffer();
    shown_ = sampleBox_ = {};
    rendered_ = false;
    fromCache_ = false;
    shownKey_ = 0;
    channels_.clear();
    if (node_ && !box_.empty()) {  // refresh()'s messages come with an empty box
        message_.clear();
        const graph::RenderContext ctx{frame_};
        const int step = wantedStep();
        // The visible part. Zoomed out, plus a quarter of the view on each side, so small pans only
        // redraw (samples aren't cached); at step 1 a pan views cached tiles, so no margin is needed.
        const double m = step > 1 ? 0.25 : 0.0;
        const QPointF a = toImage(QPointF(-m * width(), (1 + m) * height())), b = toImage(QPointF((1 + m) * width(), -m * height()));
        const core::Box2i want = core::Box2i{int(std::floor(a.x())), int(std::floor(a.y())), int(std::ceil(b.x())), int(std::ceil(b.y()))}.intersect(box_);
        const auto t0 = std::chrono::steady_clock::now();
        try {
            if (!want.empty()) shownKey_ = cacheKey(frame_, step, want);
            if (auto it = cache_.find(shownKey_); !force && shownKey_ != 0 && it != cache_.end()) {
                const CacheEntry& c = it->second;
                lru_.splice(lru_.begin(), lru_, c.lru);
                image_ = c.image;
                channels_ = c.channels;
                shown_ = c.shown;
                sampleBox_ = c.sampleBox;
                step_ = c.step;
                rendered_ = fromCache_ = true;
                renderMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (auto* e = dynamic_cast<const nodes::Expression*>(node_); e && !e->ok())
                    message_ = "The script has errors (see Properties): it renders black.";
                update();
                Q_EMIT rendered();
                return;
            }
            if (!want.empty()) {
                if (step == 1) {
                    view_ = evaluator_.view(node_, ctx, want);
                    for (const std::string& c : view_.channels()) channels_ << QString::fromStdString(c);
                } else {
                    samples_ = evaluator_.sampled(node_, ctx, want, step);
                    for (const std::string& c : samples_.channels()) channels_ << QString::fromStdString(c);
                }
                shown_ = want;
                sampleBox_ = render::Evaluator::sampleBox(want, step);
                step_ = step;
                rendered_ = true;
            }
        } catch (const std::exception& e) {
            message_ = QString("Render failed: %1").arg(e.what());
            view_ = image::TileView();
            samples_ = image::ImageBuffer();
            shown_ = sampleBox_ = {};
            rendered_ = false;
            shownKey_ = 0;
        }
        renderMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (auto* e = dynamic_cast<const nodes::Expression*>(node_); e && !e->ok())
            message_ = "The script has errors (see Properties): it renders black.";
    }
    rebuildDisplay();
    storeInCache();
    update();
    Q_EMIT rendered();
}

void ViewerWidget::viewChanged() {
    update();
    if (!node_ || box_.empty() || renderPending_) return;
    const core::Box2i vis = visibleBox();
    if (rendered_ && wantedStep() == step_ && (vis.empty() || shown_.intersect(vis) == vis)) return;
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

float ViewerWidget::value(int c, int i, int j) const {
    if (step_ == 1) return view_.at(c, i, j);
    return samples_.bounds().contains(i, j) ? samples_.at(c, i, j) : 0.0f;
}

void ViewerWidget::rebuildDisplay() {
    const int nch = step_ == 1 ? int(view_.channels().size()) : samples_.channelCount();
    if (!rendered_ || sampleBox_.empty() || nch == 0) {
        image_ = QImage();
        return;
    }
    const image::ChannelSet& names = step_ == 1 ? view_.channels() : samples_.channels();
    const int w = sampleBox_.width(), h = sampleBox_.height();
    image_ = QImage(w, h, QImage::Format_RGB32);
    // Which channels go to red, green and blue.
    auto index = [&](const std::string& name) { return names.indexOf(name); };
    int ch[3];
    if (channel_ == kRgb) {
        ch[0] = index("rgba.red"), ch[1] = index("rgba.green"), ch[2] = index("rgba.blue");
        if (ch[0] < 0 && ch[1] < 0 && ch[2] < 0) ch[0] = ch[1] = ch[2] = 0;  // no rgb: the first channel as grey
    } else {
        const QString name = channel_ == "R" ? "rgba.red" : channel_ == "G" ? "rgba.green" : channel_ == "B" ? "rgba.blue" : channel_ == "A" ? "rgba.alpha" : channel_;
        ch[0] = ch[1] = ch[2] = index(name.toStdString());
    }
    const float gain = static_cast<float>(std::exp2(exposure_));
    auto display = [&](float v) -> std::uint32_t {
        const float s = v * gain * 4096.0f;
        if (!(s > 0.0f)) return lut_[0];  // also NaN
        return lut_[s >= 4096.0f ? 4096 : static_cast<std::size_t>(s)];
    };
    auto pack = [&](const float* const src[3], int i) {
        const std::uint32_t rv = src[0] ? display(src[0][i]) : lut_[0];
        const std::uint32_t gv = src[1] ? display(src[1][i]) : lut_[0];
        const std::uint32_t bv = src[2] ? display(src[2][i]) : lut_[0];
        return 0xff000000u | (rv << 16) | (gv << 8) | bv;
    };
    // Bands of rows in parallel; along a row, one tile lookup per tile, then plain pointers.
    constexpr int kBand = 16;
    const int bytesPerLine = static_cast<int>(image_.bytesPerLine());
    std::uint8_t* bits = image_.bits();  // detaches once, here, not per thread
    const core::Box2i sb = sampleBox_;
    evaluator_.parallelFor((h + kBand - 1) / kBand, [&](int band) {
        for (int r = band * kBand; r < std::min(h, (band + 1) * kBand); ++r) {
            const int y = sb.y2 - 1 - r;  // the top row is the highest y
            auto* line = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::ptrdiff_t>(r) * bytesPerLine);
            if (step_ > 1) {
                const float* src[3];
                for (int k = 0; k < 3; ++k) src[k] = ch[k] >= 0 ? samples_.row(ch[k], y) + (sb.x1 - samples_.bounds().x1) : nullptr;
                for (int i = 0; i < w; ++i) line[i] = pack(src, i);
                continue;
            }
            for (int x = sb.x1; x < sb.x2;) {
                const int end = std::min(sb.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                const image::TileView::Pixel p = view_.pixel(x, y);
                const float* src[3];
                for (int k = 0; k < 3; ++k) src[k] = ch[k] >= 0 && p.planes ? p.planes[ch[k]] + p.offset : nullptr;
                std::uint32_t* dst = line + (x - sb.x1);
                for (int i = 0; i < end - x; ++i) dst[i] = pack(src, i);
                x = end;
            }
        }
    });
}

void ViewerWidget::fit() {
    fitPending_ = false;
    userView_ = false;
    if (box_.empty() || width() <= 0 || height() <= 0) {
        fitPending_ = true;
        return;
    }
    zoom_ = 0.95 * std::min(double(width()) / box_.width(), double(height()) / box_.height());
    pan_ = QPointF((width() - box_.width() * zoom_) / 2, (height() - box_.height() * zoom_) / 2);
    update();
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
    const image::ChannelSet& names = step_ == 1 ? view_.channels() : samples_.channels();
    for (std::size_t c = 0; c < names.size(); ++c)
        s += QString("   %1 %2").arg(QString::fromStdString(names[c])).arg(double(value(int(c), p.x(), p.y())), 0, 'g', 6);
    if (step_ > 1) s += QString("   (1:%1)").arg(step_);
    return s;
}

void ViewerWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), QColor(24, 24, 26));
    if (!box_.empty()) {
        const QRectF rod(toWidget(QPointF(box_.x1, box_.y2)), toWidget(QPointF(box_.x2, box_.y1)));
        if (!image_.isNull()) {
            // Sample blocks centred on their pixels, clipped to the RoD.
            const double o = 0.5 - step_ / 2.0;
            const QRectF target(toWidget(QPointF(sampleBox_.x1 * step_ + o, sampleBox_.y2 * step_ + o)),
                                toWidget(QPointF(sampleBox_.x2 * step_ + o, sampleBox_.y1 * step_ + o)));
            p.save();
            p.setClipRect(rod);
            // Zoomed out the blocks are exact samples: no smoothing. Between 1:2 and 1:1, smooth as before.
            p.setRenderHint(QPainter::SmoothPixmapTransform, step_ == 1 && zoom_ < 1.0);
            p.drawImage(target, image_);
            p.restore();
        }
        p.setPen(QPen(QColor(120, 120, 130), 1, Qt::DashLine));
        p.setBrush(Qt::NoBrush);
        p.drawRect(rod.adjusted(-0.5, -0.5, 0.5, 0.5));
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
    }
}

void ViewerWidget::mouseMoveEvent(QMouseEvent* event) {
    if (panning_) {
        pan_ += event->pos() - lastMouse_;
        lastMouse_ = event->pos();
        viewChanged();
    }
    if (fromCache_ && !playing_) renderVisible(true);  // the inspector needs the values
    const QPointF at = toImage(event->position());
    Q_EMIT hovered(inspect(int(std::floor(at.x())), int(std::floor(at.y()))));
}

void ViewerWidget::mouseReleaseEvent(QMouseEvent*) {
    if (panning_) {
        panning_ = false;
        unsetCursor();
    }
}

void ViewerWidget::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_F) {
        fit();
        return viewChanged();
    }
    if (event->key() == Qt::Key_H) {  // 1:1, centred
        zoom_ = 1.0;
        userView_ = true;
        pan_ = QPointF((width() - box_.width()) / 2.0, (height() - box_.height()) / 2.0);
        return viewChanged();
    }
    QWidget::keyPressEvent(event);
}

void ViewerWidget::resizeEvent(QResizeEvent*) {
    if (fitPending_ || !userView_) fit();
    viewChanged();
}

}  // namespace tc::app
