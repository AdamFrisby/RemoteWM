#include "app_shortcut.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTemporaryDir>

#include "remotewm/base/ids.h"
#ifdef _WIN32
#include <windows.h>
// Shell COM interfaces rely on the Windows base declarations.
#include <shobjidl.h>
#include <wrl/client.h>
#endif

namespace remotewm::shell {
namespace {
#ifdef _WIN32
bool writeLink(const QString& path, const QString& cli, const QString& args) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    return SUCCEEDED(
               ::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.GetAddressOf()))) &&
           SUCCEEDED(link->SetPath(QDir::toNativeSeparators(cli).toStdWString().c_str())) &&
           SUCCEEDED(link->SetArguments(args.toStdWString().c_str())) &&
           SUCCEEDED(link->SetShowCmd(SW_SHOWMINNOACTIVE)) && SUCCEEDED(link.As(&file)) &&
           SUCCEEDED(file->Save(QDir::toNativeSeparators(path).toStdWString().c_str(), TRUE));
}
#endif
}  // namespace

bool saveAppShortcut(const QString& directory, const QString& cli, const QString& name, const QString& endpoint,
                     const QString& appId) {
    const auto id = Uuid::parse(endpoint.toStdString());
    static const QRegularExpression catalogueId(QStringLiteral("\\A[A-Za-z0-9_+@][A-Za-z0-9_.+@-]{0,254}\\z"));
    if (!id || id->isNil() || !catalogueId.match(appId).hasMatch() || !QDir::isAbsolutePath(directory) ||
        !QDir::isAbsolutePath(cli) || !QFileInfo(cli).isFile() || !QFileInfo(cli).isExecutable())
        return false;
    // Only catalogue ids and the canonical UUID reach the command. The display name is untrusted.
    QString safe = name.left(90);
    safe.replace(QRegularExpression(QStringLiteral("[^\\p{L}\\p{N} ._+-]")), QStringLiteral("_"));
    const auto label = QStringLiteral("RemoteWM - ") + safe.simplified();
    const auto args = QStringLiteral("app launch ") + QString::fromStdString(id->toString()) + QLatin1Char(' ') + appId;
    QTemporaryDir temp(QDir(directory).filePath(QStringLiteral(".remotewm-XXXXXX")));
    if (!temp.isValid())
        return false;
#ifdef _WIN32
    const auto filename = label + QStringLiteral(".lnk");
    const auto path = temp.filePath(filename);
    const auto init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init))
        return false;
    const bool ok = writeLink(path, cli, args);
    ::CoUninitialize();
    if (!ok)
        return false;
#elif defined(Q_OS_LINUX)
    // Keep the desktop entry grammar simple, including its percent field codes.
    if (cli.contains(QRegularExpression(QStringLiteral("[^\\p{L}\\p{N} /._+@-]"))))
        return false;
    const auto filename = label + QStringLiteral(".desktop");
    const auto path = temp.filePath(filename);
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    const auto data = (QStringLiteral("[Desktop Entry]\nType=Application\nTerminal=false\nName=") + label +
                       QStringLiteral("\nExec=\"") + cli + QStringLiteral("\" ") + args + QLatin1Char('\n'))
                          .toUtf8();
    if (out.write(data) != data.size() || !out.flush() ||
        !out.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
        return false;
    out.close();
#else
    return false;
#endif
#if defined(_WIN32) || defined(Q_OS_LINUX)
    return QFile::rename(path, QDir(directory).filePath(filename));  // refuses existing files
#endif
}
}  // namespace remotewm::shell
