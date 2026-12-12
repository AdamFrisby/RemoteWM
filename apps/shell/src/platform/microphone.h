#pragma once
#include <QByteArray>
#include <memory>

// Owned only by the shell, from user activation until explicit stop, hidden UI or loss of grant.
class Microphone {
public:
    virtual ~Microphone() = default;
    static bool supported();
    static std::unique_ptr<Microphone> open();
    virtual bool poll(QByteArray& pcm) = 0;
};
