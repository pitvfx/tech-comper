#include "tc/app/flow_layout.h"

#include <QWidget>

#include <algorithm>
#include <vector>

namespace tc::app {

FlowLayout::FlowLayout(QWidget* parent, int hSpacing, int vSpacing) : QLayout(parent), hSpacing_(hSpacing), vSpacing_(vSpacing) {
    setContentsMargins(0, 0, 0, 0);
}

FlowLayout::~FlowLayout() {
    while (QLayoutItem* item = takeAt(0)) delete item;
}

void FlowLayout::addItem(QLayoutItem* item) { items_.append(item); }

QLayoutItem* FlowLayout::itemAt(int index) const { return index >= 0 && index < items_.size() ? items_[index] : nullptr; }

QLayoutItem* FlowLayout::takeAt(int index) { return index >= 0 && index < items_.size() ? items_.takeAt(index) : nullptr; }

int FlowLayout::heightForWidth(int width) const { return place(QRect(0, 0, width, 0), false); }

QSize FlowLayout::minimumSize() const {
    // The widest item: everything else wraps.
    QSize size;
    for (QLayoutItem* item : items_)
        if (!item->isEmpty()) size = size.expandedTo(item->minimumSize());
    const QMargins m = contentsMargins();
    return size + QSize(m.left() + m.right(), m.top() + m.bottom());
}

QSize FlowLayout::sizeHint() const {
    // All on one line.
    int w = 0, h = 0, n = 0;
    for (QLayoutItem* item : items_) {
        if (item->isEmpty()) continue;
        const QSize s = item->sizeHint();
        w += s.width() + (n++ ? hSpacing_ : 0);
        h = std::max(h, s.height());
    }
    const QMargins m = contentsMargins();
    return QSize(w + m.left() + m.right(), h + m.top() + m.bottom());
}

void FlowLayout::setGeometry(const QRect& rect) {
    QLayout::setGeometry(rect);
    place(rect, true);
}

int FlowLayout::place(const QRect& rect, bool apply) const {
    const QRect area = rect.marginsRemoved(contentsMargins());
    struct Placed {
        QLayoutItem* item;
        int index;
        QSize size;
    };
    std::vector<Placed> line;
    int y = area.y();
    auto flush = [&] {
        if (line.empty()) return;
        int used = 0, height = 0;
        for (const Placed& p : line) {
            used += p.size.width();
            height = std::max(height, p.size.height());
        }
        used += hSpacing_ * int(line.size() - 1);
        const int spare = std::max(0, area.width() - used);
        const bool stretched = std::any_of(line.begin(), line.end(), [&](const Placed& p) { return p.index == stretch_; });
        int x = area.x() + (centered_ && !stretched ? spare / 2 : 0);
        if (apply)
            for (const Placed& p : line) {
                const int w = p.size.width() + (p.index == stretch_ ? spare : 0);
                p.item->setGeometry(QRect(x, y + (height - p.size.height()) / 2, w, p.size.height()));
                x += w + hSpacing_;
            }
        y += height + vSpacing_;
        line.clear();
    };
    int lineWidth = 0;
    for (int i = 0; i < items_.size(); ++i) {
        QLayoutItem* item = items_[i];
        if (item->isEmpty()) continue;
        QSize s = item->sizeHint().expandedTo(item->minimumSize());
        if (i == stretch_) s.setWidth(item->minimumSize().width());  // it takes what its line leaves
        s.setWidth(std::min(s.width(), area.width()));
        const int needed = line.empty() ? s.width() : lineWidth + hSpacing_ + s.width();
        if (!line.empty() && needed > area.width()) {
            flush();
            lineWidth = 0;
        }
        lineWidth = line.empty() ? s.width() : lineWidth + hSpacing_ + s.width();
        line.push_back({item, i, s});
    }
    flush();
    const QMargins m = contentsMargins();
    return std::max(0, y - vSpacing_ - area.y()) + m.top() + m.bottom();
}

}  // namespace tc::app
