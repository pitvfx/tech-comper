#pragma once

#include <QWidget>

#include "tc/graph/graph.h"

class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;

namespace tc::app {

class KnobsWidget;

// The selected node's settings. Expression: its script (Ctrl+Enter or Apply compiles it) and
// the compiler's messages (click one to jump to its line). Read: the file path and what the file
// holds. Any node: its name.
class PropertiesPanel final : public QWidget {
    Q_OBJECT
public:
    explicit PropertiesPanel(graph::Graph& graph, QWidget* parent = nullptr);

    graph::Node* node() const { return node_; }
    // Shows `node` (null: nothing selected). Unapplied script edits of the previous node are lost.
    void showNode(graph::Node* node);
    // The node changed elsewhere (renamed, recompiled): refresh what's shown, keeping edits.
    void nodeUpdated(graph::Node* node);
    void nodeAboutToBeRemoved(graph::Node* node);
    // The frame file information is shown for.
    void setFrame(double frame);

    QPlainTextEdit* scriptEditor() const { return script_; }
    KnobsWidget* knobs() const { return knobs_; }
    QListWidget* diagnostics() const { return diags_; }
    QLineEdit* pathField() const { return path_; }
    void applyScript();

private:
    void rename();
    void applyPath();
    void browse();
    void jumpTo(QListWidgetItem* item);
    void showDiagnostics();
    void showReadInfo();

    graph::Graph& graph_;
    graph::Node* node_ = nullptr;
    double frame_ = 1.0;
    QLabel* type_;
    QLineEdit* name_;
    QStackedWidget* stack_;
    KnobsWidget* knobs_;
    QPlainTextEdit* script_;
    QPushButton* apply_;
    QListWidget* diags_;
    QLineEdit* path_;
    QLabel* readInfo_;
};

}  // namespace tc::app
