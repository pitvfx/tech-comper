#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QTimer>

#include "tc/app/crash_handler.h"
#include "tc/app/gpu_display.h"
#include "tc/app/main_window.h"
#include "tc/app/recovery.h"
#include "tc/app/theme.h"

int main(int argc, char** argv) {
    tc::app::GpuDisplay::prepareApplication();  // shared OpenGL contexts, before the application
    QApplication app(argc, argv);
    QApplication::setApplicationName("tech-comper");
    QApplication::setOrganizationName("tech-comper");  // QSettings: the Script Editor's text, recent scripts, autosave
    QApplication::setWindowIcon(QIcon(":/icons/tech-comper.png"));
    QGuiApplication::setDesktopFileName("tech-comper");  // Wayland: the launcher entry, tech-comper.desktop
    tc::app::useDarkTheme(app);
    namespace recovery = tc::app::recovery;

    // `--crash-test=segv|abort|throw` (tests only): crash on purpose once the window is up, after
    // an autosave.
    QStringList args = QApplication::arguments();
    QString crashTest;
    for (int i = 1; i < args.size(); ++i)
        if (args[i].startsWith("--crash-test=")) {
            crashTest = args[i].mid(13);
            args.removeAt(i--);
        }

    // Sessions that didn't quit normally, looked for before this one's record exists. Then crash
    // reports and this session's record (its scene and autosave, for the next start).
    const std::vector<recovery::CrashedSession> crashed =
        crashTest.isEmpty() ? recovery::crashedSessions() : std::vector<recovery::CrashedSession>{};
    QDir().mkpath(recovery::crashDir());
    const QString report = QDir(recovery::crashDir())
                               .filePath(QString("crash-%1-%2.txt").arg(QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss")).arg(QCoreApplication::applicationPid()));
    tc::app::crash::install(QFile::encodeName(report).toStdString());
    recovery::SessionRecord::instance().start(report);

    tc::app::MainWindow window;
    window.runStartupScript();  // $TC_STARTUP or ~/.tech-comper/startup.py
    // `tech-comper scene.tcs` opens it.
    if (args.size() > 1) window.openFile(args.at(1));
    window.show();
    if (!crashed.empty()) {
        QTimer::singleShot(0, &window, [&window, crashed] {
            recovery::CrashDialog dialog(crashed.front(), static_cast<int>(crashed.size()) - 1, &window);
            for (const recovery::CrashedSession& s : crashed) recovery::forget(s);
            if (dialog.exec() == recovery::CrashDialog::kRecover) window.recoverAutosave(dialog.session().autosave, dialog.session().scene);
        });
    }
    if (!crashTest.isEmpty()) {
        QTimer::singleShot(200, &window, [&window, crashTest] {
            window.autosaveNow(true);
            tc::app::crash::crashForTest(crashTest.toStdString());
        });
    }
    const int code = QApplication::exec();
    recovery::SessionRecord::instance().finish();
    return code;
}
