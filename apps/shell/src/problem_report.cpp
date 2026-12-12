#include "problem_report.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cstdio>
#include <deque>
#include <mutex>

#include "remotewm/base/log.h"

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
std::mutex g_ringMutex;
std::deque<QString> g_ring;
std::size_t g_ringMax = 0;

void pushLine(const QString& line) {
    std::lock_guard lock(g_ringMutex);
    if (g_ringMax == 0)
        return;
    g_ring.push_back(line.left(2048));
    while (g_ring.size() > g_ringMax)
        g_ring.pop_front();
}

QtMessageHandler g_previousQtHandler = nullptr;
void qtMessage(QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
    static const char* names[] = {"debug", "warning", "critical", "fatal", "info"};
    const int t = static_cast<int>(type);
    pushLine(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs) + S(" qt.") +
             QString::fromLatin1(t >= 0 && t <= 4 ? names[t] : "?") + S(" ") + msg);
    if (g_previousQtHandler)
        g_previousQtHandler(type, ctx, msg);
}

bool writeFile(const QString& path, const QByteArray& data) {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return f.write(data) == data.size() && f.commit();
}
}  // namespace

void ProblemReporter::installLogRing(std::size_t maxLines) {
    {
        std::lock_guard lock(g_ringMutex);
        g_ringMax = maxLines;
    }
    remotewm::log::setSink([](remotewm::log::Level, std::string_view, std::string_view, const std::string& line) {
        std::fputs((line + "\n").c_str(), stderr);
        pushLine(QString::fromStdString(line));
    });
    g_previousQtHandler = qInstallMessageHandler(qtMessage);
}

QStringList ProblemReporter::recentLogLines() {
    std::lock_guard lock(g_ringMutex);
    return QStringList(g_ring.begin(), g_ring.end());
}

QString ProblemReporter::redact(QString text, std::vector<std::pair<QString, QString>> redactions) {
    std::sort(redactions.begin(), redactions.end(),
              [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    for (const auto& [from, to] : redactions)
        if (from.size() >= 3)  // shorter strings are not identifying and would mangle JSON
            text.replace(from, to, Qt::CaseInsensitive);
    return text;
}

ProblemReporter::ProblemReporter(Sources sources, QObject* parent) : QObject(parent), m_src(std::move(sources)) {
    if (m_src.baseDir.isEmpty())
        m_src.baseDir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + S("/remotewm/reports");
}

void ProblemReporter::reset() {
    if (m_state == S("collecting"))
        return;
    m_state.clear();
    m_detail.clear();
    m_contents.clear();
    emit changed();
}

void ProblemReporter::openFolder() const {
    if (!m_folder.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(m_folder));
}

void ProblemReporter::collect(bool includeNames, bool screenshot, const QString& note) {
    if (m_state == S("collecting"))
        return;
    m_state = S("collecting");
    m_detail = S("Collecting…");
    m_contents.clear();
    m_archive.clear();
    emit changed();

    const QString stamp = QDateTime::currentDateTime().toString(S("yyyyMMdd-HHmmss"));
    m_folder = m_src.baseDir;
    m_dir = m_src.baseDir + S("/report-") + stamp;
    if (!QDir().mkpath(m_dir)) {
        finish(false, S("Cannot create ") + m_dir);
        return;
    }
    QFile::setPermissions(m_src.baseDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    QFile::setPermissions(m_dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    const auto redactions =
        m_src.redactions ? m_src.redactions(includeNames) : std::vector<std::pair<QString, QString>>{};
    auto add = [this](const QString& name, const QByteArray& data) {
        if (writeFile(m_dir + QLatin1Char('/') + name, data))
            m_contents << name;
    };
    QJsonObject manifest{
        {S("format"), S("remotewm-problem-report/1")},
        {S("created"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {S("names_included"), includeNames},
        {S("screenshot_included"), screenshot},
        {S("redaction"),
         includeNames ? S("no passwords, keys, codes, clipboard contents or keystrokes; addresses and user names "
                          "replaced; machine names kept (ticked by the user)")
                      : S("no passwords, keys, codes, clipboard contents or keystrokes; machine names, host names, "
                          "addresses and user names replaced by aliases")}};
    if (!note.trimmed().isEmpty())
        manifest.insert(S("note"), redact(note.trimmed().left(4000), redactions));
    add(S("shell.log"), redact(recentLogLines().join(QLatin1Char('\n')), redactions).toUtf8() + "\n");
    if (m_src.shellState)
        add(S("shell-state.json"),
            redact(QString::fromUtf8(QJsonDocument(m_src.shellState()).toJson(QJsonDocument::Indented)), redactions)
                .toUtf8());
    if (m_src.versions)
        add(S("versions.json"), QJsonDocument(m_src.versions()).toJson(QJsonDocument::Indented));
    if (screenshot && m_src.screenshot) {
        const QImage img = m_src.screenshot();
        if (!img.isNull() && img.save(m_dir + S("/screenshot.png"))) {
            QFile::setPermissions(m_dir + S("/screenshot.png"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            m_contents << S("screenshot.png");
        }
    }
    add(S("manifest.json"), QJsonDocument(manifest).toJson(QJsonDocument::Indented));

    if (m_src.cliPath.isEmpty() || !QFileInfo(m_src.cliPath).isExecutable()) {
        m_detail = S("remotewm CLI not found: core logs not included");
        archive();
        return;
    }
    m_cli = new QProcess(this);
    QStringList args;
    if (!m_src.coreSocket.isEmpty())
        args << S("--socket") << m_src.coreSocket;
    args << S("diagnostics") << S("collect") << S("--output") << (m_dir + S("/core-diagnostics.zip"));
    if (includeNames)
        args << S("--include-names");
    m_cli->setProcessChannelMode(QProcess::MergedChannels);
    connect(m_cli, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) {
        const QByteArray out = m_cli->readAll();
        m_cli->deleteLater();
        m_cli = nullptr;
        if (st == QProcess::NormalExit && code == 0 && QFileInfo::exists(m_dir + S("/core-diagnostics.zip"))) {
            QFile::setPermissions(m_dir + S("/core-diagnostics.zip"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            m_contents << S("core-diagnostics.zip");
        } else {
            // Core not running (or too old): say so in the bundle; the shell part is still useful.
            writeFile(m_dir + S("/core-diagnostics-error.txt"), out.left(4096));
            m_contents << S("core-diagnostics-error.txt");
            m_detail =
                S("remotewm-core did not answer: its logs are not included (journalctl --user -u remotewm-core)");
        }
        archive();
    });
    connect(m_cli, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || !m_cli)
            return;
        m_cli->deleteLater();
        m_cli = nullptr;
        m_detail = S("cannot run the remotewm CLI: core logs not included");
        archive();
    });
    m_cli->start(m_src.cliPath, args);
    QTimer::singleShot(30000, this, [this] {
        if (m_cli)
            m_cli->kill();
    });
}

void ProblemReporter::archive() {
    // One file to attach: report-<stamp>.tar.gz next to the folder (tar exists on every supported desktop; the
    // folder stays when it does not).
    const QFileInfo dir(m_dir);
    auto* tar = new QProcess(this);
    tar->setWorkingDirectory(dir.absolutePath());
    const QString out = dir.absoluteFilePath() + S(".tar.gz");
    connect(tar, &QProcess::finished, this, [this, tar, out](int code, QProcess::ExitStatus st) {
        tar->deleteLater();
        const bool ok = st == QProcess::NormalExit && code == 0 && QFileInfo::exists(out);
        if (ok)
            QFile::setPermissions(out, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        m_archive = ok ? out : m_dir;
        finish(true, m_detail == S("Collecting…") ? QString() : m_detail);
    });
    connect(tar, &QProcess::errorOccurred, this, [this, tar](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        tar->deleteLater();
        m_archive = m_dir;
        finish(true, m_detail == S("Collecting…") ? QString() : m_detail);
    });
#ifdef _WIN32
    const auto archiver = QDir(qEnvironmentVariable("SystemRoot")).filePath(S("System32/tar.exe"));
#else
    const auto archiver = S("tar");
#endif
    tar->start(archiver, {S("-czf"), out, dir.fileName()});
}

void ProblemReporter::finish(bool ok, const QString& detail) {
    m_state = ok ? S("done") : S("failed");
    m_detail = detail;
    remotewm::log::info("shell.report", ok ? "report.written" : "report.failed",
                        {{"files", static_cast<int>(m_contents.size())}});
    emit changed();
    emit finished(ok, m_archive);
}
