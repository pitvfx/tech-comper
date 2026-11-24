#include "tc/app/viewer_widget.h"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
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
    rebuildDisplay();
    update();
}

void ViewerWidget::setExposure(double stops) {
    exposure_ = stops;
    buildLut();
    rebuildDisplay();
    update();
}

void ViewerWidget::setGamma(double gamma) {
    gamma_ = std::max(0.01, gamma);
    buildLut();
    rebuildDisplay();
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
    box_ = {};
    channels_.clear();
    renderMs_ = 0.0;
    if (!node_) {
        message_ = "Select a node to view it.";
    } else {
        const graph::RenderContext ctx{frame_};
        const auto t0 = std::chrono::steady_clock::now();
        try {
            const core::Box2i rod = node_->getRegionOfDefinition(ctx);
            if (rod.empty()) {
                message_ = "Nothing to show: the image is empty.";
                // Say why when the first input is the reason.
                if (node_->inputCount() > 0) {
                    QString label = QString::fromStdString(node_->inputLabel(0));
                    if (label.isEmpty()) label = "1";
                    if (!node_->input(0))
                        message_ = QString("Nothing to show: input '%1' isn't connected.").arg(label);
                    else
                        message_ = QString("Nothing to show: input '%1' (%2) has no image.").arg(label, QString::fromStdString(node_->input(0)->name()));
                }
            } else {
                view_ = evaluator_.view(node_, ctx, rod);
                box_ = rod;
                for (const std::string& c : view_.channels()) channels_ << QString::fromStdString(c);
            }
        } catch (const std::exception& e) {
            message_ = QString("Render failed: %1").arg(e.what());
            view_ = image::TileView();
            box_ = {};
        }
        renderMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (auto* e = dynamic_cast<const nodes::Expression*>(node_); e && !e->ok())
            message_ = "The script has errors (see Properties): it renders black.";
    }
    rebuildDisplay();
    if ((fitPending_ || !userView_) && !box_.empty()) fit();
    update();
    Q_EMIT rendered();
}

void ViewerWidget::rebuildDisplay() {
    if (box_.empty() || view_.channels().empty()) {
        image_ = QImage();
        return;
    }
    const int w = box_.width(), h = box_.height();
    image_ = QImage(w, h, QImage::Format_RGB32);
    // Which channels go to red, green and blue.
    auto index = [&](const char* name) { return view_.channelIndex(name); };
    int ch[3];
    if (channel_ == kRgb) {
        ch[0] = index("rgba.red"), ch[1] = index("rgba.green"), ch[2] = index("rgba.blue");
        if (ch[0] < 0 && ch[1] < 0 && ch[2] < 0) ch[0] = ch[1] = ch[2] = 0;  // no rgb: the first channel as grey
    } else {
        const QString name = channel_ == "R" ? "rgba.red" : channel_ == "G" ? "rgba.green" : channel_ == "B" ? "rgba.blue" : channel_ == "A" ? "rgba.alpha" : channel_;
        ch[0] = ch[1] = ch[2] = view_.channelIndex(name.toStdString());
    }
    const float gain = static_cast<float>(std::exp2(exposure_));
    auto display = [&](float v) -> std::uint32_t {
        const float s = v * gain * 4096.0f;
        if (!(s > 0.0f)) return lut_[0];  // also NaN
        return lut_[s >= 4096.0f ? 4096 : static_cast<std::size_t>(s)];
    };
    // Bands of rows in parallel; along a row, one tile lookup per tile, then plain pointers.
    constexpr int kBand = 16;
    const int bytesPerLine = static_cast<int>(image_.bytesPerLine());
    std::uint8_t* bits = image_.bits();  // detaches once, here, not per thread
    evaluator_.parallelFor((h + kBand - 1) / kBand, [&](int band) {
        for (int r = band * kBand; r < std::min(h, (band + 1) * kBand); ++r) {
            const int y = box_.y2 - 1 - r;  // the top row is the highest y
            auto* line = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::ptrdiff_t>(r) * bytesPerLine);
            for (int x = box_.x1; x < box_.x2;) {
                const int end = std::min(box_.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                const image::TileView::Pixel p = view_.pixel(x, y);
                const float* src[3];
                for (int k = 0; k < 3; ++k) src[k] = ch[k] >= 0 && p.planes ? p.planes[ch[k]] + p.offset : nullptr;
                std::uint32_t* dst = line + (x - box_.x1);
                for (int i = 0; i < end - x; ++i) {
                    const std::uint32_t rv = src[0] ? display(src[0][i]) : lut_[0];
                    const std::uint32_t gv = src[1] ? display(src[1][i]) : lut_[0];
                    const std::uint32_t bv = src[2] ? display(src[2][i]) : lut_[0];
                    dst[i] = 0xff000000u | (rv << 16) | (gv << 8) | bv;
                }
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

QString ViewerWidget::inspect(int x, int y) const {
    QString s = QString("x %1  y %2").arg(x).arg(y);
    if (box_.empty() || !box_.contains(x, y)) return s;
    for (std::size_t c = 0; c < view_.channels().size(); ++c)
        s += QString("   %1 %2").arg(QString::fromStdString(view_.channels()[c])).arg(double(view_.at(int(c), x, y)), 0, 'g', 6);
    return s;
}

void ViewerWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), QColor(24, 24, 26));
    if (!image_.isNull()) {
        const QRectF target(pan_, QSizeF(box_.width() * zoom_, box_.height() * zoom_));
        p.setRenderHint(QPainter::SmoothPixmapTransform, zoom_ < 1.0);
        p.drawImage(target, image_);
        p.setPen(QPen(QColor(120, 120, 130), 1, Qt::DashLine));
        p.setBrush(Qt::NoBrush);
        p.drawRect(target.adjusted(-0.5, -0.5, 0.5, 0.5));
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
    update();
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
        update();
    }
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
    if (event->key() == Qt::Key_F) return fit();
    if (event->key() == Qt::Key_H) {  // 1:1, centred
        zoom_ = 1.0;
        userView_ = true;
        pan_ = QPointF((width() - box_.width()) / 2.0, (height() - box_.height()) / 2.0);
        return update();
    }
    QWidget::keyPressEvent(event);
}

void ViewerWidget::resizeEvent(QResizeEvent*) {
    if (fitPending_ || !userView_) fit();
}

}  // namespace tc::app
