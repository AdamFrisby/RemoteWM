// "Report a problem" (support.report): bundles what a maintainer needs to understand a failure into one archive
// under $XDG_DATA_HOME/remotewm/reports/:
//   shell.log            recent remotewm-shell log lines (in-memory ring), redacted
//   shell-state.json     the shell's view: displays, mode, endpoint rows (state / kind / errors), input capabilities
//   versions.json        shell / Qt / OS / desktop / session type / screens
//   screenshot.png       the shell's windows (optional: they show remote screens)
//   core-diagnostics.zip `remotewm diagnostics collect`: core + worker logs, counters, sessions, audit (redacted by
//                        core: host names, addresses, user names -> aliases unless names are included)
// Never contains passwords, keys, one-time codes, clipboard contents or keystrokes. Machine names and addresses are
// replaced by aliases unless the user ticks "include machine names".
#pragma once
#include <QImage>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <utility>
#include <vector>

class QProcess;

class ProblemReporter : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY changed)  // "" | "collecting" | "done" | "failed"
    Q_PROPERTY(QString archivePath READ archivePath NOTIFY changed)
    Q_PROPERTY(QString folder READ folder NOTIFY changed)
    Q_PROPERTY(QString detail READ detail NOTIFY changed)
    Q_PROPERTY(QStringList contents READ contents NOTIFY changed)

public:
    struct Sources {
        std::function<QImage()> screenshot;
        std::function<QJsonObject()> shellState;
        std::function<QJsonObject()> versions;
        // Strings that identify machines or people (endpoint names, hosts, user names): replaced unless the user
        // includes names. Hosts / user names are always replaced.
        std::function<std::vector<std::pair<QString, QString>>(bool includeNames)> redactions;
        QString cliPath;     // remotewm CLI ("" = no core part)
        QString coreSocket;  // passed to the CLI ("" = its default)
        QString baseDir;     // default: $XDG_DATA_HOME/remotewm/reports
    };
    explicit ProblemReporter(Sources sources, QObject* parent = nullptr);

    QString state() const { return m_state; }
    QString archivePath() const { return m_archive; }
    QString folder() const { return m_folder; }
    QString detail() const { return m_detail; }
    QStringList contents() const { return m_contents; }

    // Starts collecting (asynchronous: the core part runs the CLI). `note` is the user's own description.
    Q_INVOKABLE void collect(bool includeNames, bool screenshot, const QString& note);
    Q_INVOKABLE void reset();
    Q_INVOKABLE void openFolder() const;

    // The shell's own log ring (installed by main): every remotewm::log line and Qt message of this process.
    static void installLogRing(std::size_t maxLines = 2000);
    static QStringList recentLogLines();
    // Applies `redactions` (longest first) to `text`.
    static QString redact(QString text, std::vector<std::pair<QString, QString>> redactions);

signals:
    void changed();
    void finished(bool ok, const QString& archivePath);

private:
    void finish(bool ok, const QString& detail);
    void archive();
    Sources m_src;
    QString m_state, m_archive, m_folder, m_detail, m_dir;
    QStringList m_contents;
    QProcess* m_cli = nullptr;
};
