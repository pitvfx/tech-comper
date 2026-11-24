#include <QApplication>

#include "tc/app/main_window.h"
#include "tc/app/theme.h"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("tech-comper");
    tc::app::useDarkTheme(app);
    tc::app::MainWindow window;
    // `tech-comper scene.tcs` opens it.
    const QStringList args = QApplication::arguments();
    if (args.size() > 1) window.openFile(args.at(1));
    window.show();
    return QApplication::exec();
}
