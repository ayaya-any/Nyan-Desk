#pragma once

#include <QString>
#include <QMutex>
#include <QFile>

namespace nyandesk {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error
};

class Logger {
public:
    static Logger& instance();

    void init(const QString& logFilePath = {});
    void log(LogLevel level, const QString& category, const QString& message);

private:
    Logger() = default;
    ~Logger();

    QMutex m_mutex;
    QFile m_file;
};

#define NYAN_LOG_DEBUG(cat, msg) ::nyandesk::Logger::instance().log(::nyandesk::LogLevel::Debug, QStringLiteral(cat), (msg))
#define NYAN_LOG_INFO(cat, msg)  ::nyandesk::Logger::instance().log(::nyandesk::LogLevel::Info,  QStringLiteral(cat), (msg))
#define NYAN_LOG_WARN(cat, msg)  ::nyandesk::Logger::instance().log(::nyandesk::LogLevel::Warn,  QStringLiteral(cat), (msg))
#define NYAN_LOG_ERROR(cat, msg) ::nyandesk::Logger::instance().log(::nyandesk::LogLevel::Error, QStringLiteral(cat), (msg))

} // namespace nyandesk
