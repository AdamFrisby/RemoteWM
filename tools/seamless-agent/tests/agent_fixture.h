// Shared fixture: Xvfb + openbox + clients + remotewm-seamless-agent (integration tests, label: integration).
#pragma once
#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/seamless/agent_client.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/seamless/tracker.h"

namespace remotewm::seamless::testing_support {

inline pid_t spawn(const std::vector<std::string>& argv, const std::string& display, int in = -1, int out = -1) {
    const pid_t pid = fork();
    if (pid != 0)
        return pid;
    if (!display.empty())
        setenv("DISPLAY", display.c_str(), 1);
    if (in >= 0)
        dup2(in, STDIN_FILENO);
    const int nul = open("/dev/null", O_WRONLY);
    dup2(out >= 0 ? out : nul, STDOUT_FILENO);
    if (!getenv("REMOTEWM_TEST_VERBOSE"))
        dup2(nul, STDERR_FILENO);
    for (int fd = 3; fd < 256; ++fd)
        close(fd);
    std::vector<char*> args;
    for (const auto& a : argv)
        args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    execvp(args[0], args.data());
    _exit(127);
}

inline void reap(pid_t pid) {
    if (pid <= 0)
        return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        if (waitpid(pid, nullptr, WNOHANG) != 0)
            return;
        usleep(20000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
}

inline bool haveProgram(const char* name) {
    return std::system((std::string("command -v ") + name + " >/dev/null 2>&1").c_str()) == 0;
}

class AgentFixture : public ::testing::Test {
protected:
    void SetUp() override {
        for (const char* p : {"Xvfb", "openbox", "xterm"})
            if (!haveProgram(p))
                GTEST_SKIP() << p << " not installed";
        int displayPipe[2];
        ASSERT_EQ(pipe(displayPipe), 0);
        // -displayfd picks a free display number and tells us once the server is ready.
        const pid_t pid = fork();
        if (pid == 0) {
            dup2(displayPipe[1], 3);
            for (int fd = 4; fd < 256; ++fd)
                close(fd);
            const int nul = open("/dev/null", O_WRONLY);
            dup2(nul, STDERR_FILENO);
            execlp("Xvfb", "Xvfb", "-displayfd", "3", "-screen", "0", "1280x800x24", "-nolisten", "tcp",
                   static_cast<char*>(nullptr));
            _exit(127);
        }
        xvfb_ = pid;
        close(displayPipe[1]);
        pollfd p{displayPipe[0], POLLIN, 0};
        ASSERT_GT(poll(&p, 1, 15000), 0) << "Xvfb did not start";
        char buf[16] = {};
        ASSERT_GT(read(displayPipe[0], buf, sizeof buf - 1), 0);
        close(displayPipe[0]);
        display_ = ":" + std::to_string(std::atoi(buf));
        openbox_ = spawn({"openbox"}, display_);
        usleep(500 * 1000);
    }

    void TearDown() override {
        if (toAgent_ >= 0)
            close(toAgent_);
        if (fromAgent_ >= 0)
            close(fromAgent_);
        reap(agent_);
        for (pid_t p : clients_)
            reap(p);
        reap(openbox_);
        reap(xvfb_);
    }

    pid_t xterm(const std::string& title, const std::string& geometry, const std::string& bg = "white") {
        const pid_t p = spawn({"xterm", "-T", title, "-geometry", geometry, "-bg", bg, "-e", "sleep", "600"}, display_);
        clients_.push_back(p);
        return p;
    }

    void startAgent() {
        int in[2], out[2];
        ASSERT_EQ(pipe(in), 0);
        ASSERT_EQ(pipe(out), 0);
        agent_ = spawn({REMOTEWM_AGENT_PATH, "--stdio"}, display_, in[0], out[1]);
        close(in[0]);
        close(out[1]);
        toAgent_ = in[1];
        fromAgent_ = out[0];
    }

    void send(const Request& r) {
        const std::string line = encode(r);
        ASSERT_EQ(write(toAgent_, line.data(), line.size()), static_cast<ssize_t>(line.size()));
    }

    // Pumps agent messages into the model until pred() holds. Every line must parse: the agent's own
    // output has to satisfy the strict controller-side parser.
    bool waitFor(const std::function<bool()>& pred, int timeoutMs = 10000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            while (auto line = framer_.next()) {
                auto msg = parseAgentMessage(*line);
                if (!msg) {
                    ADD_FAILURE() << "agent sent unparsable line: " << msg.error().message << "\n" << *line;
                    return false;
                }
                if (!gotHello_ && !std::holds_alternative<Hello>(*msg))
                    ADD_FAILURE() << "the agent's first line must be its hello, got: " << *line;
                if (auto* h = std::get_if<Hello>(&*msg)) {
                    hello_ = *h;
                    gotHello_ = true;
                } else if (auto* s = std::get_if<DesktopSnapshot>(&*msg)) {
                    ++snapshots_;
                    tracker_.applySnapshot(*s);
                } else if (auto* a = std::get_if<WindowAdded>(&*msg)) {
                    ++added_;
                    tracker_.upsert(a->window);
                } else if (auto* c = std::get_if<WindowChanged>(&*msg)) {
                    tracker_.upsert(c->window);
                } else if (auto* r = std::get_if<WindowRemoved>(&*msg)) {
                    ++removed_;
                    tracker_.remove(r->id);
                } else if (auto* res = std::get_if<RequestResult>(&*msg)) {
                    results_[res->req] = *res;
                }
            }
            if (pred())
                return true;
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count();
            if (left <= 0)
                return false;
            pollfd p{fromAgent_, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(left)) <= 0)
                return false;
            char buf[65536];
            const ssize_t n = read(fromAgent_, buf, sizeof buf);
            if (n <= 0)
                return false;
            if (!framer_.feed(std::string_view(buf, static_cast<std::size_t>(n))))
                return false;
        }
    }

    const TrackedWindow* byTitle(const std::string& title) const {
        for (const auto& [_, t] : tracker_.windows())
            if (t.window.title == title && t.role == SurfaceRole::TopLevel)
                return &t;
        return nullptr;
    }

    std::string describeAll() const {
        std::string s;
        for (const auto& [id, t] : tracker_.windows())
            s += std::to_string(id) + " '" + t.window.title + "' " + std::to_string(t.window.rect.x) + "," +
                 std::to_string(t.window.rect.y) + " " + std::to_string(t.window.rect.w) + "x" +
                 std::to_string(t.window.rect.h) + " stack=" + std::to_string(t.window.stacking) +
                 (t.window.state.focused ? " focused" : "") + (t.window.state.occluded ? " occluded" : "") +
                 (t.window.state.minimised ? " minimised" : "") + "\n";
        return s;
    }

    std::string display_;
    pid_t xvfb_ = -1, openbox_ = -1, agent_ = -1;
    std::vector<pid_t> clients_;
    int toAgent_ = -1, fromAgent_ = -1;
    LineFramer framer_;
    WindowTracker tracker_{remotewm::SessionId::generate(), remotewm::EndpointId::generate()};
    std::map<std::uint64_t, RequestResult> results_;
    Hello hello_;
    bool gotHello_ = false;
    int snapshots_ = 0, added_ = 0, removed_ = 0;
};

}  // namespace remotewm::seamless::testing_support
