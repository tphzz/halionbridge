#pragma once

#include "Log.h"

#include <juce_core/juce_core.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace halionbridge::detail
{

inline constexpr const char* kProgressLogFilePrefix = "halionbridge_progress_";
inline constexpr const char* kProgressLogFileExtension = ".log";

struct ProgressLogRecord
{
    std::uint64_t sequence = 0;
    log::Level level = log::Level::info;
    std::string message;
};

struct ProgressLogCleanupResult
{
    int found = 0;
    int deleted = 0;
    int failed = 0;
};

std::string escapeProgressLogMessage(std::string_view message);
std::string unescapeProgressLogMessage(std::string_view escaped);
std::optional<ProgressLogRecord> parseProgressLogLine(std::string_view line);
void emitProgressLogRecord(const ProgressLogRecord& record);

bool deleteProgressLogFile(const juce::File& file);
ProgressLogCleanupResult deleteStaleProgressLogs(const juce::File& directory);

class ProgressLogReader
{
  public:
    explicit ProgressLogReader(juce::File logFileIn);

    std::vector<ProgressLogRecord> pollRecords(bool flushPartialLine = false);
    int pollAndLog(bool flushPartialLine = false);

    const juce::File& getFile() const noexcept
    {
        return logFile;
    }

  private:
    juce::File logFile;
    std::uint64_t byteOffset = 0;
    std::uint64_t lastLoggedSequence = 0;
    std::string pendingBytes;
};

class ScopedProgressLogTailer
{
  public:
    explicit ScopedProgressLogTailer(juce::File logFile, int pollIntervalMsIn = 50);
    ~ScopedProgressLogTailer();

    ScopedProgressLogTailer(const ScopedProgressLogTailer&) = delete;
    ScopedProgressLogTailer& operator=(const ScopedProgressLogTailer&) = delete;

    void flushNow();
    void stopAndDrain();

  private:
    void runLoop();

    ProgressLogReader reader;
    int pollIntervalMs = 50;
    std::mutex mutex;
    std::condition_variable cv;
    bool stopRequested = false;
    bool drained = false;
    std::thread workerThread;
};

} // namespace halionbridge::detail
