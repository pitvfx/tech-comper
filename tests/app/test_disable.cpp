// Disabling Expression nodes in the app: D in the node graph, the Edit menu, the panel's checkbox,
// the node's look and undo.
#include <catch2/catch_test_macros.hpp>

#include <QAction>
#include <QCheckBox>
#include <QApplication>
#include <QKeyEvent>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/nodes/expression.h"
#include "tc/scene/history.h"

namespace {
void press(QWidget* w, int key, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QKeyEvent e(QEvent::KeyPress, key, mods);
    QApplication::sendEvent(w, &e);
}
}  // namespace

TEST_CASE("Disable: D toggles the selected nodes, one undo step each", "[disable]") {
    tc::app::MainWindow w;
    w.resize(1400, 900);
    w.show();
    auto* a = dynamic_cast<tc::nodes::Expression*>(w.scene()->createNode("Expression", {}));
    auto* b = dynamic_cast<tc::nodes::Expression*>(w.scene()->createNode("Expression", {}));
    REQUIRE(a);
    REQUIRE(b);
    w.history().commit();
    w.scene()->selectNodes({a, b});
    w.view()->setFocus();
    press(w.view(), Qt::Key_D);
    CHECK(a->disabled());
    CHECK(b->disabled());
    CHECK(w.scene()->itemFor(a)->isDisabled());
    CHECK(w.history().undoLabel() == "Disable");
    // Mixed: any enabled one -> all disabled; all disabled -> all enabled.
    press(w.view(), Qt::Key_D);
    CHECK_FALSE(a->disabled());
    CHECK_FALSE(b->disabled());
    CHECK(w.history().undoLabel() == "Enable");
    CHECK_FALSE(w.scene()->itemFor(a)->isDisabled());
    a->setDisabled(true);
    w.history().commit();
    press(w.view(), Qt::Key_D);
    CHECK(a->disabled());
    CHECK(b->disabled());
    REQUIRE(w.history().undo());
    CHECK(a->disabled());
    CHECK_FALSE(b->disabled());
    // Ctrl+D still duplicates.
    const std::size_t before = w.graph().nodes().size();
    press(w.view(), Qt::Key_D, Qt::ControlModifier);
    CHECK(w.graph().nodes().size() == before + 2);
    // The Edit menu entry.
    QAction* menu = w.findChild<QAction*>("toggleDisabled");
    REQUIRE(menu);
    w.scene()->selectNodes({b});
    menu->trigger();
    CHECK(b->disabled());
}

TEST_CASE("Disable: the panel's checkbox", "[disable]") {
    tc::app::MainWindow w;
    w.resize(1400, 900);
    w.show();
    auto* e = dynamic_cast<tc::nodes::Expression*>(w.scene()->createNode("Expression", {}));
    REQUIRE(e);
    auto* panel = w.properties()->open(e);
    REQUIRE(panel);
    QCheckBox* box = panel->disableBox();
    REQUIRE(box);
    CHECK(box->objectName() == "disable");
    CHECK_FALSE(box->isChecked());
    box->setChecked(true);
    CHECK(e->disabled());
    e->setDisabled(false);  // the node changed elsewhere: the box follows
    QCoreApplication::processEvents();
    CHECK_FALSE(box->isChecked());
}
