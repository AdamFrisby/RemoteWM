// Test rig shared by the seamless core tests (include after core_fixture.h).
#pragma once
#include <QFile>
#include <QMap>
#include <QProcess>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>

#include "core_fixture.h"

namespace remotewm_core_test {

// A private X desktop with its own remotewm-seamless-agent on a loopback TCP port: Xvfb + openbox +
// xterms. Nobody else can hold a controller slot or input on it, so tests on it are deterministic.
// The agent binary is `remotewm-seamless-agent` next to the test binary (configure `tools/seamless-agent`
// into the build) or REMOTEWM_SEAMLESS_AGENT_BIN.
class PrivateDesktop {
public:
    ~PrivateDesktop() { stop(); }
    static QString agentBinary() {
        const QString env = qEnvironmentVariable("REMOTEWM_SEAMLESS_AGENT_BIN");
        if (!env.isEmpty())
            return QFile::exists(env) ? env : QString();
        const QString local = QCoreApplication::applicationDirPath() + "/remotewm-seamless-agent";
        return QFile::exists(local) ? local : QString();
    }
    static bool available() { return !agentBinary().isEmpty() && have("Xvfb") && have("openbox") && have("xterm"); }
    static const char* missing() {
        return "needs Xvfb, openbox, xterm and remotewm-seamless-agent (next to the test binary, or "
               "REMOTEWM_SEAMLESS_AGENT_BIN)";
    }

    bool start() {
        // -displayfd picks a free display number and reports it once the server accepts clients.
        xvfb_.setProcessChannelMode(QProcess::SeparateChannels);
        xvfb_.setStandardErrorFile(QProcess::nullDevice());
        xvfb_.start("Xvfb", {"-displayfd", "1", "-screen", "0", "1280x800x24", "-nolisten", "tcp"});
        if (!xvfb_.waitForStarted(5000))
            return false;
        QByteArray line;
        if (!waitFor(
                [&] {
                    line += xvfb_.readAllStandardOutput();
                    return line.contains('\n');
                },
                15000))
            return false;
        env_ = QProcessEnvironment::systemEnvironment();
        env_.insert("DISPLAY", ":" + QString::fromLatin1(line.trimmed()));
        for (auto it = extraEnv_.begin(); it != extraEnv_.end(); ++it)
            env_.insert(it.key(), it.value());
        spawn("openbox", {});
        pump(600);  // the agent wants an EWMH window manager
        port_ = freePort();
        spawn(agentBinary(), {"--listen-tcp", QString::number(port_)});
        return waitFor([&] { return open(port_); }, 10000);
    }
    void xterm(const QString& title, const QString& geometry, const QString& command) {
        spawn("xterm", {"-T", title, "-geometry", geometry, "-e", "sh", "-c", command});
    }
    // Any long-running X client on this desktop (stopped with it), e.g. remotewm-dnd-target / remotewm-dnd-source.
    void app(const QString& program, const QStringList& args) { spawn(program, args); }
    static QString helper(const char* name) {
        const QString local = QCoreApplication::applicationDirPath() + "/" + QString::fromLatin1(name);
        return QFile::exists(local) ? local : QString();
    }
    quint16 port() const { return port_; }
    // Runs a short-lived X client on this desktop to completion; its exit code (-1: did not run).
    int run(const QString& program, const QStringList& args, int timeoutMs = 5000) {
        QProcess p;
        p.setProcessEnvironment(env_);
        p.setStandardOutputFile(QProcess::nullDevice());
        p.setStandardErrorFile(QProcess::nullDevice());
        p.start(program, args);
        if (!p.waitForStarted(3000))
            return -1;
        waitFor([&] { return p.state() == QProcess::NotRunning; }, timeoutMs);
        if (p.state() != QProcess::NotRunning) {
            p.kill();
            p.waitForFinished(1000);
            return -1;
        }
        return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    }
    static bool haveProgram(const char* name) { return have(name); }
    // Extra environment of everything on this desktop (the agent included). Call before start().
    void setEnv(const QString& key, const QString& value) { extraEnv_.insert(key, value); }
    void stop() {
        for (auto it = children_.rbegin(); it != children_.rend(); ++it) {
            (*it)->terminate();
            if (!(*it)->waitForFinished(3000))
                (*it)->kill();
            (*it)->waitForFinished(2000);
        }
        children_.clear();
        if (xvfb_.state() != QProcess::NotRunning) {
            xvfb_.terminate();
            if (!xvfb_.waitForFinished(5000))
                xvfb_.kill();
            xvfb_.waitForFinished(2000);
        }
    }

private:
    static bool have(const char* name) { return !QStandardPaths::findExecutable(QString::fromLatin1(name)).isEmpty(); }
    static quint16 freePort() {
        QTcpServer s;
        s.listen(QHostAddress::LocalHost, 0);
        return s.serverPort();
    }
    static bool open(quint16 port) {
        QTcpSocket s;
        s.connectToHost(QHostAddress::LocalHost, port);
        return s.waitForConnected(300);
    }
    void spawn(const QString& program, const QStringList& args) {
        auto p = std::make_unique<QProcess>();
        p->setProcessEnvironment(env_);
        p->setStandardOutputFile(QProcess::nullDevice());
        p->setStandardErrorFile(QProcess::nullDevice());
        p->start(program, args);
        p->waitForStarted(5000);
        children_.push_back(std::move(p));
    }
    QProcess xvfb_;
    QProcessEnvironment env_;
    QMap<QString, QString> extraEnv_;
    std::vector<std::unique_ptr<QProcess>> children_;
    quint16 port_ = 0;
};

}  // namespace remotewm_core_test
