#include "tc/app/properties_panel.h"

#include <algorithm>

#include <QCheckBox>
#include <QComboBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QInputDialog>
#include <QMessageBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QScrollArea>
#include <QStackedWidget>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextLayout>
#include <QToolButton>
#include <QVBoxLayout>

#include "tc/app/knobs_widget.h"
#include "tc/color/color.h"
#include "tc/app/script_editor.h"
#include "tc/nodes/script.h"
#include "tc/scene/macros.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#include "tc/io/channel_names.h"
#include "tc/io/write.h"
#endif

namespace tc::app {

namespace {
enum Page { kNothing = 0, kScript = 1, kRead = 2, kWrite = 3, kOther = 4 };

[[maybe_unused]] QStringList splitChannels(const QString& text) {
    return text.split(QRegularExpression("[,\\s]+"), Qt::SkipEmptyParts);
}
}

// Children outlive this part of the panel while ~QWidget deletes them, and may still signal it
// (the name field's editingFinished as it loses focus called rename() on a half-destroyed panel,
// found by UBSan): drop their connections to it first.
PropertiesPanel::~PropertiesPanel() {
    for (QObject* c : findChildren<QObject*>()) QObject::disconnect(c, nullptr, this, nullptr);
}

void PropertiesPanel::setScriptMode(bool on) {
    if (scriptMode_ == on) return;
    scriptMode_ = on;
    {
        const QSignalBlocker block(scriptModeButton_);
        scriptModeButton_->setChecked(on);
    }
    knobs_->setVisible(!on);
    clampRow_->setVisible(!on);
    if (on) fitScript();
    else script_->setMinimumHeight(220);
    stack_->adjustSize();
    adjustSize();
}

void PropertiesPanel::fitScript() {
    // Every line (wrapped lines count) plus the frame, margins and a line to spare.
    const QFontMetrics fm(script_->font());
    int lines = 0;
    for (QTextBlock b = script_->document()->begin(); b.isValid(); b = b.next())
        lines += b.layout() && b.layout()->lineCount() > 0 ? b.layout()->lineCount() : 1;
    // Around the text: the frame, the find bar's margin, a horizontal scroll bar (the editor's
    // height less its viewport's), and the document's margins.
    const int around = std::max(0, script_->height() - script_->viewport()->height());
    const int h = (lines + 1) * fm.lineSpacing() + around + int(2 * script_->document()->documentMargin());
    script_->setMinimumHeight(std::max(220, h));
}

PropertiesPanel::PropertiesPanel(graph::Graph& graph, QWidget* parent) : QWidget(parent), graph_(graph) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 2, 4, 4);
    auto* head = new QFormLayout;
    type_ = new QLabel(this);  // the bin's header names the type; kept (hidden) for panels used on their own
    type_->hide();
    name_ = new QLineEdit;
    head->addRow("Name", name_);
    layout->addLayout(head);
    connect(name_, &QLineEdit::editingFinished, this, &PropertiesPanel::rename);

    stack_ = new QStackedWidget;
    layout->addWidget(stack_, 1);
    // Panels stack in a scrolling bin: size to the page shown, not to the tallest page.
    connect(stack_, &QStackedWidget::currentChanged, this, [this](int current) {
        for (int i = 0; i < stack_->count(); ++i)
            stack_->widget(i)->setSizePolicy(QSizePolicy::Preferred, i == current ? QSizePolicy::Preferred : QSizePolicy::Ignored);
        stack_->adjustSize();
    });
    auto* nothing = new QLabel("Select a node.");
    nothing->setAlignment(Qt::AlignCenter);
    stack_->addWidget(nothing);

    // Script: its knobs (scrolling), then the script and the compiler's messages.
    auto* exprPage = new QWidget;
    auto* el = new QVBoxLayout(exprPage);
    el->setContentsMargins(0, 0, 0, 0);
    // Disable (Nuke's): the first input passes through, black rgba without one.
    disable_ = new QCheckBox("Disable");
    disable_->setObjectName("disable");
    disable_->setToolTip("Pass the first input through unchanged (black without one); D in the node graph");
    connect(disable_, &QCheckBox::toggled, this, &PropertiesPanel::applyClamps);
    el->addWidget(disable_);
    knobs_ = new KnobsWidget;  // full height: the bin scrolls
    el->addWidget(knobs_);
    // Output clamps (the channels the script writes): black/white on rgb, alpha to [0, 1].
    clampRow_ = new QWidget;
    auto* clampRow = new QHBoxLayout(clampRow_);
    clampRow->setContentsMargins(0, 0, 0, 0);
    clampRow->addWidget(new QLabel("Clamp"));
    clampBlack_ = new QCheckBox("black");
    clampBlack_->setToolTip("Clamp written rgb below at 0");
    clampWhite_ = new QCheckBox("white");
    clampWhite_->setToolTip("Clamp written rgb above at 1");
    clampAlpha_ = new QCheckBox("alpha");
    clampAlpha_->setToolTip("Clamp written alpha to 0..1");
    for (QCheckBox* b : {clampBlack_, clampWhite_, clampAlpha_}) {
        clampRow->addWidget(b);
        connect(b, &QCheckBox::toggled, this, &PropertiesPanel::applyClamps);
    }
    // Own format (2026-12-15): off, the node follows the scene format (Edit > Scene Settings).
    ownFormat_ = new QCheckBox("Own format");
    ownFormat_->setObjectName("ownFormat");
    ownFormat_->setToolTip("The image without a first input: off, the scene format (Edit > Scene Settings, S); on, this width and height");
    formatWidth_ = new QSpinBox;
    formatHeight_ = new QSpinBox;
    formatWidth_->setObjectName("formatWidth");
    formatHeight_->setObjectName("formatHeight");
    for (QSpinBox* s : {formatWidth_, formatHeight_}) {
        s->setRange(1, 65536);
        s->setKeyboardTracking(false);
        connect(s, qOverload<int>(&QSpinBox::valueChanged), this, &PropertiesPanel::applyClamps);
    }
    connect(ownFormat_, &QCheckBox::toggled, this, &PropertiesPanel::applyClamps);
    clampRow->addSpacing(12);
    clampRow->addWidget(ownFormat_);
    clampRow->addWidget(formatWidth_);
    clampRow->addWidget(new QLabel("x"));
    clampRow->addWidget(formatHeight_);
    clampRow->addStretch();
    el->addWidget(clampRow_);
    script_ = new ScriptEditor;  // highlighting, live checks (underlined), completion
    script_->setMinimumHeight(220);
    el->addWidget(script_, 3);
    connect(script_, &ScriptEditor::checked, this, &PropertiesPanel::showDiagnostics);
    connect(script_, &ScriptEditor::paramRequested, knobs_, &KnobsWidget::focusKnob);  // Ctrl+click / F12 on a param
    script_->setObjectName("script");
    scriptRow_ = new QWidget;
    auto* row = new QHBoxLayout(scriptRow_);
    row->setContentsMargins(0, 0, 0, 0);
    scriptModeButton_ = new QToolButton;
    scriptModeButton_->setObjectName("scriptMode");
    scriptModeButton_->setText("Script");
    scriptModeButton_->setCheckable(true);
    scriptModeButton_->setToolTip("Script mode: hide the knobs and show the whole script");
    connect(scriptModeButton_, &QToolButton::toggled, this, &PropertiesPanel::setScriptMode);
    connect(script_, &QPlainTextEdit::blockCountChanged, this, [this] {
        if (scriptMode_) fitScript();
    });
    row->addWidget(scriptModeButton_);
    row->addWidget(new QLabel("Ctrl+Enter applies"));
    row->addStretch();
    saveMacro_ = new QPushButton("Save as macro...");
    saveMacro_->setObjectName("saveMacro");
    saveMacro_->setToolTip("Save the applied script as a macro: a node type in the create menu whose code is hidden");
    connect(saveMacro_, &QPushButton::clicked, this, &PropertiesPanel::askSaveAsMacro);
    row->addWidget(saveMacro_);
    apply_ = new QPushButton("Apply");
    row->addWidget(apply_);
    el->addWidget(scriptRow_);
    diags_ = new QListWidget;
    diags_->setObjectName("diagnostics");
    diags_->setMinimumHeight(48);
    diags_->setMaximumHeight(110);
    el->addWidget(diags_, 1);
    macroErrors_ = new QLabel;
    macroErrors_->setObjectName("macroErrors");
    macroErrors_->setWordWrap(true);
    macroErrors_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    macroErrors_->setStyleSheet("color: rgb(235, 100, 90);");
    macroErrors_->hide();
    el->addWidget(macroErrors_);
    stack_->addWidget(exprPage);
    connect(apply_, &QPushButton::clicked, this, &PropertiesPanel::applyScript);
    connect(script_, &ScriptEditor::applyRequested, this, &PropertiesPanel::applyScript);  // Ctrl+Enter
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
    // Colorspaces of color::Config::current(): automatic first (resolved per file).
    auto colorspaceBox = [] {
        auto* box = new QComboBox;
        box->addItem("auto", QString());
        for (const std::string& s : color::Config::current()->colorSpaces()) box->addItem(QString::fromStdString(s), QString::fromStdString(s));
        box->setToolTip("The file's colorspace (OCIO). Auto: float files (EXR) are the working space, 8/16-bit files sRGB.");
        return box;
    };
    auto* csRow = new QHBoxLayout;
    csRow->addWidget(new QLabel("Colorspace"));
    readColorspace_ = colorspaceBox();
    csRow->addWidget(readColorspace_, 1);
    readPremult_ = new QCheckBox("Premultiplied");
    readPremult_->setObjectName("readPremultiplied");
    readPremult_->setToolTip("rgb is premultiplied by alpha: divided by it before the colour conversion and multiplied back after");
    csRow->addWidget(readPremult_);
    rl->addLayout(csRow);
    readInfo_ = new QLabel;
    readInfo_->setWordWrap(true);
    readInfo_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    readInfo_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    rl->addWidget(readInfo_, 1);
    stack_->addWidget(readPage);
    connect(path_, &QLineEdit::editingFinished, this, &PropertiesPanel::applyPath);
    connect(readColorspace_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
#ifdef TC_HAVE_IO
        if (auto* r = dynamic_cast<io::Read*>(node_); r && !fillingRead_) {
            r->setColorspace(readColorspace_->currentData().toString().toStdString());
            showReadInfo();
        }
#endif
    });
    connect(readPremult_, &QCheckBox::toggled, this, [this](bool on) {
#ifdef TC_HAVE_IO
        if (auto* r = dynamic_cast<io::Read*>(node_); r && !fillingRead_ && on != r->premultiplied()) r->setPremultiplied(on);
#endif
    });
    connect(browse, &QPushButton::clicked, this, &PropertiesPanel::browse);

    // Write
    auto* writePage = new QWidget;
    auto* wl = new QVBoxLayout(writePage);
    wl->setContentsMargins(0, 0, 0, 0);
    auto* form = new QFormLayout;
    auto* wpathRow = new QHBoxLayout;
    writePath_ = new QLineEdit;
    writePath_->setPlaceholderText("/renders/comp.####.exr");
    wpathRow->addWidget(writePath_, 1);
    auto* wbrowse = new QPushButton("...");
    wpathRow->addWidget(wbrowse);
    form->addRow("File", wpathRow);
    auto* framesRow = new QHBoxLayout;
    first_ = new QSpinBox;
    last_ = new QSpinBox;
    for (QSpinBox* b : {first_, last_}) {
        b->setRange(-100000, 100000);
        b->setKeyboardTracking(false);
        framesRow->addWidget(b);
    }
    framesRow->insertWidget(1, new QLabel("to"));
    framesRow->addStretch();
    form->addRow("Frames", framesRow);
    channels_ = new QLineEdit;
    channels_->setPlaceholderText("all (or e.g. rgba.red rgba.green depth.Z)");
    form->addRow("Channels", channels_);
    half_ = new QCheckBox("16-bit half float");
    form->addRow("Data", half_);
    multipart_ = new QCheckBox("One EXR part per layer");
    multipart_->setToolTip("Each layer (rgba, depth, motion, ...) is its own part of the EXR file, as Nuke writes with multipart on");
    form->addRow("Parts", multipart_);
    compression_ = new QComboBox;
    compression_->addItems({"none", "zip", "zips", "piz", "rle", "pxr24", "b44", "b44a", "dwaa", "dwab"});
    form->addRow("Compression", compression_);
    writeColorspace_ = colorspaceBox();
    form->addRow("Colorspace", writeColorspace_);
    writePremult_ = new QCheckBox("Premultiplied");
    writePremult_->setObjectName("writePremultiplied");
    writePremult_->setToolTip("rgb is premultiplied by alpha: divided by it before the colour conversion and multiplied back after");
    form->addRow("Alpha", writePremult_);
    wl->addLayout(form);
    auto* renderRow = new QHBoxLayout;
    renderRow->addStretch();
    render_ = new QPushButton("Render");
    renderRow->addWidget(render_);
    wl->addLayout(renderRow);
    writeInfo_ = new QLabel;
    writeInfo_->setWordWrap(true);
    writeInfo_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    writeInfo_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    wl->addWidget(writeInfo_, 1);
    stack_->addWidget(writePage);
    connect(writePath_, &QLineEdit::editingFinished, this, &PropertiesPanel::applyWrite);
    connect(wbrowse, &QPushButton::clicked, this, &PropertiesPanel::browseWrite);
    connect(first_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int f) {
        if (!fillingWrite_ && last_->value() < f) last_->setValue(f);  // keep first <= last
        applyWrite();
    });
    connect(last_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int l) {
        if (!fillingWrite_ && first_->value() > l) first_->setValue(l);
        applyWrite();
    });
    connect(channels_, &QLineEdit::editingFinished, this, &PropertiesPanel::applyWrite);
    connect(half_, &QCheckBox::toggled, this, &PropertiesPanel::applyWrite);
    connect(multipart_, &QCheckBox::toggled, this, &PropertiesPanel::applyWrite);
    connect(writePremult_, &QCheckBox::toggled, this, &PropertiesPanel::applyWrite);
    connect(compression_, &QComboBox::currentTextChanged, this, &PropertiesPanel::applyWrite);
    connect(writeColorspace_, qOverload<int>(&QComboBox::currentIndexChanged), this, &PropertiesPanel::applyWrite);
    connect(render_, &QPushButton::clicked, this, [this] {
#ifdef TC_HAVE_IO
        applyWrite();
        if (auto* w = dynamic_cast<io::Write*>(node_)) Q_EMIT renderRequested(w);
#endif
    });

    stack_->addWidget(new QLabel("No settings."));
    showNode(nullptr);
}

void PropertiesPanel::showNode(graph::Node* node) {
    node_ = node;
    // First, also for null: the rows point at the node's knobs, which may be about to go.
    knobs_->setNode(dynamic_cast<nodes::Script*>(node));
    name_->setEnabled(node != nullptr);
    if (!node) {
        type_->setText("-");
        name_->clear();
        stack_->setCurrentIndex(kNothing);
        return;
    }
    type_->setText(QString::fromUtf8(node->typeName().data(), static_cast<int>(node->typeName().size())));
    name_->setText(QString::fromStdString(node->name()));
    if (auto* e = dynamic_cast<nodes::Script*>(node)) {
        {
            const QSignalBlocker block(script_);  // one check, below
            script_->setPlainText(QString::fromStdString(e->source()));
        }
        shownSource_ = e->source();
        script_->setHost(e->hostInterface());  // checks the text
        showClamps();
        showDiagnostics();
        showMacroMode();
        stack_->setCurrentIndex(kScript);
        return;
    }
#ifdef TC_HAVE_IO
    if (auto* r = dynamic_cast<io::Read*>(node)) {
        path_->setText(QString::fromStdString(r->path()));
        fillingRead_ = true;
        selectColorspace(readColorspace_, r->colorspace());
        readPremult_->setChecked(r->premultiplied());
        fillingRead_ = false;
        showReadInfo();
        stack_->setCurrentIndex(kRead);
        return;
    }
    if (dynamic_cast<io::Write*>(node)) {
        showWrite();
        stack_->setCurrentIndex(kWrite);
        return;
    }
#endif
    stack_->setCurrentIndex(kOther);
}

void PropertiesPanel::nodeUpdated(graph::Node* node) {
    if (node != node_ || !node) return;
    if (!name_->hasFocus()) name_->setText(QString::fromStdString(node->name()));
    if (stack_->currentIndex() == kScript) {
        // The script changed from elsewhere (undo, a script binding): show it, unless the editor
        // holds edits not applied yet (they stay, with the "not applied" note).
        if (auto* e = dynamic_cast<nodes::Script*>(node); e && e->source() != shownSource_) {
            if (script_->toPlainText().toStdString() == shownSource_) {
                const QSignalBlocker block(script_);
                script_->setPlainText(QString::fromStdString(e->source()));
                script_->setHost(e->hostInterface());
            }
            shownSource_ = e->source();
        }
        showClamps();
        showDiagnostics();
        showMacroMode();
        knobs_->refresh();
    }
#ifdef TC_HAVE_IO
    if (auto* r = dynamic_cast<io::Read*>(node); r && stack_->currentIndex() == kRead) {
        if (!path_->hasFocus()) path_->setText(QString::fromStdString(r->path()));
        fillingRead_ = true;
        selectColorspace(readColorspace_, r->colorspace());
        readPremult_->setChecked(r->premultiplied());
        fillingRead_ = false;
    }
#endif
    if (stack_->currentIndex() == kRead) showReadInfo();
    if (stack_->currentIndex() == kWrite) showWrite();
}

void PropertiesPanel::refreshMeasured() {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e) return;
    knobs_->refreshMeasured();
    if (e->referenceErrors() == shownReferenceErrors_) return;
    showDiagnostics();
    showMacroMode();
}

void PropertiesPanel::nodeAboutToBeRemoved(graph::Node* node) {
    if (node == node_) showNode(nullptr);
}

void PropertiesPanel::setFrame(double frame) {
    frame_ = frame;
    knobs_->setFrame(frame);
    if (stack_->currentIndex() == kRead) showReadInfo();
    if (stack_->currentIndex() == kWrite) showWriteInfo();
}

void PropertiesPanel::applyScript() {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e) return;
    shownSource_ = script_->toPlainText().toStdString();
    e->setSource(shownSource_);  // notifies: ports, status, our messages
    script_->checkNow();  // the messages of exactly this text (a live check may still be pending)
}

void PropertiesPanel::applyClamps() {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e || fillingClamps_) return;
    e->setClampBlack(clampBlack_->isChecked());  // each notifies when it changes
    e->setClampWhite(clampWhite_->isChecked());
    e->setClampAlpha(clampAlpha_->isChecked());
    e->setDisabled(disable_->isChecked());
    // Turning it on starts from the format followed now; off: follow the scene's again.
    const core::Box2i want = ownFormat_->isChecked() ? core::Box2i{0, 0, formatWidth_->value(), formatHeight_->value()} : core::Box2i{};
    if (want != e->format()) {
        e->setFormat(want);
        showClamps();  // the fields: enabled or not, the size followed
    }
}

void PropertiesPanel::showClamps() {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e) return;
    fillingClamps_ = true;
    clampBlack_->setChecked(e->clampBlack());
    clampWhite_->setChecked(e->clampWhite());
    clampAlpha_->setChecked(e->clampAlpha());
    disable_->setChecked(e->disabled());
    const core::Box2i f = e->effectiveFormat();
    ownFormat_->setChecked(!e->format().empty());
    formatWidth_->setValue(f.empty() ? 1920 : f.width());
    formatHeight_->setValue(f.empty() ? 1080 : f.height());
    formatWidth_->setEnabled(!e->format().empty());
    formatHeight_->setEnabled(!e->format().empty());
    fillingClamps_ = false;
}

void PropertiesPanel::rename() {
    if (!node_) return;
    const std::string name = name_->text().trimmed().toStdString();
    if (name != node_->name() && !graph_.rename(*node_, name)) name_->setText(QString::fromStdString(node_->name()));  // taken or empty
}

void PropertiesPanel::selectColorspace(QComboBox* box, const std::string& colorspace) {
    const QSignalBlocker block(box);
    int i = box->findData(QString::fromStdString(colorspace));
    if (i < 0) {  // not in the config (a scene from elsewhere): shown, so it stays visible
        box->addItem(QString::fromStdString(colorspace) + " (not in the config)", QString::fromStdString(colorspace));
        i = box->count() - 1;
    }
    box->setCurrentIndex(i);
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

void PropertiesPanel::applyWrite() {
#ifdef TC_HAVE_IO
    auto* w = dynamic_cast<io::Write*>(node_);
    if (!w || fillingWrite_) return;
    // Each setter notifies (the graph, the node box, this panel): only changed settings.
    const std::string path = writePath_->text().trimmed().toStdString();
    if (path != w->path()) w->setPath(path);
    if (first_->value() != w->firstFrame() || last_->value() != w->lastFrame())
        w->setFrameRange(first_->value(), std::max(first_->value(), last_->value()));
    std::vector<std::string> channels;
    for (const QString& c : splitChannels(channels_->text())) channels.push_back(c.toStdString());
    if (channels != w->channels()) w->setChannels(std::move(channels));
    if (half_->isChecked() != w->half()) w->setHalf(half_->isChecked());
    if (multipart_->isChecked() != w->multipart()) w->setMultipart(multipart_->isChecked());
    const std::string comp = compression_->currentText().toStdString();
    if (comp != w->compression()) w->setCompression(comp);
    const std::string cs = writeColorspace_->currentData().toString().toStdString();
    if (cs != w->colorspace()) w->setColorspace(cs);
    if (writePremult_->isChecked() != w->premultiplied()) w->setPremultiplied(writePremult_->isChecked());
    showWriteInfo();
#endif
}

void PropertiesPanel::showWrite() {
#ifdef TC_HAVE_IO
    auto* w = dynamic_cast<io::Write*>(node_);
    if (!w) return;
    fillingWrite_ = true;
    if (!writePath_->hasFocus()) writePath_->setText(QString::fromStdString(w->path()));
    first_->setValue(w->firstFrame());
    last_->setValue(w->lastFrame());
    if (!channels_->hasFocus()) {
        QStringList ch;
        for (const std::string& c : w->channels()) ch << QString::fromStdString(c);
        channels_->setText(ch.join(' '));
    }
    half_->setChecked(w->half());
    multipart_->setChecked(w->multipart());
    const QString comp = QString::fromStdString(w->compression());
    if (compression_->findText(comp) < 0) compression_->addItem(comp);  // a name from a scene file
    compression_->setCurrentText(comp);
    selectColorspace(writeColorspace_, w->colorspace());
    writePremult_->setChecked(w->premultiplied());
    fillingWrite_ = false;
    showWriteInfo();
#endif
}

void PropertiesPanel::showWriteInfo() {
#ifdef TC_HAVE_IO
    auto* w = dynamic_cast<io::Write*>(node_);
    if (!w) return;
    QStringList lines;
    const graph::RenderContext ctx{frame_};
    if (w->path().empty()) lines << "No file. Frame patterns: comp.####.exr, comp.%04d.exr";
    else lines << QString("frame %1 -> %2").arg(frame_).arg(QString::fromStdString(io::resolveFramePath(w->path(), frame_)).toHtmlEscaped());
    if (!w->path().empty()) {
        const std::string cs = w->options(frame_).colorspace;
        lines << QString("colorspace: %1%2")
                     .arg(cs.empty() ? QString("as it is (%1)").arg(QString::fromStdString(color::Config::current()->workingSpace())) : QString::fromStdString(cs).toHtmlEscaped())
                     .arg(w->colorspace().empty() ? " (auto)" : "");
    }
    if (!w->input(0)) {
        lines << "<span style='color:#eb645a'>Nothing connected to its input.</span>";
    } else {
        const core::Box2i rod = w->getRegionOfDefinition(ctx), fmt = w->getFormat(ctx);
        if (rod.empty()) lines << "<span style='color:#eb645a'>Its input has no image at this frame.</span>";
        else lines << QString("format %1 x %2, data window %3,%4 - %5,%6").arg(fmt.width()).arg(fmt.height()).arg(rod.x1).arg(rod.y1).arg(rod.x2).arg(rod.y2);
        QStringList have;
        for (const std::string& c : w->getChannels(ctx)) have << QString::fromStdString(c);
        lines << QString("input channels: %1").arg(have.isEmpty() ? QString("none") : have.join(", ").toHtmlEscaped());
        for (const std::string& c : w->channels())
            if (!w->getChannels(ctx).contains(c))
                lines << QString("<span style='color:#eb645a'>The input has no channel '%1'.</span>").arg(QString::fromStdString(c).toHtmlEscaped());
    }
    writeInfo_->setText(lines.join("<br>"));
#endif
}

void PropertiesPanel::browseWrite() {
    const QString file = QFileDialog::getSaveFileName(this, "Write", writePath_->text(), "OpenEXR (*.exr);;All files (*)", nullptr,
                                                      QFileDialog::DontConfirmOverwrite);
    if (file.isEmpty()) return;
    writePath_->setText(file);
    applyWrite();
}

void PropertiesPanel::showMacroMode() {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    const bool macro = e && !e->macro().empty();
    if (macro && scriptMode_) setScriptMode(false);
    script_->setVisible(!macro);
    scriptRow_->setVisible(!macro);
    diags_->setVisible(!macro);
    QStringList errors;
    if (macro && !e->ok())
        for (const auto& d : e->diagnostics())
            if (d.severity == expr::Diagnostic::Severity::Error) errors << QString::fromStdString(d.message);
    if (macro && !e->ok() && errors.isEmpty()) errors << "the macro's script doesn't compile";
    QString text = errors.isEmpty() ? QString() : "Macro '" + QString::fromStdString(e->macro()) + "' has errors (it renders black):\n" + errors.join("\n");
    if (macro)
        for (const std::string& r : e->referenceErrors()) text += (text.isEmpty() ? "" : "\n") + QString::fromStdString(r);
    macroErrors_->setText(text);
    macroErrors_->setVisible(!text.isEmpty());
}

QString PropertiesPanel::saveAsMacro(const QString& name, bool overwrite) {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e) return "not a script node";
    return QString::fromStdString(scene::MacroLibrary::instance().save(name.toStdString(), e->source(), overwrite));
}

QString PropertiesPanel::macroReplaceQuestion(const std::string& name) {
    auto& lib = scene::MacroLibrary::instance();
    const std::string existing = lib.pathOf(name);
    if (existing.empty()) return {};
    const auto folders = lib.folders();
    const QString path = QString::fromStdString(existing);
    const QString own = folders.empty() ? QString() : QString::fromStdString(folders.front());
    const QString macro = QString::fromStdString(name);
    if (!own.isEmpty() && QFileInfo(path).absolutePath() == QFileInfo(own).absoluteFilePath())
        return "A macro named '" + macro + "' exists (" + path + "). Replace it?";
    return "The macro '" + macro + "' comes from " + path + ". Saving makes your own copy in " + own +
           ", which takes precedence over it for you (later changes to that file won't reach you). Save?";
}

void PropertiesPanel::askSaveAsMacro() {
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e) return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, "Save as macro",
                                               "Macro name (letters, digits and _); it is saved in " +
                                                   QString::fromStdString(scene::MacroLibrary::instance().folders().empty()
                                                                              ? std::string("(no macro folder)")
                                                                              : scene::MacroLibrary::instance().folders().front()),
                                               QLineEdit::Normal, QString(), &ok);
    if (!ok || name.isEmpty()) return;
    bool overwrite = false;
    if (scene::MacroLibrary::validName(name.toStdString())) {
        const QString question = macroReplaceQuestion(name.toStdString());
        if (!question.isEmpty()) {
            if (QMessageBox::question(this, "Save as macro", question) != QMessageBox::Yes) return;
            overwrite = true;
        }
    }
    const QString err = saveAsMacro(name, overwrite);
    if (!err.isEmpty()) QMessageBox::warning(this, "Save as macro", err);
}

void PropertiesPanel::showDiagnostics() {
    diags_->clear();
    auto* e = dynamic_cast<nodes::Script*>(node_);
    if (!e) return;
    // The editor's live check of the text as it is; the node runs the last applied script.
    const bool applied = script_->toPlainText().toStdString() == e->source();
    if (!applied) {
        auto* item = new QListWidgetItem("Edited, not applied yet (Ctrl+Enter applies):");
        item->setForeground(QColor(150, 155, 165));
        diags_->addItem(item);
    }
    const expr::Diagnostics& diags = script_->diagnostics();
    for (const auto& d : diags) {
        const bool err = d.severity == expr::Diagnostic::Severity::Error;
        auto* item = new QListWidgetItem(QString("%1:%2  %3%4").arg(d.line).arg(d.column).arg(err ? "error: " : "warning: ").arg(QString::fromStdString(d.message)));
        item->setData(Qt::UserRole, d.line);
        item->setData(Qt::UserRole + 1, d.column);
        item->setForeground(err ? QColor(235, 100, 90) : QColor(230, 190, 90));
        diags_->addItem(item);
    }
    // Params whose measured references broke (they have their own values until that is fixed).
    shownReferenceErrors_ = e->referenceErrors();
    for (const std::string& r : shownReferenceErrors_) {
        auto* item = new QListWidgetItem("error: " + QString::fromStdString(r));
        item->setForeground(QColor(235, 100, 90));
        diags_->addItem(item);
    }
    if (diags.empty() && shownReferenceErrors_.empty() && script_->compiles()) diags_->addItem(script_->isScatter() ? "Compiles: scatter (write)." : "Compiles: gather (out).");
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
    const QString space = QString("<br>colorspace: %1%2 -> %3")
                              .arg(QString::fromStdString(r->resolvedColorspace(frame_)).toHtmlEscaped())
                              .arg(r->colorspace().empty() ? QString(" (auto, %1 data)").arg(h1->floatData ? "float" : "integer") : QString())
                              .arg(QString::fromStdString(color::Config::current()->workingSpace()).toHtmlEscaped());
    QString parts;
    if (h1->parts.size() > 1 || h1->skippedParts > 0) {
        QStringList names;
        for (const auto& p : h1->parts) names << (p.name.empty() ? QString("(unnamed)") : QString::fromStdString(p.name).toHtmlEscaped());
        parts = QString("<br>%1 parts: %2").arg(h1->parts.size()).arg(names.join(", "));
        if (h1->skippedParts > 0) parts += QString(" (%1 deep part%2 not read)").arg(h1->skippedParts).arg(h1->skippedParts == 1 ? "" : "s");
    }
    readInfo_->setText(QString("%1<br>format %2 x %3, data window %4,%5 - %6,%7<br>channels: %8%9%10")
                           .arg(QString::fromStdString(h1->path).toHtmlEscaped())
                           .arg(h1->format.width())
                           .arg(h1->format.height())
                           .arg(h1->dataWindow.x1)
                           .arg(h1->dataWindow.y1)
                           .arg(h1->dataWindow.x2)
                           .arg(h1->dataWindow.y2)
                           .arg(channels.join(", "))
                           .arg(parts)
                           .arg(space));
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
