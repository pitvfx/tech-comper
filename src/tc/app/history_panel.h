#pragma once

#include <QWidget>

#include <functional>

class QListWidget;

namespace tc::scene {
class History;
}

namespace tc::app {

// The Undo History dock: the start, every undo step (oldest first), then the steps that can be
// redone (greyed). The current state is the selected row; clicking another row undoes or redoes
// up to it. refresh() after every change of the history (MainWindow calls it from
// History::setOnChanged).
class HistoryPanel final : public QWidget {
    Q_OBJECT
public:
    explicit HistoryPanel(scene::History& history, QWidget* parent = nullptr);

    void refresh();
    // Undoes or redoes until `row` (0: the start) is the current state.
    void goTo(int row);
    QListWidget* list() const { return list_; }
    // Asked before moving through the history (false: refused, e.g. in the middle of a drag).
    void setCanMove(std::function<bool()> canMove) { canMove_ = std::move(canMove); }

private:
    scene::History& history_;
    QListWidget* list_;
    std::function<bool()> canMove_;
    bool filling_ = false;
    bool moving_ = false;
};

}  // namespace tc::app
