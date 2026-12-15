#pragma once

#include <QDateTime>
#include <QDialog>
#include <QString>

#include <vector>

// Autosave files, this process's session record and the crashed sessions found at startup.
//
// Folders under appDir() (~/.tech-comper, or $TC_APP_DIR): autosave/ (one file per open scene:
// <name>.<8 hex of its path>.tcs, untitled.<session>.tcs), crashes/ (crash-<date>-<time>-<pid>.txt)
// and sessions/ (<pid>.session: a running app's scene, autosave and report path; removed when it
// quits normally, so one whose process is gone crashed).
namespace tc::app::recovery {

QString appDir();
QString autosaveDir();
QString crashDir();
QString sessionDir();

// The autosave file of a scene file (absolute path) or, for an untitled scene, of this session.
QString autosavePathFor(const QString& sceneFile, const QString& untitledId);

// This process's record. start() writes it (main() calls it; tests don't), update() rewrites it
// when the scene or its autosave changes, finish() removes it on a normal exit. Without start()
// every call does nothing.
class SessionRecord {
public:
    static SessionRecord& instance();
    void start(const QString& reportPath);
    void update(const QString& scene, const QString& autosave);
    void finish();
    bool active() const { return !file_.isEmpty(); }
    const QString& id() const { return id_; }  // also names untitled autosaves

private:
    void write() const;
    QString file_, id_, report_, scene_, autosave_;
    QDateTime started_;
};

// A session that didn't quit normally.
struct CrashedSession {
    qint64 pid = 0;
    QDateTime started;
    QString scene;     // empty: untitled
    QString autosave;  // empty or missing: nothing to recover
    QString report;    // empty or missing: no report was written
    QString record;    // its sessions/ file
};

bool processAlive(qint64 pid);
// Records under sessionDir() whose process is gone, newest first.
std::vector<CrashedSession> crashedSessions();
// Removes the record (the autosave and report stay).
void forget(const CrashedSession& session);

// Shown at startup after a crash: what was open, the report (Copy report, Open folder) and
// Recover, which opens the autosave (result() == kRecover).
class CrashDialog : public QDialog {
    Q_OBJECT
public:
    static constexpr int kRecover = 2;
    CrashDialog(const CrashedSession& session, int others, QWidget* parent = nullptr);
    const CrashedSession& session() const { return session_; }

private:
    CrashedSession session_;
};

}  // namespace tc::app::recovery
