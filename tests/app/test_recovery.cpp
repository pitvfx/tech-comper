// Autosave, opening a scene with a newer autosave, crash reports and recovery after a crash
// (the crash tests run the app: build/<preset>/bin/tech-comper --crash-test=...).
#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QPushButton>
#include <QThread>

#include <filesystem>
#include <random>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/recovery.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/scene/scene_file.h"

namespace fs = std::filesystem;
using tc::app::MainWindow;
namespace recovery = tc::app::recovery;

namespace {

QString tempDir(const char* tag) {
    const fs::path dir = fs::temp_directory_path() / (std::string(tag) + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    return QString::fromStdString(dir.string());
}

// A scene file with one Expression named `name`.
QString writeScene(const QString& dir, const QString& file, const char* name) {
    tc::graph::Graph g;
    auto* e = &g.create<tc::nodes::Expression>();
    g.rename(*e, name);
    e->setSource("out = vec4(0.5);");
    const QString path = QDir(dir).filePath(file);
    REQUIRE(tc::scene::saveFile(path.toStdString(), g, {}).empty());
    return path;
}

bool waitFor(const std::function<bool()>& done, int ms) {
    QElapsedTimer t;
    t.start();
    while (!done()) {
        if (t.elapsed() > ms) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return true;
}

}  // namespace

TEST_CASE("Autosave: written when the scene changed, removed when saved", "[app][autosave]") {
    const QString dir = tempDir("tc_autosave_");
    const QString scene = writeScene(dir, "shot.tcs", "grade");
    MainWindow w;
    w.setAutosaveIntervalMs(0);  // by hand first
    REQUIRE(w.openFile(scene, true));
    const QString autosave = w.autosavePath();
    CHECK(autosave.startsWith(recovery::autosaveDir()));
    CHECK(QFileInfo(autosave).fileName().startsWith("shot."));
    CHECK_FALSE(w.autosaveNow());  // nothing changed
    CHECK_FALSE(QFileInfo::exists(autosave));

    tc::graph::Node* n = w.graph().find("grade");
    REQUIRE(n);
    w.graph().rename(*n, "grade_edited");
    QCoreApplication::processEvents();
    REQUIRE(w.isModified());
    CHECK(w.autosaveNow());
    REQUIRE(QFileInfo::exists(autosave));
    CHECK_FALSE(w.autosaveNow());  // no change since
    {
        tc::graph::Graph g;
        REQUIRE(tc::scene::loadFile(autosave.toStdString(), g).ok);
        CHECK(g.find("grade_edited"));
    }
    // The scene file itself is untouched.
    {
        tc::graph::Graph g;
        REQUIRE(tc::scene::loadFile(scene.toStdString(), g).ok);
        CHECK(g.find("grade"));
    }

    // The timer writes it after the next change.
    w.setAutosaveIntervalMs(30);
    w.graph().rename(*n, "grade_again");
    QFile::remove(autosave);
    CHECK(waitFor([&] { return QFileInfo::exists(autosave); }, 3000));

    // Saving removes it; so does undo back to the saved state.
    REQUIRE(w.saveFile(scene, true));
    CHECK_FALSE(QFileInfo::exists(autosave));
    w.setAutosaveIntervalMs(0);
    w.graph().rename(*n, "once_more");
    QCoreApplication::processEvents();
    REQUIRE(w.autosaveNow());
    REQUIRE(QFileInfo::exists(autosave));
    w.undo();
    QCoreApplication::processEvents();
    CHECK_FALSE(w.isModified());
    CHECK_FALSE(QFileInfo::exists(autosave));

    // An untitled scene autosaves under this session's name; New removes it.
    w.setRecoverPrompt([](const QString&, const QString&) { return MainWindow::Recover::Saved; });
    w.newScene();
    const QString untitled = w.autosavePath();
    CHECK(QFileInfo(untitled).fileName().startsWith("untitled."));
    w.scene()->createNode("Expression", QPointF(0, 0));
    QCoreApplication::processEvents();
    REQUIRE(w.autosaveNow());
    CHECK(QFileInfo::exists(untitled));
    // Saving it under a name removes the untitled autosave.
    REQUIRE(w.saveFile(QDir(dir).filePath("named.tcs"), true));
    CHECK_FALSE(QFileInfo::exists(untitled));

    // The setting is kept between sessions; 0 turns the timer off.
    const int before = w.autosaveSeconds();
    w.setAutosaveSeconds(120);
    {
        MainWindow other;
        CHECK(other.autosaveSeconds() == 120);
    }
    w.setAutosaveSeconds(before);
}

TEST_CASE("Autosave: opening a scene with a newer autosave offers it", "[app][autosave]") {
    const QString dir = tempDir("tc_recover_");
    const QString scene = writeScene(dir, "comp.tcs", "saved_version");
    const QString autosave = recovery::autosavePathFor(scene, QString());
    QDir().mkpath(QFileInfo(autosave).path());
    QThread::msleep(1100);  // file times: the autosave is newer
    {
        tc::graph::Graph g;
        auto* e = &g.create<tc::nodes::Expression>();
        g.rename(*e, "autosaved_version");
        REQUIRE(tc::scene::saveFile(autosave.toStdString(), g, {}).empty());
    }

    MainWindow w;
    w.setAutosaveIntervalMs(0);
    int asked = 0;
    MainWindow::Recover answer = MainWindow::Recover::Saved;
    w.setRecoverPrompt([&](const QString& s, const QString& a) {
        ++asked;
        CHECK(s == scene);
        CHECK(a == autosave);
        return answer;
    });

    SECTION("Open the saved file: the autosave stays") {
        REQUIRE(w.openFile(scene, true));
        CHECK(asked == 1);
        CHECK(w.graph().find("saved_version"));
        CHECK_FALSE(w.isModified());
        CHECK(QFileInfo::exists(autosave));
    }
    SECTION("Open the saved file and delete the autosave") {
        answer = MainWindow::Recover::SavedDiscard;
        REQUIRE(w.openFile(scene, true));
        CHECK(w.graph().find("saved_version"));
        CHECK_FALSE(QFileInfo::exists(autosave));
    }
    SECTION("Recover: the autosave as unsaved changes to the scene") {
        answer = MainWindow::Recover::Autosave;
        REQUIRE(w.openFile(scene, true));
        CHECK(w.graph().find("autosaved_version"));
        CHECK(w.currentFile() == scene);
        CHECK(w.isModified());
        CHECK(w.windowTitle() == "comp.tcs* - tech-comper");
        // Saving writes the recovered scene to the file and removes the autosave.
        REQUIRE(w.saveFile(scene, true));
        CHECK_FALSE(QFileInfo::exists(autosave));
        tc::graph::Graph g;
        REQUIRE(tc::scene::loadFile(scene.toStdString(), g).ok);
        CHECK(g.find("autosaved_version"));
    }
    SECTION("An autosave older than the file isn't offered") {
        QThread::msleep(1100);
        writeScene(dir, "comp.tcs", "newer_file");
        REQUIRE(w.openFile(scene, true));
        CHECK(asked == 0);
        CHECK(w.graph().find("newer_file"));
    }
}

#if !defined(_WIN32)
TEST_CASE("Crash reports: the app writes one and the next start offers the autosave", "[app][crash]") {
    const QByteArray oldDir = qgetenv("TC_APP_DIR");
    const char* kinds[][2] = {{"segv", "SIGSEGV"}, {"abort", "SIGABRT"}, {"throw", "crash test: an uncaught exception"}};
    for (const auto& kind : kinds) {
        INFO(kind[0]);
        const QString appDir = tempDir("tc_crash_");
        const QString scene = writeScene(appDir, "crashing.tcs", "unsaved");

        QProcess app;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("TC_APP_DIR", appDir);
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.insert("TC_NO_GPU", "1");
        env.insert("ASAN_OPTIONS", "detect_leaks=0:handle_segv=1:handle_abort=0");
        app.setProcessEnvironment(env);
        app.start(TC_APP_EXE, {scene, QString("--crash-test=%1").arg(kind[0])});
        REQUIRE(app.waitForStarted(20000));
        REQUIRE(app.waitForFinished(120000));
        const QString err = QString::fromLocal8Bit(app.readAllStandardError());
        INFO(err.toStdString());
        CHECK((app.exitStatus() == QProcess::CrashExit || app.exitCode() != 0));
        CHECK(err.contains("crash report: "));

        // The report.
        const QStringList reports = QDir(QDir(appDir).filePath("crashes")).entryList({"crash-*.txt"}, QDir::Files);
        REQUIRE(reports.size() == 1);
        QFile f(QDir(QDir(appDir).filePath("crashes")).filePath(reports.front()));
        REQUIRE(f.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(f.readAll());
        CHECK(text.startsWith("tech-comper crash report"));
        CHECK(text.contains("Version:  "));
        CHECK(text.contains("commit "));
        CHECK(text.contains("System:   "));
        CHECK(text.contains(kind[1]));
        CHECK(text.contains("Stack (innermost first):"));
        CHECK(text.contains("main"));  // symbol names: the stack is symbolised (glibc "(main+0x..)", macOS "main + ..")
        // (An exception's catch block is GCC's ".cold" clone, a local symbol without a name in the
        // trace; addr2line resolves its offset.)
        if (std::string(kind[0]) != "throw") CHECK(text.contains("crashForTest"));
        CHECK(text.contains(scene));            // the state: the scene that was open

        // The next start finds the session, its report and its autosave.
        qputenv("TC_APP_DIR", appDir.toLocal8Bit());
        const std::vector<recovery::CrashedSession> crashed = recovery::crashedSessions();
        REQUIRE(crashed.size() == 1);
        const recovery::CrashedSession& s = crashed.front();
        CHECK(s.scene == scene);
        CHECK(QFileInfo::exists(s.report));
        REQUIRE(QFileInfo::exists(s.autosave));

        // The dialog offers Recover and the report; Recover opens the autosave as changes.
        recovery::CrashDialog dialog(s, 0);
        CHECK(dialog.findChild<QPushButton*>("recover"));
        CHECK(dialog.findChild<QPushButton*>("copyReport"));
        CHECK(dialog.findChild<QPushButton*>("openReportFolder"));
        MainWindow w;
        w.setAutosaveIntervalMs(0);
        REQUIRE(w.recoverAutosave(s.autosave, s.scene));
        CHECK(w.graph().find("unsaved"));
        CHECK(w.currentFile() == scene);
        CHECK(w.isModified());
        recovery::forget(s);
        CHECK(recovery::crashedSessions().empty());
    }
    qputenv("TC_APP_DIR", oldDir);
}
#endif
