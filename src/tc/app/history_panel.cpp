#include "tc/app/history_panel.h"

#include <QListWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "tc/scene/history.h"

namespace tc::app {

HistoryPanel::HistoryPanel(scene::History& history, QWidget* parent) : QWidget(parent), history_(history) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    list_ = new QListWidget;
    list_->setObjectName("history");
    list_->setSelectionMode(QAbstractItemView::SingleSelection);
    layout->addWidget(list_);
    // On click (after the mouse release: a press to its release is an undo gesture in the app, and
    // undo is refused mid-gesture) or Enter. Later in this turn: goTo rebuilds the list, not from
    // inside its own signal.
    auto go = [this](QListWidgetItem* item) {
        if (filling_ || !item) return;
        const int row = list_->row(item);
        QTimer::singleShot(0, this, [this, row] { goTo(row); });
    };
    connect(list_, &QListWidget::itemClicked, this, go);
    connect(list_, &QListWidget::itemActivated, this, go);
    refresh();
}

void HistoryPanel::refresh() {
    if (moving_) return;  // goTo refreshes once at the end
    filling_ = true;
    list_->clear();
    list_->addItem("(start)");
    for (const std::string& l : history_.undoLabels()) list_->addItem(QString::fromStdString(l));
    const QColor grey = palette().color(QPalette::Disabled, QPalette::Text);
    for (const std::string& l : history_.redoLabels()) {
        auto* item = new QListWidgetItem(QString::fromStdString(l));
        item->setForeground(grey);
        QFont f = item->font();
        f.setItalic(true);
        item->setFont(f);
        list_->addItem(item);
    }
    list_->setCurrentRow(int(history_.undoCount()));
    list_->scrollToItem(list_->currentItem());
    filling_ = false;
}

void HistoryPanel::goTo(int row) {
    if (canMove_ && !canMove_()) return refresh();
    history_.commit();
    const std::size_t want = std::size_t(std::max(0, row));
    // undo()/redo() call the history's onChanged (which refreshes): once, at the end.
    moving_ = true;
    while (history_.undoCount() > want && history_.undo()) {
    }
    while (history_.undoCount() < want && history_.redo()) {
    }
    moving_ = false;
    refresh();
}

}  // namespace tc::app
