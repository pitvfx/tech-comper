#pragma once

#include <QWidget>

#include <string>
#include <vector>

#include "tc/graph/graph.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QSpinBox;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class QToolButton;

namespace tc::io {
class Write;
}

namespace tc::app {

class KnobsWidget;
class ScriptEditor;

// The selected node's settings. Script: its knobs, output clamps, script (Ctrl+Enter or
// Apply compiles it) and the compiler's messages (click one to jump to its line). Read: the file path and what the file
// holds. Write: where and how it writes, and a Render button (renderRequested). Any node: its name.
class PropertiesPanel final : public QWidget {
    Q_OBJECT
public:
    explicit PropertiesPanel(graph::Graph& graph, QWidget* parent = nullptr);
    ~PropertiesPanel() override;

    graph::Node* node() const { return node_; }
    // Shows `node` (null: nothing selected). Unapplied script edits of the previous node are lost.
    void showNode(graph::Node* node);
    // The node changed elsewhere (renamed, recompiled): refresh what's shown, keeping edits.
    void nodeUpdated(graph::Node* node);
    // Something else in the graph changed, or a value was measured: the measured rows, and what is
    // wrong with the node's measured references.
    void refreshMeasured();
    void nodeAboutToBeRemoved(graph::Node* node);
    // The frame file information is shown for.
    void setFrame(double frame);

    ScriptEditor* scriptEditor() const { return script_; }
    KnobsWidget* knobs() const { return knobs_; }
    QListWidget* diagnostics() const { return diags_; }
    QLineEdit* pathField() const { return path_; }
    // Write's settings.
    QLineEdit* writePathField() const { return writePath_; }
    QSpinBox* firstFrameBox() const { return first_; }
    QSpinBox* lastFrameBox() const { return last_; }
    QLineEdit* channelsField() const { return channels_; }
    QCheckBox* halfBox() const { return half_; }
    // Script's Disable switch and output clamps.
    QCheckBox* disableBox() const { return disable_; }
    QCheckBox* ownFormatBox() const { return ownFormat_; }
    QCheckBox* clampBlackBox() const { return clampBlack_; }
    QCheckBox* clampWhiteBox() const { return clampWhite_; }
    QCheckBox* clampAlphaBox() const { return clampAlpha_; }
    QComboBox* compressionBox() const { return compression_; }
    // The Read's / Write's colorspace: item 0 is automatic (data ""), then the config's spaces.
    QComboBox* readColorspaceBox() const { return readColorspace_; }
    QComboBox* writeColorspaceBox() const { return writeColorspace_; }
    QPushButton* renderButton() const { return render_; }
    // Script mode (Script, the Script button): the knobs and clamps hidden, the editor as tall
    // as its text (the bin scrolls), so the whole script shows at once. Not saved.
    void setScriptMode(bool on);
    bool scriptMode() const { return scriptMode_; }
    void applyScript();
    // Writes the node's applied script as the macro `name` (scene::MacroLibrary::save, into the
    // first macro folder). Empty on success, else why not. The node stays a plain script.
    QString saveAsMacro(const QString& name, bool overwrite);
    // What Save as macro asks before saving `name`: empty when no macro has that name; "Replace
    // it?" when the first (own) folder has it; else that saving makes your own copy, which takes
    // precedence over the one in the other folder (named).
    static QString macroReplaceQuestion(const std::string& name);
    // Copies the Write page's fields into the node.
    void applyWrite();

Q_SIGNALS:
    void renderRequested(tc::io::Write* write);

private:
    void rename();
    void applyPath();
    void browse();
    void jumpTo(QListWidgetItem* item);
    void showDiagnostics();
    void applyClamps();
    void showClamps();
    void showReadInfo();
    void showWrite();
    void showWriteInfo();
    void browseWrite();
    void fitScript();  // script mode: the editor's height follows its lines
    // A macro node (Script::macro): no editor, script row or messages, only its errors.
    void showMacroMode();
    void askSaveAsMacro();  // the Save as macro button

    graph::Graph& graph_;
    graph::Node* node_ = nullptr;
    double frame_ = 1.0;
    QLabel* type_;
    QLineEdit* name_;
    QStackedWidget* stack_;
    KnobsWidget* knobs_;
    ScriptEditor* script_;
    QPushButton* apply_;
    QCheckBox* clampBlack_;
    QWidget* clampRow_;
    QToolButton* scriptModeButton_;
    bool scriptMode_ = false;
    QCheckBox* clampWhite_;
    QCheckBox* clampAlpha_;
    QCheckBox* disable_;
    QCheckBox* ownFormat_;
    QSpinBox* formatWidth_;
    QSpinBox* formatHeight_;
    bool fillingClamps_ = false;  // true while showClamps() sets the boxes
    std::vector<std::string> shownReferenceErrors_;
    std::string shownSource_;     // the node's script when the editor last took it (undo changes it)
    QListWidget* diags_;
    QWidget* scriptRow_;       // Script button, "Ctrl+Enter applies", Save as macro, Apply
    QPushButton* saveMacro_;
    QLabel* macroErrors_;      // a macro node's compile errors (its code stays hidden)
    QLineEdit* path_;
    QLabel* readInfo_;
    QComboBox* readColorspace_;
    QComboBox* writeColorspace_;
    QCheckBox* readPremult_;
    QCheckBox* writePremult_;
    QLineEdit* writePath_;
    QSpinBox* first_;
    QSpinBox* last_;
    QLineEdit* channels_;
    QCheckBox* half_;
    QCheckBox* multipart_;
    QComboBox* compression_;
    QPushButton* render_;
    QLabel* writeInfo_;
    bool fillingWrite_ = false;  // true while showWrite() sets the fields
    bool fillingRead_ = false;   // true while the Read's colorspace box is set from the node
    static void selectColorspace(QComboBox* box, const std::string& colorspace);
};

}  // namespace tc::app
