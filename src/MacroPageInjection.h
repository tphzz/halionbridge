#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace halionbridge::detail
{

struct MacroPageInjectionFile
{
    std::filesystem::path sourcePath;
    std::filesystem::path relativePath;
};

struct MacroPageInjectionCollectionResult
{
    std::vector<MacroPageInjectionFile> files;
    std::vector<std::string> errors;
    bool stopped = false;
};

using MacroPageScanProgressCallback = std::function<void(std::size_t foundCount)>;
using MacroPageStopPredicate = std::function<bool()>;

struct MacroPageInjectionRuntimeEntry
{
    std::size_t index = 0;
    std::filesystem::path sourcePath;
    std::filesystem::path relativePath;
};

struct MacroPageInjectionRuntimeConfig
{
    std::filesystem::path donorPreset;
    std::filesystem::path outputDirectory;
    std::filesystem::path receiptPath;
    std::string token;
    bool preflight = false;
    bool validateOnly = false;
    bool failFast = false;
    std::vector<MacroPageInjectionRuntimeEntry> entries;
};

struct MacroPageInjectionReceiptResult
{
    std::vector<std::size_t> completedIndices;
    std::vector<std::pair<std::size_t, std::string>> reportedFailures;
    std::vector<std::string> errors;
};

struct MacroPageInjectionTempPaths
{
    std::filesystem::path root;
    std::filesystem::path runtime;
    std::filesystem::path presets;
};

struct MacroPageInjectionResumePaths
{
    std::filesystem::path stateRoot;
    std::filesystem::path root;
    std::filesystem::path manifest;
    std::filesystem::path completionJournal;

    bool operator==(const MacroPageInjectionResumePaths&) const = default;
};

struct MacroPageInjectionManifestEntry
{
    std::filesystem::path relativePath;
    std::string sourceSha256;

    bool operator==(const MacroPageInjectionManifestEntry&) const = default;
};

struct MacroPageInjectionManifest
{
    std::filesystem::path inputDirectory;
    std::filesystem::path outputDirectory;
    std::filesystem::path donorPreset;
    std::string donorSha256;
    bool recursive = false;
    std::vector<MacroPageInjectionManifestEntry> files;

    bool operator==(const MacroPageInjectionManifest&) const = default;
};

struct MacroPageInjectionCompletion
{
    std::size_t index = 0;
    std::string sourceSha256;
    std::string outputSha256;
};

struct MacroPageInjectionCompletionReadResult
{
    std::map<std::size_t, MacroPageInjectionCompletion> records;
    std::vector<std::string> errors;
};

MacroPageInjectionCollectionResult collectMacroPageInjectionFiles(const std::filesystem::path& inputDirectory, bool recursive,
                                                                  const MacroPageScanProgressCallback& onProgress = {},
                                                                  const MacroPageStopPredicate& shouldStop = {});
std::string createMacroPageInjectionRuntimeModuleText(const MacroPageInjectionRuntimeConfig& config);
MacroPageInjectionReceiptResult parseMacroPageInjectionReceipt(std::string_view text, std::string_view expectedToken,
                                                               std::span<const std::size_t> expectedIndices);
std::filesystem::path getDefaultMacroPageResumeStateRoot();
MacroPageInjectionTempPaths makeMacroPageInjectionTempPaths(const std::optional<std::filesystem::path>& tempRootOverride = std::nullopt);
MacroPageInjectionResumePaths makeMacroPageInjectionResumePaths(
    const std::filesystem::path& canonicalOutputDirectory, const std::optional<std::filesystem::path>& stateRootOverride = std::nullopt);
std::filesystem::path makeLegacyMacroPageWorkDirectoryPath(const std::filesystem::path& canonicalOutputDirectory);
bool writeMacroPageInjectionManifest(const std::filesystem::path& path, const MacroPageInjectionManifest& manifest, std::string& error);
bool readMacroPageInjectionManifest(const std::filesystem::path& path, MacroPageInjectionManifest& manifest, std::string& error);
bool macroPageInjectionManifestHeaderMatches(const MacroPageInjectionManifest& actual, const std::filesystem::path& inputDirectory,
                                             const std::filesystem::path& outputDirectory, const std::filesystem::path& donorPreset,
                                             std::string_view donorSha256, bool recursive, std::string& error);
bool macroPageInjectionManifestFileListMatches(const MacroPageInjectionManifest& actual, std::span<const MacroPageInjectionFile> files,
                                               std::string& error);
bool macroPageInjectionManifestsMatch(const MacroPageInjectionManifest& expected, const MacroPageInjectionManifest& actual,
                                      std::string& error);
bool appendMacroPageInjectionCompletion(const std::filesystem::path& path, const MacroPageInjectionCompletion& completion,
                                        std::string& error);
MacroPageInjectionCompletionReadResult readMacroPageInjectionCompletions(const std::filesystem::path& path, std::size_t maximumEntryCount);
std::optional<std::string> sha256MacroPageInjectionFile(const std::filesystem::path& path, std::string& error);
std::optional<std::string> validateAndHashMacroPagePresetFile(const std::filesystem::path& path, std::string& error);
bool writeMacroPageInjectionRuntimeFile(const std::filesystem::path& path, std::string_view text, std::string& error);
bool readMacroPageInjectionReceiptFile(const std::filesystem::path& path, std::string& text, std::string& error);
bool removeMacroPageInjectionStagedPreset(const std::filesystem::path& presetsRoot, const std::filesystem::path& relativePath,
                                          std::string& error);
bool cleanupMacroPageDirectory(const std::filesystem::path& directory, const std::filesystem::path& expectedParent, std::string& error);

} // namespace halionbridge::detail
