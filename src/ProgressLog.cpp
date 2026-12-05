#include "ProgressLog.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <fstream>
#include <limits>
#include <utility>

#if JUCE_WINDOWS
#include <windows.h>
#endif

namespace halionbridge::detail
{
namespace
{

constexpr int kDeleteRetryAttempts = 4;
constexpr int kDeleteRetryDelayMs = 25;
constexpr size_t kReadChunkBytes = 16384;

#if JUCE_WINDOWS
juce::String makeExtendedLengthPath(juce::String path)
{
    path = path.replaceCharacter('/', '\\');

    if (path.startsWith("\\\\?\\"))
        return path;

    if (path.startsWith("\\\\"))
        return "\\\\?\\UNC\\" + path.substring(2);

    return "\\\\?\\" + path;
}

bool fileExistsForLogCleanup(const juce::File& file)
{
    const auto attributes = ::GetFileAttributesW(makeExtendedLengthPath(file.getFullPathName()).toWideCharPointer());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::vector<juce::File> findProgressLogFiles(const juce::File& directory)
{
    std::vector<juce::File> files;
    const auto pattern = juce::String(kProgressLogFilePrefix) + "*" + kProgressLogFileExtension;
    const auto searchPath = directory.getChildFile(pattern).getFullPathName();
    WIN32_FIND_DATAW findData{};
    const auto handle = ::FindFirstFileW(makeExtendedLengthPath(searchPath).toWideCharPointer(), &findData);
    if (handle == INVALID_HANDLE_VALUE)
        return files;

    do
    {
        if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            files.push_back(directory.getChildFile(juce::String(findData.cFileName)));
    } while (::FindNextFileW(handle, &findData) != 0);

    ::FindClose(handle);
    return files;
}

bool readAppendedBytes(const juce::File& file, std::uint64_t& byteOffset, std::string& destination)
{
    if (file == juce::File())
        return false;

    const auto extendedPath = makeExtendedLengthPath(file.getFullPathName());
    const auto handle =
        ::CreateFileW(extendedPath.toWideCharPointer(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;

    struct ScopedWinHandle
    {
        HANDLE value = INVALID_HANDLE_VALUE;
        ~ScopedWinHandle()
        {
            if (value != INVALID_HANDLE_VALUE)
                ::CloseHandle(value);
        }
    } guard{handle};

    LARGE_INTEGER fileSize{};
    if (::GetFileSizeEx(handle, &fileSize) == 0 || fileSize.QuadPart <= 0)
        return false;

    const auto currentSize = static_cast<std::uint64_t>(fileSize.QuadPart);
    if (currentSize <= byteOffset)
        return false;

    LARGE_INTEGER seekTarget{};
    seekTarget.QuadPart = static_cast<LONGLONG>(byteOffset);
    if (::SetFilePointerEx(handle, seekTarget, nullptr, FILE_BEGIN) == 0)
        return false;

    auto chunk = std::array<char, kReadChunkBytes>{};
    auto readAny = false;
    for (;;)
    {
        DWORD bytesRead = 0;
        if (::ReadFile(handle, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, nullptr) == 0)
            break;

        if (bytesRead == 0)
            break;

        destination.append(chunk.data(), static_cast<size_t>(bytesRead));
        byteOffset += static_cast<std::uint64_t>(bytesRead);
        readAny = true;
    }

    return readAny;
}
#else
bool fileExistsForLogCleanup(const juce::File& file)
{
    return file.existsAsFile();
}

std::vector<juce::File> findProgressLogFiles(const juce::File& directory)
{
    juce::Array<juce::File> found;
    directory.findChildFiles(found, juce::File::findFiles, false, juce::String(kProgressLogFilePrefix) + "*" + kProgressLogFileExtension);

    std::vector<juce::File> files;
    files.reserve(static_cast<size_t>(found.size()));
    for (const auto& file : found)
        files.push_back(file);
    return files;
}

bool readAppendedBytes(const juce::File& file, std::uint64_t& byteOffset, std::string& destination)
{
    if (file == juce::File())
        return false;

    std::ifstream stream(file.getFullPathName().toStdString(), std::ios::binary);
    if (!stream)
        return false;

    stream.seekg(0, std::ios::end);
    const auto endPosition = stream.tellg();
    if (endPosition <= 0)
        return false;

    const auto currentSize = static_cast<std::uint64_t>(endPosition);
    if (currentSize <= byteOffset)
        return false;

    stream.seekg(static_cast<std::streamoff>(byteOffset), std::ios::beg);
    if (!stream)
        return false;

    auto chunk = std::array<char, kReadChunkBytes>{};
    auto readAny = false;
    while (stream)
    {
        stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto bytesRead = stream.gcount();
        if (bytesRead <= 0)
            break;

        destination.append(chunk.data(), static_cast<size_t>(bytesRead));
        byteOffset += static_cast<std::uint64_t>(bytesRead);
        readAny = true;
    }

    return readAny;
}
#endif

void pauseBeforeRetry()
{
    std::this_thread::sleep_for(std::chrono::milliseconds(kDeleteRetryDelayMs));
}

log::Level parseProgressLevelToken(std::string_view token) noexcept
{
    auto lowered = std::string(token);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (lowered == "e" || lowered == "error" || lowered == "err" || lowered == "failed" || lowered == "failure")
        return log::Level::error;

    if (lowered == "w" || lowered == "warn" || lowered == "warning")
        return log::Level::warn;

    return log::Level::info;
}

std::optional<std::uint64_t> parseSequenceToken(std::string_view token) noexcept
{
    if (token.empty())
        return std::nullopt;

    std::uint64_t value = 0;
    for (const char ch : token)
    {
        if (ch < '0' || ch > '9')
            return std::nullopt;

        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            return std::nullopt;

        value = value * 10 + digit;
    }

    return value;
}

void emitSingleLogLine(const log::Level level, std::string_view line)
{
    switch (level)
    {
    case log::Level::error:
        log::error("{}", line);
        break;
    case log::Level::warn:
        log::warn("{}", line);
        break;
    case log::Level::trace:
    case log::Level::debug:
    case log::Level::info:
    case log::Level::off:
        log::info("{}", line);
        break;
    }
}

} // namespace

std::string escapeProgressLogMessage(std::string_view message)
{
    std::string escaped;
    escaped.reserve(message.size());

    for (const char ch : message)
    {
        switch (ch)
        {
        case '\\':
            escaped += "\\\\";
            break;
        case '\n':
            escaped += "\\n";
            break;
        case '\r':
            escaped += "\\r";
            break;
        case '\t':
            escaped += "\\t";
            break;
        case '\0':
            escaped += "\\0";
            break;
        default:
            escaped.push_back(ch);
            break;
        }
    }

    return escaped;
}

std::string unescapeProgressLogMessage(std::string_view escaped)
{
    std::string decoded;
    decoded.reserve(escaped.size());

    for (size_t i = 0; i < escaped.size(); ++i)
    {
        const char ch = escaped[i];
        if (ch != '\\' || i + 1 >= escaped.size())
        {
            decoded.push_back(ch);
            continue;
        }

        const char next = escaped[++i];
        switch (next)
        {
        case '\\':
            decoded.push_back('\\');
            break;
        case 'n':
            decoded.push_back('\n');
            break;
        case 'r':
            decoded.push_back('\r');
            break;
        case 't':
            decoded.push_back('\t');
            break;
        case '0':
            decoded.push_back('\0');
            break;
        default:
            decoded.push_back('\\');
            decoded.push_back(next);
            break;
        }
    }

    return decoded;
}

std::optional<ProgressLogRecord> parseProgressLogLine(std::string_view line)
{
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);

    if (line.empty())
        return std::nullopt;

    const auto firstTab = line.find('\t');
    if (firstTab != std::string_view::npos)
    {
        const auto secondTab = line.find('\t', firstTab + 1);
        if (secondTab != std::string_view::npos)
        {
            const auto sequence = parseSequenceToken(line.substr(0, firstTab));
            if (sequence)
            {
                const auto level = parseProgressLevelToken(line.substr(firstTab + 1, secondTab - firstTab - 1));
                auto message = unescapeProgressLogMessage(line.substr(secondTab + 1));
                return ProgressLogRecord{*sequence, level, std::move(message)};
            }
        }
    }

    return ProgressLogRecord{0, log::Level::info, std::string(line)};
}

void emitProgressLogRecord(const ProgressLogRecord& record)
{
    if (record.message.empty())
        return;

    size_t start = 0;
    while (start <= record.message.size())
    {
        const auto newline = record.message.find('\n', start);
        const auto end = newline == std::string::npos ? record.message.size() : newline;
        auto line = std::string_view(record.message).substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);

        if (!line.empty())
            emitSingleLogLine(record.level, line);

        if (newline == std::string::npos)
            break;

        start = newline + 1;
    }
}

bool deleteProgressLogFile(const juce::File& file)
{
    if (file == juce::File())
        return true;

    for (int attempt = 0; attempt < kDeleteRetryAttempts; ++attempt)
    {
        if (!fileExistsForLogCleanup(file))
            return true;

        if (file.deleteFile() || !fileExistsForLogCleanup(file))
            return true;

        pauseBeforeRetry();
    }

#if JUCE_WINDOWS
    const auto extendedPath = makeExtendedLengthPath(file.getFullPathName());
    for (int attempt = 0; attempt < kDeleteRetryAttempts; ++attempt)
    {
        if (!fileExistsForLogCleanup(file))
            return true;

        if (::DeleteFileW(extendedPath.toWideCharPointer()) != 0 || !fileExistsForLogCleanup(file))
            return true;

        const auto error = ::GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return true;

        pauseBeforeRetry();
    }
#endif

    return !fileExistsForLogCleanup(file);
}

ProgressLogCleanupResult deleteStaleProgressLogs(const juce::File& directory)
{
    ProgressLogCleanupResult result;
    if (directory == juce::File() || !directory.isDirectory())
        return result;

    for (const auto& file : findProgressLogFiles(directory))
    {
        ++result.found;
        if (deleteProgressLogFile(file))
            ++result.deleted;
        else
        {
            ++result.failed;
            log::warn("Failed to delete stale HALion Lua progress log: {}", file.getFullPathName().toStdString());
        }
    }

    return result;
}

ProgressLogReader::ProgressLogReader(juce::File logFileIn) : logFile(std::move(logFileIn)) {}

std::vector<ProgressLogRecord> ProgressLogReader::pollRecords(const bool flushPartialLine)
{
    readAppendedBytes(logFile, byteOffset, pendingBytes);

    std::vector<ProgressLogRecord> records;
    for (;;)
    {
        const auto newline = pendingBytes.find('\n');
        if (newline == std::string::npos)
            break;

        const auto line = std::string_view(pendingBytes).substr(0, newline);
        if (auto parsed = parseProgressLogLine(line))
        {
            if (parsed->sequence == 0 || parsed->sequence > lastLoggedSequence)
            {
                if (parsed->sequence > lastLoggedSequence)
                    lastLoggedSequence = parsed->sequence;

                records.push_back(std::move(*parsed));
            }
        }

        pendingBytes.erase(0, newline + 1);
    }

    if (flushPartialLine && !pendingBytes.empty())
    {
        if (auto parsed = parseProgressLogLine(pendingBytes))
        {
            if (parsed->sequence == 0 || parsed->sequence > lastLoggedSequence)
            {
                if (parsed->sequence > lastLoggedSequence)
                    lastLoggedSequence = parsed->sequence;

                records.push_back(std::move(*parsed));
            }
        }

        pendingBytes.clear();
    }

    return records;
}

int ProgressLogReader::pollAndLog(const bool flushPartialLine)
{
    const auto records = pollRecords(flushPartialLine);
    for (const auto& record : records)
        emitProgressLogRecord(record);

    return static_cast<int>(records.size());
}

ScopedProgressLogTailer::ScopedProgressLogTailer(juce::File logFile, const int pollIntervalMsIn)
    : reader(std::move(logFile)), pollIntervalMs(std::max(10, pollIntervalMsIn))
{
    if (reader.getFile() != juce::File())
        workerThread = std::thread([this] { runLoop(); });
}

ScopedProgressLogTailer::~ScopedProgressLogTailer()
{
    stopAndDrain();
}

void ScopedProgressLogTailer::flushNow()
{
    if (reader.getFile() == juce::File())
        return;

    std::lock_guard lock(mutex);
    reader.pollAndLog(false);
}

void ScopedProgressLogTailer::stopAndDrain()
{
    {
        std::lock_guard lock(mutex);
        stopRequested = true;
    }
    cv.notify_all();

    if (workerThread.joinable())
        workerThread.join();

    std::lock_guard lock(mutex);
    if (!drained && reader.getFile() != juce::File())
    {
        reader.pollAndLog(true);
        drained = true;
    }
}

void ScopedProgressLogTailer::runLoop()
{
    std::unique_lock lock(mutex);
    while (!stopRequested)
    {
        reader.pollAndLog(false);
        cv.wait_for(lock, std::chrono::milliseconds(pollIntervalMs), [this] { return stopRequested; });
    }
}

} // namespace halionbridge::detail
