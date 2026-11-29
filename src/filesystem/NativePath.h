#pragma once

#include <QDir>
#include <QFile>
#include <filesystem>
#include <system_error>

namespace asmr {

// Keep Qt, SQLite and UI paths ordinary. Win32 needs the extended spelling
// even for a short parent when a directory iterator appends a long child name.
inline std::filesystem::path nativeFilesystemPath(const QString &path)
{
#ifdef Q_OS_WIN
    QString native = QDir::toNativeSeparators(path);
    if (native.size() >= 3 && native[1] == u':' && native[2] == u'\\')
        native.prepend(QStringLiteral("\\\\?\\"));
    else if (native.startsWith(QStringLiteral("\\\\")) && !native.startsWith(QStringLiteral("\\\\?\\"))
             && !native.startsWith(QStringLiteral("\\\\.\\")))
        native = QStringLiteral("\\\\?\\UNC\\") + native.mid(2);
    return std::filesystem::path(native.toStdWString());
#else
    return std::filesystem::path(QFile::encodeName(path).constData());
#endif
}

inline QString filesystemErrorText(const std::error_code &error)
{
    return QStringLiteral("%1（系统错误码 %2）")
        .arg(QString::fromLocal8Bit(error.message().c_str())).arg(error.value());
}

// MSVC canonical() strips the DOS/UNC prefix from the resolved name. Restore
// it when the caller will continue walking or opening the canonical path.
inline std::filesystem::path canonicalFilesystemPath(const QString &path, std::error_code &error)
{
    const auto resolved = std::filesystem::canonical(nativeFilesystemPath(path), error);
#ifdef Q_OS_WIN
    return nativeFilesystemPath(QString::fromStdWString(resolved.native()));
#else
    return resolved;
#endif
}

} // namespace asmr
