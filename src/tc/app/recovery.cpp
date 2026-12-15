#include "tc/app/recovery.h"

#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPushButton>
#include <QSaveFile>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace tc::app::recovery {

QString appDir() {
    const QByteArray env = qgetenv("TC_APP_DIR");
    if (!env.isEmpty()) return QString::fromLocal8Bit(env);
    return QDir::home().filePath(".tech-comper");
}
QString autosaveDir() { return QDir(appDir()).filePath("autosave"); }
QString crashDir() { return QDir(appDir()).filePath("crashes"); }
QString sessionDir() { return QDir(appDir()).filePath("sessions"); }

QString autosavePathFor(const QString& sceneFile, const QString& untitledId) {
    if (sceneFile.isEmpty()) return QDir(autosaveDir()).filePath(QString("untitled.%1.tcs").arg(untitledId));
    const QString abs = QFileInfo(sceneFile).absoluteFilePath();
    // A stable short id of the path: scenes with the same name in other folders don't collide.
    const QString hash = QString::fromLatin1(QCryptographicHash::hash(abs.toUtf8(), QCryptographicHash::Md5).toHex().left(8));
    return QDir(autosaveDir()).filePath(QString("%1.%2.tcs").arg(QFileInfo(abs).completeBaseName(), hash));
}

SessionRecord& SessionRecord::instance() {
    static SessionRecord record;
    return record;
}

void SessionRecord::start(const QString& reportPath) {
    QDir().mkpath(sessionDir());
    const qint64 pid = QCoreApplication::applicationPid();
    started_ = QDateTime::currentDateTime();
    id_ = QString("%1-%2").arg(started_.toString("yyyyMMdd-HHmmss")).arg(pid);
    report_ = reportPath;
    file_ = QDir(sessionDir()).filePath(QString("%1.session").arg(pid));
    write();
}

void SessionRecord::update(const QString& scene, const QString& autosave) {
    if (!active() || (scene == scene_ && autosave == autosave_)) return;
    scene_ = scene;
    autosave_ = autosave;
    write();
}

void SessionRecord::finish() {
    if (!active()) return;
    QFile::remove(file_);
    file_.clear();
}

void SessionRecord::write() const {
    QJsonObject o;
    o["pid"] = QCoreApplication::applicationPid();
    o["started"] = started_.toString(Qt::ISODate);
    o["scene"] = scene_;
    o["autosave"] = autosave_;
    o["report"] = report_;
    QSaveFile f(file_);
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(QJsonDocument(o).toJson());
    f.commit();
}

bool processAlive(qint64 pid) {
    if (pid <= 0) return false;
#if defined(_WIN32)
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return false;
    DWORD code = 0;
    const bool running = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return running;
#else
    return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

std::vector<CrashedSession> crashedSessions() {
    std::vector<CrashedSession> out;
    const QDir dir(sessionDir());
    const qint64 self = QCoreApplication::applicationPid();
    for (const QFileInfo& info : dir.entryInfoList({"*.session"}, QDir::Files)) {
        QFile f(info.filePath());
        if (!f.open(QIODevice::ReadOnly)) continue;
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        CrashedSession s;
        s.pid = static_cast<qint64>(o["pid"].toDouble());
        if (s.pid == self || processAlive(s.pid)) continue;
        s.started = QDateTime::fromString(o["started"].toString(), Qt::ISODate);
        s.scene = o["scene"].toString();
        s.autosave = o["autosave"].toString();
        s.report = o["report"].toString();
        s.record = info.filePath();
        out.push_back(s);
    }
    std::sort(out.begin(), out.end(), [](const CrashedSession& a, const CrashedSession& b) { return a.started > b.started; });
    return out;
}

void forget(const CrashedSession& session) {
    if (!session.record.isEmpty()) QFile::remove(session.record);
}

CrashDialog::CrashDialog(const CrashedSession& session, int others, QWidget* parent) : QDialog(parent), session_(session) {
    setWindowTitle("tech-comper didn't close normally");
    setObjectName("crashDialog");
    auto* layout = new QVBoxLayout(this);
    const QString scene = session.scene.isEmpty() ? "an untitled scene" : QFileInfo(session.scene).fileName();
    const bool canRecover = !session.autosave.isEmpty() && QFileInfo::exists(session.autosave);
    const bool hasReport = !session.report.isEmpty() && QFileInfo::exists(session.report);
    QString text = QString("<p>tech-comper stopped unexpectedly last time (started %1, working on %2).</p>")
                       .arg(session.started.toString("d MMM yyyy, HH:mm"), scene.toHtmlEscaped());
    if (canRecover)
        text += QString("<p>An autosave from %1 can be recovered. Recover opens it as an unsaved change to %2; "
                        "save to keep it.</p>")
                    .arg(QFileInfo(session.autosave).lastModified().toString("HH:mm:ss"), scene.toHtmlEscaped());
    else
        text += "<p>There is no autosave to recover.</p>";
    if (hasReport)
        text += QString("<p>A crash report was written:<br><code>%1</code><br>Attaching it to a GitHub issue helps fix the crash. "
                        "Nothing was sent anywhere.</p>")
                    .arg(QDir::toNativeSeparators(session.report).toHtmlEscaped());
    if (others > 0) text += QString("<p>%1 earlier session(s) also didn't close normally.</p>").arg(others);
    auto* label = new QLabel(text);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setMinimumWidth(460);
    layout->addWidget(label);

    auto* buttons = new QHBoxLayout;
    if (hasReport) {
        auto* copy = new QPushButton("Copy report");
        copy->setObjectName("copyReport");
        connect(copy, &QPushButton::clicked, this, [this] {
            QFile f(session_.report);
            if (f.open(QIODevice::ReadOnly)) QApplication::clipboard()->setText(QString::fromUtf8(f.readAll()));
        });
        auto* folder = new QPushButton("Open folder");
        folder->setObjectName("openReportFolder");
        connect(folder, &QPushButton::clicked, this,
                [this] { QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(session_.report).absolutePath())); });
        buttons->addWidget(copy);
        buttons->addWidget(folder);
    }
    buttons->addStretch(1);
    if (canRecover) {
        auto* recover = new QPushButton("Recover");
        recover->setObjectName("recover");
        recover->setDefault(true);
        connect(recover, &QPushButton::clicked, this, [this] { done(kRecover); });
        buttons->addWidget(recover);
    }
    auto* close = new QPushButton("Close");
    close->setObjectName("closeCrashDialog");
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    buttons->addWidget(close);
    layout->addLayout(buttons);
}

}  // namespace tc::app::recovery
