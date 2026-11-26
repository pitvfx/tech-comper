#pragma once

#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>

#include "tc/app/viewer_widget.h"

// The viewer renders in the background: runs the event loop (coalesced refreshes) and waits until
// the latest render is on screen.
inline void settle(tc::app::ViewerWidget& v) {
    QCoreApplication::processEvents();
    REQUIRE(v.waitForRender());
    QCoreApplication::processEvents();
}
