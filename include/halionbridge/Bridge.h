#pragma once

#include "halionbridge/halionbridge_export.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace halionbridge
{

namespace detail
{
struct AppOptionsAccess;
struct VstPresetRenderOptionsAccess;
} // namespace detail

struct AppOptions
{
    std::optional<std::filesystem::path> buildDirectory;
    std::optional<std::filesystem::path> outputDirectory;
    std::optional<std::filesystem::path> pluginPathOverride;
    std::optional<std::filesystem::path> executableFile;
    int timeoutSeconds = 3600;
    int buildChunkSize = 1000;
    bool showGui = false;
    bool noKill = false;
    bool forceScan = false;
    bool failFast = false;

  private:
    friend struct detail::AppOptionsAccess;

    bool buildWorkerMode = false;
    int buildSliceStart = 0;
    int buildSliceCount = 0;
    int buildSliceTotal = 0;
    std::optional<std::filesystem::path> buildWorkerResultFile;
};

struct VstPresetRemapOptions
{
    std::filesystem::path inputDirectory;
    std::filesystem::path outputDirectory;
    std::string oldRoot;
    std::string newRoot;
    std::string presetPluginCode = "H7";
    std::optional<std::filesystem::path> pluginPathOverride;
    std::optional<std::filesystem::path> executableFile;
    int timeoutSeconds = 3600;
    bool showGui = false;
    bool noKill = false;
    bool forceScan = false;
};

struct VstPresetInspectionOptions
{
    std::filesystem::path inputPath;
    std::filesystem::path outputJson;
    std::optional<std::filesystem::path> pluginPathOverride;
    std::optional<std::filesystem::path> executableFile;
    int timeoutSeconds = 3600;
    bool recursive = false;
    bool overwrite = false;
    bool showGui = false;
    bool noKill = false;
    bool forceScan = false;
};

struct VstPresetMacroPageInjectionOptions
{
    std::filesystem::path inputDirectory;
    std::filesystem::path outputDirectory;
    std::filesystem::path donorPreset;
    std::optional<std::filesystem::path> pluginPathOverride;
    std::optional<std::filesystem::path> executableFile;
    int timeoutSeconds = 3600;
    int chunkSize = 1000;
    bool recursive = false;
    bool resume = false;
    bool overwrite = false;
    bool failFast = false;
    bool showGui = false;
    bool forceScan = false;
};

struct VstPresetRenderOptions
{
    std::filesystem::path inputPath;
    std::vector<std::filesystem::path> midiInputs;
    std::optional<std::filesystem::path> reportJsonl;
    std::optional<std::filesystem::path> pluginPathOverride;
    std::optional<std::filesystem::path> executableFile;
    int sampleRate = 48000;
    int bitDepth = 24;
    double tailSeconds = 0.0;
    int presetSettleMilliseconds = 500;
    int timeoutSeconds = 3600;
    int chunkSize = 32;
    int jobs = 1;
    bool recursive = false;
    bool resume = false;
    bool overwrite = false;
    bool failFast = false;
    bool skipDiskSpaceCheck = false;
    bool showGui = false;
    bool forceScan = false;

  private:
    friend struct detail::VstPresetRenderOptionsAccess;

    bool workerMode = false;
    std::optional<std::filesystem::path> workerManifest;
    std::optional<std::filesystem::path> workerReceipt;
};

namespace detail
{

struct AppOptionsAccess
{
    static void setBuildWorkerSlice(AppOptions& options, const int start, const int count, const int total) noexcept
    {
        options.buildWorkerMode = true;
        options.buildSliceStart = start;
        options.buildSliceCount = count;
        options.buildSliceTotal = total;
    }

    static bool isBuildWorkerMode(const AppOptions& options) noexcept
    {
        return options.buildWorkerMode;
    }
    static int buildSliceStart(const AppOptions& options) noexcept
    {
        return options.buildSliceStart;
    }
    static int buildSliceCount(const AppOptions& options) noexcept
    {
        return options.buildSliceCount;
    }
    static int buildSliceTotal(const AppOptions& options) noexcept
    {
        return options.buildSliceTotal;
    }

    static void setBuildWorkerResultFile(AppOptions& options, std::filesystem::path path)
    {
        options.buildWorkerResultFile = std::move(path);
    }

    static const std::optional<std::filesystem::path>& buildWorkerResultFile(const AppOptions& options) noexcept
    {
        return options.buildWorkerResultFile;
    }
};

struct VstPresetRenderOptionsAccess
{
    static void setWorkerFiles(VstPresetRenderOptions& options, std::filesystem::path manifest, std::filesystem::path receipt)
    {
        options.workerMode = true;
        options.workerManifest = std::move(manifest);
        options.workerReceipt = std::move(receipt);
    }

    static bool isWorkerMode(const VstPresetRenderOptions& options) noexcept
    {
        return options.workerMode;
    }

    static const std::optional<std::filesystem::path>& workerManifest(const VstPresetRenderOptions& options) noexcept
    {
        return options.workerManifest;
    }

    static const std::optional<std::filesystem::path>& workerReceipt(const VstPresetRenderOptions& options) noexcept
    {
        return options.workerReceipt;
    }
};

} // namespace detail

struct BuildStatusMarkerFiles
{
    std::filesystem::path okFile;
    std::filesystem::path failedFile;
};

struct VstPresetContainerInfo
{
    std::string classId;
    bool hasComponentState = false;
    bool hasControllerState = false;
    bool hasProgramData = false;
    std::optional<int> programOrUnitId;
};

enum class RunResult
{
    success,
    invalidOptions,
    invalidBridge,
    runtimeSetupFailed,
    anotherInstanceRunning,
    pluginNotFound,
    pluginLoadFailed,
    startupStopped,
    presetApplyFailed,
    buildFailed,
    stopped,
    timedOut,
    cleanupFailed,
    inspectionFailed,
    macroPageInjectionFailed,
    renderFailed
};

HALIONBRIDGE_EXPORT void requestStop() noexcept;
HALIONBRIDGE_EXPORT void resetStopRequest() noexcept;
HALIONBRIDGE_EXPORT bool isStopRequested() noexcept;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251)
#endif

class HALIONBRIDGE_EXPORT Bridge
{
  public:
    Bridge();
    ~Bridge();

    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;
    Bridge(Bridge&&) noexcept;
    Bridge& operator=(Bridge&&) noexcept;

    // Defensively parses command line arguments and validates files.
    // Returns std::nullopt and logs errors if parsing fails or files don't exist.
    static std::optional<AppOptions> parseArguments(const std::vector<std::string>& args);
    static std::optional<VstPresetRemapOptions> parseVstPresetRemapArguments(const std::vector<std::string>& args);
    static std::optional<VstPresetInspectionOptions> parseVstPresetInspectionArguments(const std::vector<std::string>& args);
    static std::optional<VstPresetMacroPageInjectionOptions> parseVstPresetMacroPageInjectionArguments(
        const std::vector<std::string>& args);
    static std::optional<VstPresetRenderOptions> parseVstPresetRenderArguments(const std::vector<std::string>& args);

    // Resolves the path to the HALion 7 VST3 plugin.
    // Falls back to standard OS locations if pluginPathOverride is empty.
    // Returns std::nullopt if the plugin cannot be found.
    static std::optional<std::filesystem::path> findHalionPlugin(const std::optional<std::filesystem::path>& pluginPathOverride);
    static std::filesystem::path getDefaultHalionPluginPath();

    static std::optional<VstPresetContainerInfo> inspectVstPresetContainer(std::span<const std::byte> presetData);
    static BuildStatusMarkerFiles getBuildStatusMarkerFilesForDirectory(const std::filesystem::path& directory);

    // Parses the common build file shape `return { "module_a", "module_b" }`.
    // This helper is for source inspection by tooling and is not a full Lua parser.
    static std::vector<std::string> parseBuildFileModuleNames(std::string_view luaText);
    static std::string createRuntimeModuleText(const std::filesystem::path& runtimeRoot);
    static std::string createRuntimeModuleText(const std::filesystem::path& runtimeRoot, const std::filesystem::path& outputRoot);
    static std::string createRuntimeModuleText(const std::filesystem::path& runtimeRoot, int sliceStart, int sliceCount, int totalScripts);

    // Core execution loop. While running, halionbridge temporarily mutates the
    // process working directory, an environment variable, and HALion user script files.
    // Concurrent runs are rejected because those resources are process/global state.
    bool run(const AppOptions& options);
    RunResult runDetailed(const AppOptions& options);
    RunResult remapVstPresetsDetailed(const VstPresetRemapOptions& options);
    RunResult inspectVstPresetsDetailed(const VstPresetInspectionOptions& options);
    RunResult injectMacroPageDetailed(const VstPresetMacroPageInjectionOptions& options);
    RunResult renderVstPresetsDetailed(const VstPresetRenderOptions& options);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace halionbridge
