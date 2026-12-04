#include <QCoreApplication>

#include "cli.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("rws"));
    QStringList args = QCoreApplication::arguments();
    args.removeFirst();
    auto io = rws::cli::defaultIo();
    return rws::cli::run(args, io);
}
