#include "tc/app/timeline.h"

#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QToolButton>
#include <QVBoxLayout>

#include <initializer_list>

#include "tc/app/flow_layout.h"

#include <algorithm>
#include <cmath>

namespace tc::app {

// The scrub bar: frame ticks, the cached frames as a line along the bottom, the playhead.
class TimelineBar final : public QWidget {
public:
    explicit TimelineBar(Timeline* timeline) : QWidget(timeline), t_(timeline) {
        setMinimumHeight(30);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setCursor(Qt::PointingHandCursor);
    }
    void setCached(std::vector<int> frames) {
        cached_ = std::move(frames);
        update();
    }

protected:
    double xOf(double f) const {
        const int n = std::max(1, t_->last() - t_->first() + 1);
        return 8.0 + (f - t_->first() + 0.5) * (width() - 16.0) / n;
    }
    int frameAt(double x) const {
        const int n = std::max(1, t_->last() - t_->first() + 1);
        const int f = t_->first() + int(std::floor((x - 8.0) * n / std::max(1.0, width() - 16.0)));
        return std::clamp(f, t_->first(), t_->last());
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(rect(), QColor(30, 31, 34));
        const int first = t_->first(), last = t_->last(), n = last - first + 1;
        // Ticks: a label every `every` frames, spaced at least ~50 px.
        const double px = (width() - 16.0) / std::max(1, n);
        int every = 1;
        for (int s : {1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 5000, 10000})
            if ((every = s) * px >= 50.0) break;
        p.setPen(QColor(90, 92, 100));
        const int startTick = int(std::ceil(double(first) / every)) * every;
        for (int f = startTick; f <= last; f += every) {
            const double x = xOf(f);
            p.drawLine(QPointF(x, 2), QPointF(x, 9));
            const QString label = QString::number(f);
            if (x + 3 + p.fontMetrics().horizontalAdvance(label) < width()) p.drawText(QPointF(x + 3, 13), label);
        }
        // Cached frames: a green line along the bottom.
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(90, 170, 100));
        for (int f : cached_)
            if (f >= first && f <= last) p.drawRect(QRectF(xOf(f) - px / 2, height() - 4, std::max(1.0, px), 3));
        // The playhead.
        const double x = xOf(t_->frame());
        p.setPen(QPen(QColor(240, 160, 60), 2));
        p.drawLine(QPointF(x, 0), QPointF(x, height()));
        p.setPen(QColor(240, 160, 60));
        p.drawText(QPointF(x + 4, height() - 7), QString::number(t_->frame()));
    }
    void mousePressEvent(QMouseEvent* e) override { scrub(e); }
    void mouseMoveEvent(QMouseEvent* e) override {
        if (e->buttons() & Qt::LeftButton) scrub(e);
    }

private:
    void scrub(QMouseEvent* e) {
        if (!(e->buttons() & Qt::LeftButton)) return;
        t_->pause();
        t_->setFrame(frameAt(e->position().x()));
    }

    Timeline* t_;
    std::vector<int> cached_;
};

namespace {
QToolButton* button(const QString& text, const QString& tip) {
    auto* b = new QToolButton;
    b->setText(text);
    b->setToolTip(tip);
    b->setAutoRaise(true);
    return b;
}
}  // namespace

Timeline::Timeline(QWidget* parent) : QWidget(parent) {
    // Two rows: the bar across the full width between the range fields, then the transport.
    auto* rows = new QVBoxLayout(this);
    rows->setContentsMargins(6, 2, 6, 2);
    rows->setSpacing(2);
    auto* top = new QHBoxLayout;
    // The transport wraps onto more lines when narrow (a centred FlowLayout of groups), so the
    // timeline doesn't set the window's minimum width.
    auto* rowHost = new QWidget;
    auto* row = new FlowLayout(rowHost, 8, 2);
    row->setCentered(true);
    rows->addLayout(top);
    rows->addWidget(rowHost);
    auto group = [row](std::initializer_list<QWidget*> widgets) {
        auto* w = new QWidget;
        auto* l = new QHBoxLayout(w);
        l->setContentsMargins(0, 0, 0, 0);
        l->setSpacing(4);
        for (QWidget* x : widgets) l->addWidget(x);
        row->addWidget(w);
    };
    first_ = new QSpinBox;
    last_ = new QSpinBox;
    frame_ = new QSpinBox;
    frame_->setObjectName("frame");
    first_->setObjectName("first");
    last_->setObjectName("last");
    for (QSpinBox* s : {first_, last_, frame_}) {
        s->setRange(-100000, 100000);
        s->setKeyboardTracking(false);  // typing "120" goes to 120, not 1, 12, 120
    }
    first_->setValue(1);
    last_->setValue(100);
    frame_->setValue(1);
    first_->setToolTip("First frame");
    last_->setToolTip("Last frame");
    frame_->setToolTip("Current frame");
    bar_ = new TimelineBar(this);
    auto* toFirst = button("|<", "First frame (Home)");
    auto* stepBack = button("<|", "Previous frame (Left)");
    back_ = button("<", "Play backwards");
    play_ = button(">", "Play / pause (Space)");
    auto* stepFwd = button("|>", "Next frame (Right)");
    auto* toLast = button(">|", "Last frame (End)");
    loop_ = new QCheckBox("Loop");
    loop_->setChecked(true);
    prefetch_ = new QCheckBox("Prefetch");
    prefetch_->setChecked(true);
    prefetch_->setToolTip("Render the range's frames ahead in the background, so they play from the cache");
    fps_ = new QDoubleSpinBox;
    fps_->setRange(1.0, 120.0);
    fps_->setDecimals(2);
    fps_->setValue(24.0);
    fps_->setSuffix(" fps");
    fps_->setToolTip("Target playback speed");
    measured_ = new QLabel;
    measured_->setMinimumWidth(70);
    measured_->setToolTip("Speed reached: frames render on the UI thread, so heavy scripts play slower");

    top->addWidget(first_);
    top->addWidget(bar_, 1);
    top->addWidget(last_);
    group({new QLabel("Frame"), frame_});
    group({toFirst, stepBack, back_, play_, stepFwd, toLast});
    group({loop_, prefetch_, fps_, measured_});

    connect(frame_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int f) {
        bar_->update();
        Q_EMIT frameChanged(f);
    });
    auto rangeEdited = [this] {
        if (first_->value() > last_->value()) setRange(first_->value(), last_->value());  // swaps
        bar_->update();
        Q_EMIT settingsChanged();
    };
    connect(first_, qOverload<int>(&QSpinBox::valueChanged), this, rangeEdited);
    connect(last_, qOverload<int>(&QSpinBox::valueChanged), this, rangeEdited);
    connect(fps_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, &Timeline::settingsChanged);
    connect(loop_, &QCheckBox::toggled, this, &Timeline::settingsChanged);
    connect(prefetch_, &QCheckBox::toggled, this, &Timeline::prefetchToggled);
    connect(toFirst, &QToolButton::clicked, this, &Timeline::toFirst);
    connect(toLast, &QToolButton::clicked, this, &Timeline::toLast);
    connect(stepBack, &QToolButton::clicked, this, &Timeline::stepBackward);
    connect(stepFwd, &QToolButton::clicked, this, &Timeline::stepForward);
    connect(play_, &QToolButton::clicked, this, [this] { direction_ == 1 ? pause() : play(1); });
    connect(back_, &QToolButton::clicked, this, [this] { direction_ == -1 ? pause() : play(-1); });

    timer_.setSingleShot(true);
    timer_.setTimerType(Qt::PreciseTimer);
    connect(&timer_, &QTimer::timeout, this, [this] {
        // A frame shown during advance() (the display cache) cleared awaiting_ already.
        if (advance() && !awaiting_) scheduleNext();
    });
    clock_.start();
    updateButtons();
}

int Timeline::frame() const { return frame_->value(); }
int Timeline::first() const { return first_->value(); }
int Timeline::last() const { return last_->value(); }
double Timeline::fps() const { return fps_->value(); }
bool Timeline::loops() const { return loop_->isChecked(); }
bool Timeline::prefetches() const { return prefetch_->isChecked(); }
void Timeline::setPrefetch(bool on) { prefetch_->setChecked(on); }

void Timeline::setFrame(int frame) { frame_->setValue(frame); }

void Timeline::setRange(int first, int last) {
    if (first > last) std::swap(first, last);
    {
        const QSignalBlocker a(first_), b(last_);
        first_->setValue(first);
        last_->setValue(last);
    }
    bar_->update();
    Q_EMIT settingsChanged();
}

void Timeline::setFps(double fps) { fps_->setValue(fps); }
void Timeline::setLoop(bool loop) { loop_->setChecked(loop); }
void Timeline::setCachedFrames(std::vector<int> frames) { bar_->setCached(std::move(frames)); }

void Timeline::play(int direction) {
    if (direction == 0) return pause();
    const bool was = isPlaying();
    direction_ = direction > 0 ? 1 : -1;
    stepTimes_.clear();
    measuredFps_ = 0.0;
    nextDue_ = double(clock_.nsecsElapsed());
    updateButtons();
    if (!was) Q_EMIT playingChanged(true);
    timer_.start(0);
}

void Timeline::pause() {
    timer_.stop();
    awaiting_ = false;
    if (!isPlaying()) return;
    direction_ = 0;
    measuredFps_ = 0.0;
    measured_->clear();
    updateButtons();
    Q_EMIT playingChanged(false);
}

void Timeline::togglePlay() { isPlaying() ? pause() : play(1); }

void Timeline::stepForward() {
    pause();
    setFrame(frame() >= last() ? (loops() ? first() : last()) : frame() + 1);
}

void Timeline::stepBackward() {
    pause();
    setFrame(frame() <= first() ? (loops() ? last() : first()) : frame() - 1);
}

void Timeline::toFirst() {
    pause();
    setFrame(first());
}

void Timeline::toLast() {
    pause();
    setFrame(last());
}

bool Timeline::advance() {
    if (!isPlaying()) return false;
    int next = frame() + direction_;
    if (frame() < first() || frame() > last()) {
        next = direction_ > 0 ? first() : last();  // outside the range: start it
    } else if (next > last() || next < first()) {
        if (!loops()) {
            setFrame(direction_ > 0 ? last() : first());
            pause();
            return false;
        }
        next = direction_ > 0 ? first() : last();
    }
    // Steps are due at start + k / fps (in ns), so neither rounding to whole ms nor a late timer
    // adds up. A step more than a frame late (rendering took longer) starts the count again,
    // so a slow frame isn't followed by a burst.
    const double period = 1e9 / fps();
    const double nowNs = double(clock_.nsecsElapsed());
    if (nowNs - nextDue_ > period) nextDue_ = nowNs;
    nextDue_ += period;
    awaiting_ = waitForFrames_ && next != frame();  // the same frame emits nothing, so nothing renders
    setFrame(next);  // the viewer renders it; frameShown() when it is on screen
    // The speed reached: frames per second over the last second or so.
    const qint64 now = clock_.nsecsElapsed();
    stepTimes_.push_back(now);
    while (stepTimes_.size() > 2 && now - stepTimes_.front() > 1000000000) stepTimes_.pop_front();
    if (stepTimes_.size() >= 2) {
        measuredFps_ = 1e9 * double(stepTimes_.size() - 1) / double(std::max<qint64>(1, stepTimes_.back() - stepTimes_.front()));
        measured_->setText(QString("%1 fps").arg(measuredFps_, 0, 'f', 1));
        measured_->setStyleSheet(measuredFps_ < fps() * 0.95 ? "color: rgb(230, 190, 90);" : "");
    }
    return isPlaying();
}

void Timeline::frameShown() {
    if (!awaiting_) return;
    awaiting_ = false;
    if (isPlaying()) scheduleNext();
}

void Timeline::scheduleNext() {
    // When the next step is due (advance() set it); at once if rendering already took longer.
    const double remaining = (nextDue_ - double(clock_.nsecsElapsed())) / 1e6;
    timer_.start(int(std::max(0.0, std::round(remaining))));
}

void Timeline::updateButtons() {
    play_->setText(direction_ == 1 ? "||" : ">");
    back_->setText(direction_ == -1 ? "||" : "<");
}

}  // namespace tc::app
