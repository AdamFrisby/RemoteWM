#include "worker_sandbox.h"

#include <QProcess>

#ifdef _WIN32
#include <windows.h>

#include <memory>
#include <vector>

#include "remotewm/base/log.h"
#endif

namespace remotewm::core {

#ifndef _WIN32
QString workerExecutablePath(const QString& dir, const char* name) {
    return dir + QLatin1Char('/') + QLatin1String(name);
}
void prepareWorkerProcess(QProcess*) {}
#else
QString workerExecutablePath(const QString& dir, const char* name) {
    return dir + QLatin1Char('/') + QLatin1String(name) + QStringLiteral(".exe");
}

namespace {
// Everything the extended STARTUPINFO points at must live until CreateProcess returns; it is owned by the modifier
// (and therefore by the QProcess). The job handle lives until the worker has finished (closing a kill-on-close job
// kills its process).
struct LaunchState {
    HANDLE job = nullptr;
    std::vector<unsigned char> attrBuffer;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
    STARTUPINFOEXW si{};
    HANDLE inherit[3]{};
    DWORD64 mitigation = 0;
    DWORD childPolicy = 0;
    ~LaunchState() {
        if (attrs)
            ::DeleteProcThreadAttributeList(attrs);
        if (job)
            ::CloseHandle(job);
    }
};

HANDLE makeWorkerJob() {
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (!job)
        return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext{};
    ext.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                           JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
                                           JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    ext.BasicLimitInformation.ActiveProcessLimit = 1;
    ext.ProcessMemoryLimit = SIZE_T{4} << 30;  // 4 GiB: far above any session, a bound on a runaway decoder
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
                             JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_HANDLES |
                             JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                             JOB_OBJECT_UILIMIT_EXITWINDOWS;
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &ext, sizeof ext) ||
        !::SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui)) {
        ::CloseHandle(job);
        return nullptr;
    }
    return job;
}
}  // namespace

void prepareWorkerProcess(QProcess* proc) {
    auto state = std::make_shared<LaunchState>();
    state->job = makeWorkerJob();
    if (!state->job)
        log::warn("core", "worker.job_unavailable", {{"error", static_cast<std::uint64_t>(::GetLastError())}});
    // The job outlives CreateProcess: release it once the worker is gone.
    QObject::connect(proc, &QProcess::finished, proc, [state] {
        if (state->job) {
            ::CloseHandle(state->job);
            state->job = nullptr;
        }
    });
    proc->setCreateProcessArgumentsModifier([state](QProcess::CreateProcessArguments* args) {
        int count = 2;  // mitigation policy, child process policy
        if (state->job)
            ++count;
        // Only the stdio handles QProcess set up are inherited, nothing else core may hold inheritable.
        int handles = 0;
        if (args->inheritHandles && args->startupInfo && (args->startupInfo->dwFlags & STARTF_USESTDHANDLES)) {
            for (HANDLE h :
                 {args->startupInfo->hStdInput, args->startupInfo->hStdOutput, args->startupInfo->hStdError}) {
                DWORD flags = 0;
                bool dup = false;
                for (int i = 0; i < handles; ++i)
                    dup = dup || state->inherit[i] == h;
                if (h && h != INVALID_HANDLE_VALUE && !dup && ::GetHandleInformation(h, &flags) &&
                    (flags & HANDLE_FLAG_INHERIT))
                    state->inherit[handles++] = h;
            }
            if (handles)
                ++count;
        }
        SIZE_T size = 0;
        ::InitializeProcThreadAttributeList(nullptr, static_cast<DWORD>(count), 0, &size);
        state->attrBuffer.assign(size, 0);
        state->attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(state->attrBuffer.data());
        if (!::InitializeProcThreadAttributeList(state->attrs, static_cast<DWORD>(count), 0, &size)) {
            state->attrs = nullptr;
            return;  // plain launch; the worker still lowers its own integrity
        }
        state->mitigation = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
                            PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
                            PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
        ::UpdateProcThreadAttribute(state->attrs, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &state->mitigation,
                                    sizeof state->mitigation, nullptr, nullptr);
        state->childPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
        ::UpdateProcThreadAttribute(state->attrs, 0, PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &state->childPolicy,
                                    sizeof state->childPolicy, nullptr, nullptr);
        if (state->job)
            ::UpdateProcThreadAttribute(state->attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &state->job, sizeof state->job,
                                        nullptr, nullptr);
        if (handles)
            ::UpdateProcThreadAttribute(state->attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, state->inherit,
                                        sizeof(HANDLE) * static_cast<std::size_t>(handles), nullptr, nullptr);
        if (args->startupInfo)
            state->si.StartupInfo = *args->startupInfo;
        state->si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        state->si.lpAttributeList = state->attrs;
        args->startupInfo = &state->si.StartupInfo;
        args->flags |= EXTENDED_STARTUPINFO_PRESENT;
    });
}
#endif

}  // namespace remotewm::core
