#include <QApplication>
#include <QLabel>

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QLabel window("tech-comper");
    window.setAlignment(Qt::AlignCenter);
    window.resize(1280, 720);
    window.show();
    return app.exec();
}
