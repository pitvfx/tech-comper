#pragma once

#include <QElapsedTimer>
#include <QTimer>
#include <QWidget>

#include <deque>
#include <vector>

class QCheckBox;
class QDoubleSpinBox;
class QLabel;
class QSpinBox;
class QToolButton;

namespace tc::app {

class TimelineBar;

// The frame range and the playhead, under the viewer: first / last frame, the current frame (a
// spin box named "frame"), a bar to scrub (click or drag; it marks frames the viewer can show
// without rendering), transport buttons (to the first frame, step back, play backwards, play /
// pause, step forward, to the last frame), loop and a target speed.
//
// Playback steps one frame at a time: frameChanged is emitted, the viewer renders it (in the
// background), and once frameShown() says it is on screen the next step is scheduled for 1/fps
// after the previous one began (at once if rendering took longer). So it plays as fast as frames
// render, up to the target, and shows the speed reached. Without setWaitForFrames(true) steps
// follow the clock alone (what a viewer that renders synchronously needs).
class Timeline final : public QWidget {
    Q_OBJECT
public:
    explicit Timeline(QWidget* parent = nullptr);

    int frame() const;
    int first() const;
    int last() const;
    double fps() const;
    bool loops() const;
    // Render the range's frames ahead in the background (the viewer's prefetch); on by default.
    bool prefetches() const;
    void setPrefetch(bool on);
    // 0 = paused, 1 = forward, -1 = backwards.
    int direction() const { return direction_; }
    bool isPlaying() const { return direction_ != 0; }
    // The speed playback reached over the last frames (0 when paused).
    double measuredFps() const { return measuredFps_; }

    void setFrame(int frame);
    // first <= last (swapped otherwise); the current frame stays as it is.
    void setRange(int first, int last);
    void setFps(double fps);
    void setLoop(bool loop);
    // Frames the viewer has ready (marked on the bar).
    void setCachedFrames(std::vector<int> frames);

    void play(int direction);  // 1 forward, -1 backwards
    void pause();
    void togglePlay();  // pause, or play forward
    void stepForward();
    void stepBackward();
    void toFirst();
    void toLast();

    // One playback step now (what the timer does), for tests: false when playback stops here.
    bool advance();
    // Each step waits for frameShown() before the next is scheduled.
    void setWaitForFrames(bool wait) { waitForFrames_ = wait; }
    // The frame of the last step is on screen (the viewer's rendered()).
    void frameShown();

Q_SIGNALS:
    void frameChanged(int frame);
    // Playback started or stopped.
    void playingChanged(bool playing);
    // The range, speed or loop setting changed (the scene is modified).
    void settingsChanged();
    void prefetchToggled(bool on);

private:
    void scheduleNext();
    void updateButtons();

    QSpinBox* first_;
    QSpinBox* last_;
    QSpinBox* frame_;
    TimelineBar* bar_;
    QToolButton* play_;
    QToolButton* back_;
    QCheckBox* loop_;
    QCheckBox* prefetch_;
    QDoubleSpinBox* fps_;
    QLabel* measured_;
    QTimer timer_;
    QElapsedTimer clock_;
    double nextDue_ = 0.0;  // ns on clock_: when the next step is due (start + k / fps)
    bool waitForFrames_ = false;
    bool awaiting_ = false;  // a step's frame isn't shown yet
    std::deque<qint64> stepTimes_;  // ns, for the measured speed
    int direction_ = 0;
    double measuredFps_ = 0.0;
};

}  // namespace tc::app
