#include "core/Logger.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>

namespace nyandesk {

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

Logger::~Logger() {
    if (m_file.isOpen()) {
        m_file.close();
    }
}

void Logger::init(const QString& logFilePath) {
    QMutexLocker locker(&m_mutex);
    if (m_file.isOpen()) {
        m_file.close();
    }
    if (!logFilePath.isEmpty()) {
        QFileInfo fi(logFilePath);
        QDir().mkpath(fi.absolutePath());
        m_file.setFileName(logFilePath);
        (void)m_file.open(QIODevice::Append | QIODevice::Text);
    }
}

void Logger::log(LogLevel level, const QString& category, const QString& message) {
    const char* levelStr = "INFO";
    switch (level) {
        case LogLevel::Debug: levelStr = "DEBUG"; break;
        case LogLevel::Info:  levelStr = "INFO";  break;
        case LogLevel::Warn:  levelStr = "WARN";  break;
        case LogLevel::Error: levelStr = "ERROR"; break;
    }

    const QString line = QStringLiteral("[%1] [%2] [%3] %4")
                             .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz")),
                                  QLatin1String(levelStr),
                                  category,
                                  message);

    QMutexLocker locker(&m_mutex);
    qDebug().noquote() << line;
    if (m_file.isOpen()) {
        QTextStream ts(&m_file);
        ts << line << '\n';
        ts.flush();
    }
}

} // namespace nyandesk
