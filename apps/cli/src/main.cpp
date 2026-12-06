#include <QCoreApplication>

#include "cli.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("remotewm"));
    QStringList args = QCoreApplication::arguments();
    args.removeFirst();
    auto io = remotewm::cli::defaultIo();
    return remotewm::cli::run(args, io);
}
