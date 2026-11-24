#include "tc/app/properties_panel.h"

#include <QFileDialog>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QShortcut>
#include <QScrollArea>
#include <QStackedWidget>
#include <QTextBlock>
#include <QVBoxLayout>

#include "tc/app/knobs_widget.h"
#include "tc/nodes/expression.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#endif

namespace tc::app {

namespace {
enum Page { kNothing = 0, kExpression = 1, kRead = 2, kOther = 3 };
}

PropertiesPanel::PropertiesPanel(graph::Graph& graph, QWidget* parent) : QWidget(parent), graph_(graph) {
    auto* layout = new QVBoxLayout(this);
    auto* head = new QFormLayout;
    type_ = new QLabel;
    name_ = new QLineEdit;
    head->addRow("Node", type_);
    head->addRow("Name", name_);
    layout->addLayout(head);
    connect(name_, &QLineEdit::editingFinished, this, &PropertiesPanel::rename);

    stack_ = new QStackedWidget;
    layout->addWidget(stack_, 1);
    auto* nothing = new QLabel("Select a node.");
    nothing->setAlignment(Qt::AlignCenter);
    stack_->addWidget(nothing);

    // Expression: its knobs (scrolling), then the script and the compiler's messages.
    auto* exprPage = new QWidget;
    auto* el = new QVBoxLayout(exprPage);
    el->setContentsMargins(0, 0, 0, 0);
    knobs_ = new KnobsWidget;
    auto* knobScroll = new QScrollArea;
    knobScroll->setWidget(knobs_);
    knobScroll->setWidgetResizable(true);
    knobScroll->setFrameShape(QFrame::NoFrame);
    el->addWidget(knobScroll, 2);
    script_ = new QPlainTextEdit;
    script_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    script_->setLineWrapMode(QPlainTextEdit::NoWrap);
    script_->setTabStopDistance(4 * script_->fontMetrics().horizontalAdvance(' '));
    el->addWidget(script_, 3);
    auto* row = new QHBoxLayout;
    row->addWidget(new QLabel("Ctrl+Enter applies"));
    row->addStretch();
    apply_ = new QPushButton("Apply");
    row->addWidget(apply_);
    el->addLayout(row);
    diags_ = new QListWidget;
    el->addWidget(diags_, 1);
    stack_->addWidget(exprPage);
    connect(apply_, &QPushButton::clicked, this, &PropertiesPanel::applyScript);
    auto* shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Return), script_);
    shortcut->setContext(Qt::WidgetShortcut);
    connect(shortcut, &QShortcut::activated, this, &PropertiesPanel::applyScript);
    connect(diags_, &QListWidget::itemActivated, this, &PropertiesPanel::jumpTo);
    connect(diags_, &QListWidget::itemClicked, this, &PropertiesPanel::jumpTo);

    // Read
    auto* readPage = new QWidget;
    auto* rl = new QVBoxLayout(readPage);
    rl->setContentsMargins(0, 0, 0, 0);
    auto* pathRow = new QHBoxLayout;
    path_ = new QLineEdit;
    path_->setPlaceholderText("/shots/plate.####.exr");
    pathRow->addWidget(path_, 1);
    auto* browse = new QPushButton("...");
    pathRow->addWidget(browse);
    rl->addLayout(pathRow);
    readInfo_ = new QLabel;
    readInfo_->setWordWrap(true);
    readInfo_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    readInfo_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    rl->addWidget(readInfo_, 1);
    stack_->addWidget(readPage);
    connect(path_, &QLineEdit::editingFinished, this, &PropertiesPanel::applyPath);
    connect(browse, &QPushButton::clicked, this, &PropertiesPanel::browse);

    stack_->addWidget(new QLabel("No settings."));
    showNode(nullptr);
}

void PropertiesPanel::showNode(graph::Node* node) {
    node_ = node;
    // First, also for null: the rows point at the node's knobs, which may be about to go.
    knobs_->setNode(dynamic_cast<nodes::Expression*>(node));
    name_->setEnabled(node != nullptr);
    if (!node) {
        type_->setText("-");
        name_->clear();
        stack_->setCurrentIndex(kNothing);
        return;
    }
    type_->setText(QString::fromUtf8(node->typeName().data(), static_cast<int>(node->typeName().size())));
    name_->setText(QString::fromStdString(node->name()));
    if (auto* e = dynamic_cast<nodes::Expression*>(node)) {
        script_->setPlainText(QString::fromStdString(e->source()));
        showDiagnostics();
        stack_->setCurrentIndex(kExpression);
        return;
    }
#ifdef TC_HAVE_IO
    if (auto* r = dynamic_cast<io::Read*>(node)) {
        path_->setText(QString::fromStdString(r->path()));
        showReadInfo();
        stack_->setCurrentIndex(kRead);
        return;
    }
#endif
    stack_->setCurrentIndex(kOther);
}

void PropertiesPanel::nodeUpdated(graph::Node* node) {
    if (node != node_ || !node) return;
    if (!name_->hasFocus()) name_->setText(QString::fromStdString(node->name()));
    if (stack_->currentIndex() == kExpression) {
        showDiagnostics();
        knobs_->refresh();
    }
    if (stack_->currentIndex() == kRead) showReadInfo();
}

void PropertiesPanel::nodeAboutToBeRemoved(graph::Node* node) {
    if (node == node_) showNode(nullptr);
}

void PropertiesPanel::setFrame(double frame) {
    frame_ = frame;
    knobs_->setFrame(frame);
    if (stack_->currentIndex() == kRead) showReadInfo();
}

void PropertiesPanel::applyScript() {
    auto* e = dynamic_cast<nodes::Expression*>(node_);
    if (!e) return;
    e->setSource(script_->toPlainText().toStdString());  // notifies: ports, status, our messages
    showDiagnostics();
}

void PropertiesPanel::rename() {
    if (!node_) return;
    const std::string name = name_->text().trimmed().toStdString();
    if (name != node_->name() && !graph_.rename(*node_, name)) name_->setText(QString::fromStdString(node_->name()));  // taken or empty
}

void PropertiesPanel::applyPath() {
#ifdef TC_HAVE_IO
    if (auto* r = dynamic_cast<io::Read*>(node_)) {
        const std::string path = path_->text().trimmed().toStdString();
        if (path != r->path()) r->setPath(path);
        showReadInfo();
    }
#endif
}

void PropertiesPanel::browse() {
    const QString file = QFileDialog::getOpenFileName(this, "Read", path_->text(), "Images (*.exr *.tif *.tiff *.png *.jpg *.jpeg *.dpx);;All files (*)");
    if (file.isEmpty()) return;
    path_->setText(file);
    applyPath();
}

void PropertiesPanel::showDiagnostics() {
    diags_->clear();
    auto* e = dynamic_cast<nodes::Expression*>(node_);
    if (!e) return;
    for (const auto& d : e->diagnostics()) {
        const bool err = d.severity == expr::Diagnostic::Severity::Error;
        auto* item = new QListWidgetItem(QString("%1:%2  %3%4").arg(d.line).arg(d.column).arg(err ? "error: " : "warning: ").arg(QString::fromStdString(d.message)));
        item->setData(Qt::UserRole, d.line);
        item->setData(Qt::UserRole + 1, d.column);
        item->setForeground(err ? QColor(235, 100, 90) : QColor(230, 190, 90));
        diags_->addItem(item);
    }
    if (e->diagnostics().empty()) diags_->addItem(e->isScatter() ? "Compiled: scatter (write)." : "Compiled: gather (out).");
}

void PropertiesPanel::showReadInfo() {
#ifdef TC_HAVE_IO
    auto* r = dynamic_cast<io::Read*>(node_);
    if (!r) return;
    if (r->path().empty()) {
        readInfo_->setText("No file. Frame patterns: plate.####.exr, plate.%04d.exr");
        return;
    }
    const auto h1 = r->header(frame_);
    if (!h1->error.empty()) {
        readInfo_->setText(QString("<span style='color:#eb645a'>%1</span>").arg(QString::fromStdString(h1->error).toHtmlEscaped()));
        return;
    }
    QStringList channels;
    for (const std::string& c : h1->channels) channels << QString::fromStdString(c);
    readInfo_->setText(QString("%1<br>format %2 x %3, data window %4,%5 - %6,%7<br>channels: %8")
                           .arg(QString::fromStdString(h1->path).toHtmlEscaped())
                           .arg(h1->format.width())
                           .arg(h1->format.height())
                           .arg(h1->dataWindow.x1)
                           .arg(h1->dataWindow.y1)
                           .arg(h1->dataWindow.x2)
                           .arg(h1->dataWindow.y2)
                           .arg(channels.join(", ")));
#endif
}

void PropertiesPanel::jumpTo(QListWidgetItem* item) {
    const QVariant line = item->data(Qt::UserRole);
    if (!line.isValid()) return;
    QTextBlock block = script_->document()->findBlockByNumber(line.toInt() - 1);
    if (!block.isValid()) return;
    QTextCursor c(block);
    c.movePosition(QTextCursor::Right, QTextCursor::MoveAnchor, std::max(0, item->data(Qt::UserRole + 1).toInt() - 1));
    script_->setTextCursor(c);
    script_->setFocus();
}

}  // namespace tc::app
