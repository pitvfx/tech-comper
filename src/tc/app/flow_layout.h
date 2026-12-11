#pragma once

#include <QLayout>
#include <QList>

namespace tc::app {

// A layout that places its items left to right and wraps onto more lines when the width runs out
// (heightForWidth), so a toolbar needs only its widest item's width. Items keep their size hints;
// one item may stretch to fill the rest of its line (setStretchItem). Lines can be centred.
class FlowLayout final : public QLayout {
public:
    explicit FlowLayout(QWidget* parent = nullptr, int hSpacing = 6, int vSpacing = 4);
    ~FlowLayout() override;

    void addItem(QLayoutItem* item) override;
    int count() const override { return int(items_.size()); }
    QLayoutItem* itemAt(int index) const override;
    QLayoutItem* takeAt(int index) override;
    Qt::Orientations expandingDirections() const override { return {}; }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override;
    QSize minimumSize() const override;
    QSize sizeHint() const override;
    void setGeometry(const QRect& rect) override;

    // The item that takes the rest of its line (e.g. a status label); -1: none.
    void setStretchItem(int index) { stretch_ = index; }
    // Centre each line instead of starting it at the left.
    void setCentered(bool on) { centered_ = on; }

private:
    int place(const QRect& rect, bool apply) const;

    QList<QLayoutItem*> items_;
    int hSpacing_;
    int vSpacing_;
    int stretch_ = -1;
    bool centered_ = false;
};

}  // namespace tc::app
