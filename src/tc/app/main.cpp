#include <QApplication>

#include "tc/app/main_window.h"
#include "tc/app/theme.h"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("tech-comper");
    tc::app::useDarkTheme(app);
    tc::app::MainWindow window;
    window.show();
    return QApplication::exec();
}
