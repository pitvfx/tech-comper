#pragma once

#include <QStringList>
#include <QString>
#include <QWidget>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

class QGridLayout;
class QLabel;
class QLineEdit;
class QComboBox;
class QDoubleSpinBox;
class QColor;
class QSlider;
class QToolButton;

namespace tc::graph {
class Knob;
}
namespace tc::nodes {
class Script;
}
namespace tc::render {
class Evaluator;
}

namespace tc::app {

// One row per param of a Script: its label, a key button, and editors. A scalar number
// gets a slider (the param's range hint, else 0..1 widened to fit the value) and a field;
// vectors and matrices one field per component; bools a checkbox; arrays a read-only summary
// (they come from key files or code).
//
// Keys, as in Nuke: a param without animation is set to a constant; once it has keys, an edit
// sets a key at the current frame. The key button sets (or, on a key frame, deletes) a key on
// every component; right-click offers set key, delete key and remove animation. Fields are tinted
// blue when animated, cyan on a key frame. Every edit notifies the node (the viewer re-renders).
//
// Below the knobs, "Measured": a read-only row per output param (not the `hidden` ones). Rows only
// look values up (setMeasures); one not measured yet shows a dash, and so does a knob whose
// expression reads it, which can't be edited or keyed meanwhile.
class KnobsWidget final : public QWidget {
    Q_OBJECT
public:
    explicit KnobsWidget(QWidget* parent = nullptr);

    void setNode(nodes::Script* node);  // null: no rows
    void setFrame(double frame);
    // The node changed elsewhere (recompiled, keyed): rows rebuilt if its params changed, else
    // values and tints refreshed.
    void refresh();
    // Where measured values are looked up (null: nowhere, knobs show their own values).
    void setMeasures(const render::Evaluator* evaluator);
    // Only the rows that show measured values: something upstream changed, or was measured.
    void refreshMeasured();
    // Why the values that show a dash couldn't be measured, for their tooltips (empty: no reason yet).
    void setMeasureError(const QString& error);
    // A row shows a dash: something here is waiting to be measured.
    bool waitingForMeasures() const { return waiting_; }

    int rowCount() const { return static_cast<int>(rows_.size()); }
    // For tests and tools: as if the user typed `v` into component `i`, or pressed the key button.
    bool edit(const QString& knob, int i, double v);
    bool toggleKey(const QString& knob);
    // Colorspace params: as if the user picked `text` ("" = the default); what is shown.
    bool editText(const QString& knob, const QString& text);
    QString shownText(const QString& knob) const;
    // What component i shows (NaN if there is no such field).
    double shown(const QString& knob, int i) const;
    // What an output's row shows: "5000", "1, 2.5", or "–" while it isn't known ("" without a row).
    QString shownOutput(const QString& name) const;
    // A knob expression on component i ("" removes it), as the field's menu does: an error, or "".
    QString setExpression(const QString& knob, int i, const QString& text);  // i = -1 on a text param: its link
    // What the Set expression dialog completes: the knob-expression functions, pi, frame, and
    // every numeric param and other nodes' outputs of the graph's Script nodes as Node.param
    // (vectors: also .x .y .z .w).
    QStringList expressionCompletions() const;
    // Replaces path param `knob`'s points with the shapes of an SVG file: <path> (M L H V C S Q T
    // A Z), <rect>, <circle>, <ellipse>, <polygon>, <polyline>, <line>, one shape per subpath, in
    // the viewBox's units with y flipped (SVG is y-down), through their transforms (matrix,
    // translate, scale, rotate, skewX, skewY; handles by the linear part). Elements under a
    // transform that can't be read are skipped (*note says how many). One undo step. Returns an
    // error message, empty on success.
    QString importSvg(const QString& knob, const QString& file, QString* note = nullptr);
    // "constant", "animated" or "key" (at the current frame).
    QString state(const QString& knob) const;
    // Shows a knob's row (the script editor's go to): scrolls the enclosing scroll area to it,
    // flashes it and focuses its first field. False without such a row.
    bool focusKnob(const QString& knob);
    // Whether that row is flashing (for tests).
    bool flashing(const QString& knob) const;
    // Path params: the row whose Edit button is on ("" = none), and setting it (as clicking
    // Edit does: pathEditToggled follows).
    QString pathEditing() const { return pathEditing_; }
    void setPathEditing(const QString& knob);
    // The points selected in the viewer on the path being edited: the Width and Feather fields
    // show the first one's and set them all (every point when none is selected).
    void setPathSelection(std::vector<int> points);

    // Colour params (`color`): the swatch shows the value through this display and view of the
    // current OCIO config (empty: its defaults; the app follows the viewer's), and the picker
    // edits in display values, converted back to the working space.
    static void setColorLook(const QString& display, const QString& view);
    // A colour param's swatch colour (display-referred), and setting it as the picker does (the
    // rgb from display values; alpha stays). False without such a colour row.
    QColor swatchColor(const QString& knob) const;
    bool setColorFromDisplay(const QString& knob, const QColor& display);
    // The eyedropper: a colour row's picker button (objectName "eyedropper") toggles picking from
    // the viewer (colorPickToggled); the knob whose button is on ("" = none), and setting it.
    QString colorPicking() const { return colorPicking_; }
    void setColorPicking(const QString& knob);
    // A picked colour (scene-linear, as the viewer's inspector): the first three components, keyed
    // at the frame when animated (one edit). False without such a colour row.
    bool setPickedColor(const QString& knob, double r, double g, double b);
    // Hidden params (`hidden`) get rows only while this is on (the "Show N hidden" button).
    void setShowHidden(bool on);
    bool showHidden() const { return showHidden_; }

Q_SIGNALS:
    // A path row's Edit button: edit that path in the viewer (on), or stop (off).
    void pathEditToggled(const QString& knob, bool on);
    // A colour row's eyedropper: pick from the viewer (on), or stop (off).
    void colorPickToggled(const QString& knob, bool on);

private:
    void linkLook(QComboBox* box, const graph::Knob& k);
    struct Row {
        graph::Knob* knob = nullptr;
        QLabel* label = nullptr;
        QToolButton* key = nullptr;
        QSlider* slider = nullptr;
        std::vector<QWidget*> fields;  // QDoubleSpinBox / QSpinBox / QCheckBox, one per component
        QComboBox* text = nullptr;     // a colorspace param: the config's colorspaces (data: the name; "" = default)
        QComboBox* display = nullptr;  // a display param: the config's displays, and the chosen one's views
        QComboBox* view = nullptr;
        QLabel* summary = nullptr;       // a path: "N points"
        QWidget* closed = nullptr;       // a path: its Closed checkbox
        QToolButton* edit = nullptr;     // a path: edit it in the viewer
        QToolButton* swatch = nullptr;      // a colour param: its colour, click to pick
        QToolButton* dropper = nullptr;     // a colour param: pick it from the viewer
        QDoubleSpinBox* width = nullptr;    // a path: the width factor of the selected points
        QDoubleSpinBox* feather = nullptr;  // a path: their feather
        double sliderLo = 0.0, sliderHi = 1.0;
        bool measured = false;      // a component read an output when last shown
        std::vector<bool> unknown;  // per field: it waits for a measured value (shown as a dash)
        bool waits() const { return std::find(unknown.begin(), unknown.end(), true) != unknown.end(); }
    };
    struct OutputRow {
        QString name;
        QLabel* label = nullptr;
        std::vector<QLineEdit*> fields;  // one per component
        int first = 0;                   // its first component in graph::MeasureValues
        bool integer = false;
    };
    QString pathEditing_;
    QString colorPicking_;
    bool showHidden_ = false;
    QToolButton* hiddenButton_ = nullptr;
    void updateSwatch(Row& row);
    std::vector<int> pathSelection_;
    void setPathPoints(Row& row, int component, double v);  // width (6) or feather (7)
    int pathShape(const Row& row) const;  // the shape of the first selected point of the edited path, else -1

    void rebuild();
    void updateValues(bool measuredOnly = false);
    void rebuildOutputs();
    void updateOutputs();
    // Component i's value to show (nullopt: not measured yet).
    std::optional<double> known(const graph::Knob& k, int i) const;
    std::optional<std::vector<double>> knownValues(const graph::Knob& k) const;  // nullopt: one isn't
    void apply(Row& row, int i, double v);
    bool keyPressed(Row& row);
    void menu(Row& row, const QPoint& globalPos, int component = -1);  // component >= 0: a field's menu (expressions too)
    bool onKey(const graph::Knob& k) const;
    Row* rowFor(const QString& name);
    std::string signature() const;

    nodes::Script* node_ = nullptr;
    // A `param channel`'s menu: the channels of its `from` input (else the first input).
    QStringList channelsFor(const graph::Knob& k) const;
    double frame_ = 1.0;
    std::string signature_;
    std::vector<Row> rows_;
    std::vector<OutputRow> outputs_;
    QString measureError_;
    QString withError(const QString& tip) const;  // for a value that isn't known
    const render::Evaluator* evaluator_ = nullptr;
    bool waiting_ = false;
    QGridLayout* grid_;
    QLabel* measuredHeading_;
    QGridLayout* outputGrid_;
    QLabel* empty_;
};

}  // namespace tc::app
