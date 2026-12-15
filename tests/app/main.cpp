// Catch2 with a QApplication, offscreen unless a platform is chosen.
#include <catch2/catch_session.hpp>

#include <QApplication>
#include <QDir>

#include "tc/app/gpu_display.h"

#include "tc/color/color.h"
#include "tc/expr/jit.h"

int main(int argc, char** argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    tc::app::GpuDisplay::prepareApplication();  // shared OpenGL contexts, before the application
    QApplication app(argc, argv);
    // Settings of their own: tests never read or write the user's (Script Editor text, ...).
    QApplication::setOrganizationName("tech-comper-tests");
    QApplication::setApplicationName("tc_app_tests");
    // Autosaves, crash reports and session records of their own, never in ~/.tech-comper.
    if (qEnvironmentVariableIsEmpty("TC_APP_DIR"))
        qputenv("TC_APP_DIR", QDir::temp().filePath(QString("tc_app_tests_%1").arg(QCoreApplication::applicationPid())).toLocal8Bit());
    // The built-in sRGB config, so displayed values are the exact sRGB curve whatever $OCIO says;
    // colour tests choose their config themselves.
    tc::color::Config::setCurrent(tc::color::Config::builtinSrgb());
#if defined(TC_HAS_JIT)
    tc::expr::jitSetDiskCache("");  // tests compile what they check: no disk cache of kernels
#endif
    return Catch::Session().run(argc, argv);
}
