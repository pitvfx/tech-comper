#include <QApplication>

#include "tc/app/gpu_display.h"

#include "tc/app/main_window.h"
#include "tc/app/theme.h"

int main(int argc, char** argv) {
    tc::app::GpuDisplay::prepareApplication();  // shared OpenGL contexts, before the application
    QApplication app(argc, argv);
    QApplication::setApplicationName("tech-comper");
    QApplication::setOrganizationName("tech-comper");  // QSettings: the Script Editor's text, recent scripts
    tc::app::useDarkTheme(app);
    tc::app::MainWindow window;
    window.runStartupScript();  // $TC_STARTUP or ~/.tech-comper/startup.py
    // `tech-comper scene.tcs` opens it.
    const QStringList args = QApplication::arguments();
    if (args.size() > 1) window.openFile(args.at(1));
    window.show();
    return QApplication::exec();
}
