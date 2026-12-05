#include "halionbridge/Bridge.h"
#include "halionbridge/BuildInfo.h"
#include "BuildFile.h"
#include "BuildWorker.h"
#include "CliCommand.h"
#include "Log.h"
#include "ChildProcessOutput.h"
#include "PathUtils.h"
#include "PluginScan.h"
#include "PresetRemap.h"
#include "ProgressLog.h"
#include "ProgressMarkers.h"
#include "VstPresetMetadata.h"
#if HALIONBRIDGE_ENABLE_CONVERTERS
#include "halionbridge_converters/BuildDirectoryEmitter.h"
#include "halionbridge_converters/Converter.h"
#include "halionbridge_converters/sfz/SfzConverter.h"
#if defined(HALIONBRIDGE_ENABLE_CONVERTER_DX7) && HALIONBRIDGE_ENABLE_CONVERTER_DX7
#include "halionbridge_converters/dx7/Dx7Converter.h"
#endif
#endif
#include <juce_core/juce_core.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <cstddef>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

constexpr const char* kHoldScriptLockArgument = "--halionbridge-tests-hold-script-lock";
constexpr const char* kScriptDirectoryLockName = "halionbridge_halion_user_scripts";

juce::File gTestTempRoot;

bool contains(const std::vector<std::string>& values, const std::string& value)
{
    return std::find(values.begin(), values.end(), value) != values.end();
}

std::span<const std::byte> asBytes(const juce::MemoryBlock& data)
{
    return {reinterpret_cast<const std::byte*>(data.getData()), data.getSize()};
}

juce::File cleanTempDirectory(const char* name)
{
    if (!gTestTempRoot.isDirectory())
    {
        gTestTempRoot = juce::File::getSpecialLocation(juce::File::tempDirectory).getNonexistentChildFile("halionbridge_tests", "", false);
        gTestTempRoot.createDirectory();
    }

    auto directory = gTestTempRoot.getChildFile(name);
    directory.deleteRecursively();
    return directory;
}

bool waitForFileToExist(const juce::File& file, const int timeoutMs)
{
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;

    while (juce::Time::getMillisecondCounterHiRes() < deadline)
    {
        if (file.existsAsFile())
            return true;

        juce::Thread::sleep(10);
    }

    return file.existsAsFile();
}

void appendTestU32(std::vector<unsigned char>& bytes, const std::uint32_t value)
{
    for (auto i = 0U; i < 4U; ++i)
        bytes.push_back(static_cast<unsigned char>((value >> (i * 8U)) & 0xffU));
}

void appendTestU64(std::vector<unsigned char>& bytes, const std::uint64_t value)
{
    for (auto i = 0U; i < 8U; ++i)
        bytes.push_back(static_cast<unsigned char>((value >> (i * 8U)) & 0xffU));
}

void appendTestText(std::vector<unsigned char>& bytes, std::string_view text)
{
    for (const auto c : text)
        bytes.push_back(static_cast<unsigned char>(c));
}

bool writeTestVstPreset(const juce::File& file, std::string_view infoXml)
{
    struct Chunk
    {
        std::string id;
        std::string data;
        std::uint64_t offset = 0;
    };

    std::vector<Chunk> chunks;
    chunks.push_back({"Prog", "program-data", 0});
    if (!infoXml.empty())
        chunks.push_back({"Info", std::string(infoXml), 0});

    std::vector<unsigned char> bytes;
    appendTestText(bytes, "VST3");
    appendTestU32(bytes, 1);
    appendTestText(bytes, "3B63D74130B34AE397AF92A9659137D5");
    appendTestU64(bytes, 0);

    for (auto& chunk : chunks)
    {
        chunk.offset = bytes.size();
        appendTestText(bytes, chunk.data);
    }

    const auto listOffset = bytes.size();
    appendTestText(bytes, "List");
    appendTestU32(bytes, static_cast<std::uint32_t>(chunks.size()));
    for (const auto& chunk : chunks)
    {
        appendTestText(bytes, chunk.id);
        appendTestU64(bytes, chunk.offset);
        appendTestU64(bytes, chunk.data.size());
    }

    for (auto i = 0U; i < 8U; ++i)
        bytes[40 + i] = static_cast<unsigned char>((static_cast<std::uint64_t>(listOffset) >> (i * 8U)) & 0xffU);

    auto stream = file.createOutputStream();
    if (!stream)
        return false;

    stream->write(bytes.data(), static_cast<int>(bytes.size()));
    stream->flush();
    return stream->getStatus().wasOk();
}

halionbridge::detail::VstPresetMetadataOptionsParseResult parseTestVstPresetMetadataOptions(std::initializer_list<std::string> args)
{
    const auto values = std::vector<std::string>(args);
    return halionbridge::detail::parseVstPresetMetadataOptionsDetailed(values);
}

#if HALIONBRIDGE_ENABLE_CONVERTERS
bool containsDiagnosticCode(const std::vector<halionbridge::converters::Diagnostic>& diagnostics, const std::string_view code)
{
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [code](const halionbridge::converters::Diagnostic& diagnostic) { return diagnostic.code == code; });
}

bool writeSilentPcm16MonoWav(const juce::File& file, const int frameCount)
{
    if (frameCount <= 0)
        return false;

    auto stream = file.createOutputStream();
    if (!stream)
        return false;

    const auto dataSize = static_cast<std::uint32_t>(frameCount * 2);
    const auto writeText = [&stream](const char* text) { stream->write(text, 4); };
    const auto writeU16 = [&stream](const std::uint16_t value)
    {
        const unsigned char bytes[] = {static_cast<unsigned char>(value & 0xffU), static_cast<unsigned char>((value >> 8U) & 0xffU)};
        stream->write(bytes, sizeof(bytes));
    };
    const auto writeU32 = [&stream](const std::uint32_t value)
    {
        const unsigned char bytes[] = {static_cast<unsigned char>(value & 0xffU), static_cast<unsigned char>((value >> 8U) & 0xffU),
                                       static_cast<unsigned char>((value >> 16U) & 0xffU),
                                       static_cast<unsigned char>((value >> 24U) & 0xffU)};
        stream->write(bytes, sizeof(bytes));
    };

    writeText("RIFF");
    writeU32(36U + dataSize);
    writeText("WAVE");
    writeText("fmt ");
    writeU32(16);
    writeU16(1);
    writeU16(1);
    writeU32(44100);
    writeU32(44100 * 2);
    writeU16(2);
    writeU16(16);
    writeText("data");
    writeU32(dataSize);

    for (int i = 0; i < frameCount; ++i)
        writeU16(0);

    stream->flush();
    return stream->getStatus().wasOk();
}
#endif

int runScriptLockHolder(const juce::String& readyFilePath, const juce::String& releaseFilePath)
{
    juce::InterProcessLock lock(kScriptDirectoryLockName);
    if (!lock.enter(5000))
        return 2;

    const auto readyFile = juce::File(readyFilePath);
    const auto releaseFile = juce::File(releaseFilePath);

    if (!readyFile.replaceWithText("ready"))
        return 3;

    const auto released = waitForFileToExist(releaseFile, 30000);
    lock.exit();
    return released ? 0 : 4;
}

} // namespace

class ConsoleLogger : public juce::Logger
{
    void logMessage(const juce::String& message) override
    {
        std::cout << message.toStdString() << std::endl;
    }
};

void configureQuietRuntimeLogger()
{
    halionbridge::log::configure(halionbridge::log::Level::off);
}

class BridgeTests : public juce::UnitTest
{
  public:
    BridgeTests() : juce::UnitTest("BridgeTests", "halionbridge") {}

    void runTest() override
    {
        beginTest("Argument Parsing - Missing build directory");
        {
            std::vector<std::string> args;
            auto options = halionbridge::Bridge::parseArguments(args);
            expect(!options.has_value());

            const auto parseResult = halionbridge::detail::parseBuildOptionsDetailed(args);
            expect(!parseResult.options.has_value());
            expect(parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax);
            expect(!parseResult.diagnostics.empty());

            halionbridge::Bridge bridge;
            expect(bridge.runDetailed(halionbridge::AppOptions{}) == halionbridge::RunResult::invalidOptions);
        }

        beginTest("Bridge Run - Moved-from bridge reports invalid bridge");
        {
            halionbridge::Bridge source;
            halionbridge::Bridge moved{std::move(source)};
            juce::ignoreUnused(moved);

            expect(source.runDetailed(halionbridge::AppOptions{}) == halionbridge::RunResult::invalidBridge);
        }

        beginTest("Argument Parsing - Positional build directory");
        {
            auto tempDir = cleanTempDirectory("halionbridge_build_dir");
            expect(tempDir.createDirectory());
            auto buildFile = tempDir.getChildFile("halionbridge_build.lua");
            expect(buildFile.replaceWithText("return {}"));

            auto options = halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString()});
            expect(options.has_value());
            if (options)
            {
                expect(options->buildDirectory.has_value());
                expect(*options->buildDirectory == halionbridge::detail::toStdPath(tempDir));
                expect(!options->outputDirectory.has_value());
                expectEquals(options->timeoutSeconds, 3600);
                expect(!options->noKill);
                expect(!options->forceScan);
            }

            buildFile.deleteFile();
            expect(!halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString()}).has_value());

            tempDir.deleteRecursively();
        }

        beginTest("Argument Parsing - Multiple positional directories");
        {
            auto firstDir = cleanTempDirectory("halionbridge_first_build_dir");
            auto secondDir = cleanTempDirectory("halionbridge_second_build_dir");
            firstDir.createDirectory();
            secondDir.createDirectory();
            firstDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");
            secondDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            auto options =
                halionbridge::Bridge::parseArguments({firstDir.getFullPathName().toStdString(), secondDir.getFullPathName().toStdString()});
            expect(!options.has_value());

            firstDir.deleteRecursively();
            secondDir.deleteRecursively();
        }

        beginTest("Argument Parsing - Missing directory");
        {
            auto missingDirectory = cleanTempDirectory("nonexistent_halionbridge_build_dir");
            missingDirectory.deleteRecursively();

            std::vector<std::string> args = {missingDirectory.getFullPathName().toStdString()};
            auto options = halionbridge::Bridge::parseArguments(args);
            expect(!options.has_value());

            const auto parseResult = halionbridge::detail::parseBuildOptionsDetailed(args);
            expect(!parseResult.options.has_value());
            expect(parseResult.errorKind == halionbridge::detail::CliParseErrorKind::validation);
            expect(!parseResult.diagnostics.empty());
        }

        beginTest("Argument Parsing - Timeout seconds");
        {
            auto tempDir = cleanTempDirectory("halionbridge_timeout_build_dir");
            tempDir.createDirectory();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString()};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(options.has_value());
                if (options)
                    expectEquals(options->timeoutSeconds, 3600);
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--no-timeout"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(options.has_value());
                if (options)
                    expectEquals(options->timeoutSeconds, 0);
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--timeout-seconds", "0"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(options.has_value());
                if (options)
                    expectEquals(options->timeoutSeconds, 0);
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--timeout-seconds", "45"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(options.has_value());
                if (options)
                    expectEquals(options->timeoutSeconds, 45);
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--timeout-seconds", "abc"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(!options.has_value());
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--timeout-seconds", "99999999999999999999"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(!options.has_value());
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--timeout-seconds"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(!options.has_value());
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--no-timeout", "--timeout-seconds", "45"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(!options.has_value());
            }

            {
                std::vector<std::string> args = {tempDir.getFullPathName().toStdString(), "--timeout-seconds", "45", "--no-timeout"};
                auto options = halionbridge::Bridge::parseArguments(args);
                expect(!options.has_value());
            }

            tempDir.deleteRecursively();
        }

        beginTest("Argument Parsing - Build chunking");
        {
            auto tempDir = cleanTempDirectory("halionbridge_chunk_build_dir");
            tempDir.createDirectory();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            {
                auto options = halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString()});
                expect(options.has_value());
                if (options)
                {
                    expectEquals(options->buildChunkSize, 1000);
                    expect(!options->failFast);
                }
            }

            {
                auto options = halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--build-chunk-size", "3"});
                expect(options.has_value());
                if (options)
                    expectEquals(options->buildChunkSize, 3);
            }

            {
                auto options = halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--fail-fast"});
                expect(options.has_value());
                if (options)
                    expect(options->failFast);
            }

            expect(!halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--build-chunk-size", "0"}).has_value());
            expect(
                !halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--build-chunk-size", "abc"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--build-chunk-size"}).has_value());

            tempDir.deleteRecursively();
        }

        beginTest("CLI Command Classification - Explicit build command");
        {
            const auto classify = [](std::initializer_list<const char*> values)
            {
                auto args = std::vector<std::string>{};
                args.reserve(values.size());
                for (const auto* value : values)
                    args.emplace_back(value);

                return halionbridge::detail::classifyCliCommand(args);
            };

            expect(classify({}) == halionbridge::detail::CliCommandKind::help);
            expect(classify({"--help"}) == halionbridge::detail::CliCommandKind::help);
            expect(classify({"--version"}) == halionbridge::detail::CliCommandKind::version);
            expect(classify({"build", "C:/build"}) == halionbridge::detail::CliCommandKind::build);
            expect(classify({"init", "C:/build"}) == halionbridge::detail::CliCommandKind::init);
            expect(classify({"convert", "sfz"}) == halionbridge::detail::CliCommandKind::convert);
            expect(classify({"remap-vstpresets"}) == halionbridge::detail::CliCommandKind::remapVstPresets);
            expect(classify({"inspect-vstpresets"}) == halionbridge::detail::CliCommandKind::inspectVstPresets);
            expect(classify({"vstpreset-metadata"}) == halionbridge::detail::CliCommandKind::vstPresetMetadata);
            expect(classify({"--halionbridge-build-worker", "C:/build"}) == halionbridge::detail::CliCommandKind::buildWorker);
            expect(classify({"--halionbridge-scan-plugin"}) == halionbridge::detail::CliCommandKind::scanPluginWorker);
            expect(classify({"--halionbridge-cleanup-directory", "C:/temp"}) == halionbridge::detail::CliCommandKind::unknown);
            expect(classify({"C:/build"}) == halionbridge::detail::CliCommandKind::unknown);
        }

        beginTest("Argument Parsing - Build output directory");
        {
            auto tempDir = cleanTempDirectory("halionbridge_output_build_dir");
            auto outputDir = cleanTempDirectory("halionbridge_output_target_dir");
            tempDir.createDirectory();
            outputDir.deleteRecursively();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            {
                auto options = halionbridge::Bridge::parseArguments(
                    {tempDir.getFullPathName().toStdString(), "--output-directory", outputDir.getFullPathName().toStdString()});
                expect(options.has_value());
                if (options)
                {
                    expect(options->outputDirectory.has_value());
                    expect(*options->outputDirectory == halionbridge::detail::toStdPath(outputDir));
                }
            }

            {
                auto outputFile = tempDir.getChildFile("output-file");
                expect(outputFile.replaceWithText("not a directory"));

                auto options = halionbridge::Bridge::parseArguments(
                    {tempDir.getFullPathName().toStdString(), "--output-directory", outputFile.getFullPathName().toStdString()});
                expect(options.has_value());
                if (options)
                {
                    halionbridge::Bridge bridge;
                    expect(bridge.runDetailed(*options) == halionbridge::RunResult::invalidOptions);
                }
            }

            expect(!halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--output-directory"}).has_value());

            tempDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("VSTPreset Remap - argument parsing");
        {
            auto inputDir = cleanTempDirectory("halionbridge_remap_input");
            auto outputDir = cleanTempDirectory("halionbridge_remap_output");
            inputDir.createDirectory();
            outputDir.deleteRecursively();

            {
                auto options = halionbridge::Bridge::parseVstPresetRemapArguments(
                    {"--input-directory", inputDir.getFullPathName().toStdString(), "--output-directory",
                     outputDir.getFullPathName().toStdString(), "--old-root", "C:/old/Samples", "--new-root", "D:/new/Samples"});
                expect(options.has_value());
                if (options)
                {
                    expect(options->inputDirectory == halionbridge::detail::toStdPath(inputDir));
                    expect(options->outputDirectory == halionbridge::detail::toStdPath(outputDir));
                    expectEquals(options->oldRoot, std::string("C:/old/Samples"));
                    expectEquals(options->newRoot, std::string("D:/new/Samples"));
                    expectEquals(options->presetPluginCode, std::string("H7"));
                    expectEquals(options->timeoutSeconds, 3600);
                }
            }

            {
                auto options = halionbridge::Bridge::parseVstPresetRemapArguments(
                    {"--input-directory", inputDir.getFullPathName().toStdString(), "--output-directory",
                     outputDir.getFullPathName().toStdString(), "--old-root", "C:/old", "--new-root", "D:/new", "--preset-plugin-code",
                     "hs", "--timeout-seconds", "5", "--gui", "--nokill", "--force-scan"});
                expect(options.has_value());
                if (options)
                {
                    expectEquals(options->presetPluginCode, std::string("HS"));
                    expectEquals(options->timeoutSeconds, 5);
                    expect(options->showGui);
                    expect(options->noKill);
                    expect(options->forceScan);
                }
            }

            expect(!halionbridge::Bridge::parseVstPresetRemapArguments({"--input-directory", inputDir.getFullPathName().toStdString()})
                        .has_value());
            expect(!halionbridge::Bridge::parseVstPresetRemapArguments({"--input-directory", inputDir.getFullPathName().toStdString(),
                                                                        "--output-directory", outputDir.getFullPathName().toStdString(),
                                                                        "--old-root", "C:/old", "--new-root", "D:/new",
                                                                        "--preset-plugin-code", "XX"})
                        .has_value());
            expect(!halionbridge::Bridge::parseVstPresetRemapArguments({"--input-directory", inputDir.getFullPathName().toStdString(),
                                                                        "--output-directory", outputDir.getFullPathName().toStdString(),
                                                                        "--old-root", "C:/old", "--new-root", "D:/new", "--no-timeout",
                                                                        "--timeout-seconds", "5"})
                        .has_value());

            {
                const auto parseResult = halionbridge::detail::parseVstPresetRemapOptionsDetailed({});
                expect(!parseResult.options.has_value());
                expect(parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax);
                expect(!parseResult.diagnostics.empty());
            }

            {
                auto missingInput = cleanTempDirectory("halionbridge_remap_missing_input");
                missingInput.deleteRecursively();

                const auto args = std::vector<std::string>{"--input-directory",  missingInput.getFullPathName().toStdString(),
                                                           "--output-directory", outputDir.getFullPathName().toStdString(),
                                                           "--old-root",         "C:/old",
                                                           "--new-root",         "D:/new"};
                const auto parseResult = halionbridge::detail::parseVstPresetRemapOptionsDetailed(args);
                expect(!parseResult.options.has_value());
                expect(parseResult.errorKind == halionbridge::detail::CliParseErrorKind::validation);
                expect(!parseResult.diagnostics.empty());
            }

            inputDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("VSTPreset Remap - collection list runtime and copy helpers");
        {
            auto inputDir = cleanTempDirectory("halionbridge_remap_collect_input");
            auto stageDir = cleanTempDirectory("halionbridge_remap_collect_stage");
            auto outputDir = cleanTempDirectory("halionbridge_remap_collect_output");
            inputDir.createDirectory();
            stageDir.deleteRecursively();
            outputDir.deleteRecursively();

            expect(inputDir.getChildFile("alpha.vstpreset").replaceWithText("alpha"));
            expect(inputDir.getChildFile("nested").createDirectory());
            expect(inputDir.getChildFile("nested").getChildFile("beta.VSTPRESET").replaceWithText("beta"));
            expect(inputDir.getChildFile("ignore.txt").replaceWithText("ignore"));

            auto collection = halionbridge::detail::collectPresetRemapFiles(halionbridge::detail::toStdPath(inputDir));
            expect(collection.errors.empty());
            expectEquals(static_cast<int>(collection.files.size()), 2);
            if (collection.files.size() == 2)
            {
                expectEquals(collection.files[0].relativePath.generic_string(), std::string("alpha.vstpreset"));
                expectEquals(collection.files[1].relativePath.generic_string(), std::string("nested/beta.VSTPRESET"));
            }

            const auto listText = halionbridge::detail::createPresetRemapListText(collection.files);
            expect(listText.find("alpha.vstpreset\n") != std::string::npos);
            expect(listText.find("nested/beta.VSTPRESET\n") != std::string::npos);

            auto relativePresetPaths = std::vector<std::string>();
            for (const auto& file : collection.files)
                relativePresetPaths.push_back(file.relativePath.generic_string());

            const auto runtimeText = halionbridge::detail::createPresetRemapRuntimeModuleText(
                {halionbridge::detail::toStdPath(stageDir), relativePresetPaths, "C:\\old\\Samples", "D:\\new\\Samples", "HS", {}});
            expect(runtimeText.find("HALIONBRIDGE_PRESET_REMAP_ROOT") != std::string::npos);
            expect(runtimeText.find("HALIONBRIDGE_PROGRESS_LOG = nil") != std::string::npos);
            expect(runtimeText.find("HALIONBRIDGE_PRESET_REMAP_PRESETS") != std::string::npos);
            expect(runtimeText.find("\"alpha.vstpreset\"") != std::string::npos);
            expect(runtimeText.find("\"nested/beta.VSTPRESET\"") != std::string::npos);
            expect(runtimeText.find("HALIONBRIDGE_PRESET_REMAP_LIST") == std::string::npos);
            expect(runtimeText.find("C:/old/Samples/") != std::string::npos);
            expect(runtimeText.find("D:/new/Samples/") != std::string::npos);
            expect(runtimeText.find("halionbridge_preset_remap") != std::string::npos);

            const auto runtimeTextWithLog = halionbridge::detail::createPresetRemapRuntimeModuleText(
                {halionbridge::detail::toStdPath(stageDir), relativePresetPaths, "C:\\old\\Samples", "D:\\new\\Samples", "HS",
                 std::filesystem::path(
                     "C:\\Users\\Test\\Documents\\Steinberg\\HALion\\Library\\scripts\\halionbridge_progress_remap.log")});
            expect(
                runtimeTextWithLog.find("HALIONBRIDGE_PROGRESS_LOG = "
                                        "\"C:/Users/Test/Documents/Steinberg/HALion/Library/scripts/halionbridge_progress_remap.log\"") !=
                std::string::npos);

            std::vector<std::string> copyErrors;
            expect(
                halionbridge::detail::copyPresetRemapFilesToStage(collection.files, halionbridge::detail::toStdPath(stageDir), copyErrors));
            expect(copyErrors.empty());
            expect(stageDir.getChildFile("alpha.vstpreset").existsAsFile());
            expect(stageDir.getChildFile("nested").getChildFile("beta.VSTPRESET").existsAsFile());

            expect(!halionbridge::detail::copyPresetRemapFilesToStage(collection.files, halionbridge::detail::toStdPath(stageDir),
                                                                      copyErrors));

            copyErrors.clear();
            expect(halionbridge::detail::copyPresetRemapFilesFromStage(collection.files, halionbridge::detail::toStdPath(stageDir),
                                                                       halionbridge::detail::toStdPath(outputDir), copyErrors));
            expect(outputDir.getChildFile("alpha.vstpreset").existsAsFile());
            expect(outputDir.getChildFile("nested").getChildFile("beta.VSTPRESET").existsAsFile());

            auto emptyError = std::string();
            expect(!halionbridge::detail::isDirectoryEmpty(halionbridge::detail::toStdPath(outputDir), emptyError));
            expect(!emptyError.empty());

            inputDir.deleteRecursively();
            stageDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("VSTPreset Remap - cleanup deletes staged tree");
        {
            auto rootDir = cleanTempDirectory("halionbridge_remap_cleanup_root");
            rootDir.createDirectory();
            auto stageDir = rootDir.getChildFile("halionbridge-remap-unit");
            expect(stageDir.createDirectory());
            expect(stageDir.getChildFile("nested").createDirectory());
            expect(stageDir.getChildFile("alpha.vstpreset").replaceWithText("alpha"));
            expect(stageDir.getChildFile("nested").getChildFile("beta.VSTPRESET").replaceWithText("beta"));
            expect(stageDir.getChildFile("hbp_000001_i_50726F6772657373.vstpreset").replaceWithText("marker"));
            expect(stageDir.getChildFile("leftover.txt").replaceWithText("leftover"));

            auto cleanupError = std::string();
            expect(halionbridge::detail::cleanupPresetRemapStageDirectory(halionbridge::detail::toStdPath(stageDir),
                                                                          halionbridge::detail::toStdPath(rootDir), cleanupError));
            expect(cleanupError.empty());
            expect(!stageDir.exists());

            rootDir.deleteRecursively();
        }

        beginTest("VSTPreset Remap - cleanup tolerates missing staged directory");
        {
            auto rootDir = cleanTempDirectory("halionbridge_remap_cleanup_missing_known_root");
            rootDir.createDirectory();
            auto stageDir = rootDir.getChildFile("halionbridge-remap-missing-known");
            stageDir.deleteRecursively();

            auto cleanupError = std::string();
            expect(halionbridge::detail::cleanupPresetRemapStageDirectory(halionbridge::detail::toStdPath(stageDir),
                                                                          halionbridge::detail::toStdPath(rootDir), cleanupError));
            expect(cleanupError.empty());
            expect(!stageDir.exists());

            rootDir.deleteRecursively();
        }

        beginTest("VSTPreset Remap - cleanup refuses non-remap staging paths");
        {
            auto rootDir = cleanTempDirectory("halionbridge_remap_cleanup_refuse_root");
            rootDir.createDirectory();
            auto stageDir = rootDir.getChildFile("not-remap");
            expect(stageDir.createDirectory());

            auto cleanupError = std::string();
            expect(!halionbridge::detail::cleanupPresetRemapStageDirectory(halionbridge::detail::toStdPath(stageDir),
                                                                           halionbridge::detail::toStdPath(rootDir), cleanupError));
            expect(!cleanupError.empty());
            expect(stageDir.isDirectory());

            rootDir.deleteRecursively();
        }

        beginTest("VSTPreset Metadata - CSV parsing and writing");
        {
            const auto csv = "\xEF\xBB\xBF"
                             "filename_path,MediaAuthor,MediaComment\n"
                             "alpha.vstpreset,\"Author, One\",\"Line \"\"quoted\"\"\"\n";
            std::vector<std::string> errors;
            const auto records = halionbridge::detail::parseVstPresetMetadataCsv(csv, errors);
            expect(errors.empty());
            expectEquals(static_cast<int>(records.size()), 1);
            if (!records.empty())
            {
                expectEquals(records.front().filenamePath, std::string("alpha.vstpreset"));
                expectEquals(records.front().metadata.at("MediaAuthor"), std::string("Author, One"));
                expectEquals(records.front().metadata.at("MediaComment"), std::string("Line \"quoted\""));
            }

            const auto written = halionbridge::detail::writeVstPresetMetadataCsv(records);
            expect(written.find("filename_path") != std::string::npos);
            expect(written.find("target_preset_name") != std::string::npos);
            expect(written.find("\"Author, One\"") != std::string::npos);
            expect(written.find("\"Line \"\"quoted\"\"\"") != std::string::npos);
        }

        beginTest("VSTPreset Metadata - export and apply offline");
        {
            auto inputDir = cleanTempDirectory("halionbridge_metadata_input");
            auto outputDir = cleanTempDirectory("halionbridge_metadata_output");
            auto csvFile = cleanTempDirectory("halionbridge_metadata_csv").getChildFile("metadata.csv");
            auto exportedOutputCsv = cleanTempDirectory("halionbridge_metadata_output_csv").getChildFile("metadata.csv");
            inputDir.createDirectory();
            outputDir.deleteRecursively();
            csvFile.getParentDirectory().createDirectory();
            exportedOutputCsv.getParentDirectory().createDirectory();

            const auto sourceXml =
                std::string("\xEF\xBB\xBF"
                            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                            "<MetaInfo><Attribute id=\"MediaAuthor\" value=\"Old Author\" type=\"string\"/>"
                            "<Attribute id=\"MediaLibraryManufacturerName\" value=\"Old Manufacturer\" type=\"string\"/>"
                            "<Attribute id=\"MediaRating\" value=\"3\" type=\"int\"/>"
                            "<Attribute id=\"MusicalMoods\" value=\"Energetic\" type=\"string\"/>"
                            "<Attribute id=\"VST3UnitTypePath\" value=\"program\" type=\"string\" flags=\"hidden|writeProtected\"/>"
                            "<Attribute id=\"PlugInName\" value=\"HALion 7\" type=\"string\" flags=\"writeProtected\"/></MetaInfo>");
            expect(writeTestVstPreset(inputDir.getChildFile("alpha.vstpreset"), sourceXml));
            expect(inputDir.getChildFile("nested").createDirectory());
            expect(writeTestVstPreset(inputDir.getChildFile("nested").getChildFile("beta.vstpreset"), sourceXml));

            auto parseResult = parseTestVstPresetMetadataOptions({"export", "--input-directory", inputDir.getFullPathName().toStdString(),
                                                                  "--metadata-csv", csvFile.getFullPathName().toStdString()});
            expect(parseResult.options.has_value());
            if (parseResult.options)
            {
                const auto result = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
                expectEquals(result.exitCode, 0);
                expectEquals(static_cast<int>(result.diagnostics.size()), 1);
                if (!result.diagnostics.empty())
                {
                    expect(result.diagnostics.front().level == halionbridge::detail::CliDiagnosticLevel::info);
                    expect(result.diagnostics.front().message.find("Exported metadata for 1 .vstpreset file(s)") != std::string::npos);
                }
            }

            auto exportedText = csvFile.loadFileAsString().toStdString();
            const auto exportedHeader = exportedText.substr(0, exportedText.find('\n'));
            expect(exportedHeader.find("filename_path") == 0);
            expect(exportedHeader.find("target_preset_name") != std::string::npos);
            expect(exportedHeader.find("source_bank") == std::string::npos);
            expect(exportedHeader.find(",preset_name,") == std::string::npos);
            expect(exportedText.find("alpha.vstpreset") != std::string::npos);
            expect(exportedText.find("alpha.vstpreset,alpha,Old Author") != std::string::npos);
            expect(exportedText.find("nested/beta.vstpreset") == std::string::npos);
            expect(exportedText.find("Old Author") != std::string::npos);
            expect(exportedText.find("Old Manufacturer") != std::string::npos);
            expect(exportedText.find("Energetic") != std::string::npos);

            const auto applyCsv =
                "filename_path,target_preset_name,MediaAuthor,MediaLibraryManufacturerName,MediaComment,MediaRating,MusicalMoods,"
                "VST3UnitTypePath\n"
                "alpha.vstpreset,Renamed Alpha,New Author,New Manufacturer,Reviewed,4,Dark|Aggressive,program/layer\n"
                "nested/beta.vstpreset,Renamed Beta.vstpreset,New Author Nested,New Manufacturer Nested,,5,Bright,program/layer\n";
            expect(csvFile.replaceWithText(applyCsv));

            parseResult = parseTestVstPresetMetadataOptions(
                {"apply", "--input-directory", inputDir.getFullPathName().toStdString(), "--metadata-csv",
                 csvFile.getFullPathName().toStdString(), "--output-directory", outputDir.getFullPathName().toStdString(), "--recursive"});
            expect(parseResult.options.has_value());
            if (parseResult.options)
            {
                const auto result = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
                expectEquals(result.exitCode, 0);
                expectEquals(static_cast<int>(result.diagnostics.size()), 1);
                if (!result.diagnostics.empty())
                {
                    expect(result.diagnostics.front().level == halionbridge::detail::CliDiagnosticLevel::info);
                    expect(result.diagnostics.front().message.find("Applied metadata to 2 .vstpreset file(s)") != std::string::npos);
                }
            }

            expect(outputDir.getChildFile("Renamed Alpha.vstpreset").existsAsFile());
            expect(outputDir.getChildFile("nested").getChildFile("Renamed Beta.vstpreset").existsAsFile());
            expect(!outputDir.getChildFile("alpha.vstpreset").existsAsFile());
            expect(!outputDir.getChildFile("nested").getChildFile("beta.vstpreset").existsAsFile());

            parseResult =
                parseTestVstPresetMetadataOptions({"export", "--input-directory", outputDir.getFullPathName().toStdString(),
                                                   "--metadata-csv", exportedOutputCsv.getFullPathName().toStdString(), "--recursive"});
            expect(parseResult.options.has_value());
            if (parseResult.options)
            {
                const auto result = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
                expectEquals(result.exitCode, 0);
                expectEquals(static_cast<int>(result.diagnostics.size()), 1);
                if (!result.diagnostics.empty())
                {
                    expect(result.diagnostics.front().level == halionbridge::detail::CliDiagnosticLevel::info);
                    expect(result.diagnostics.front().message.find("Exported metadata for 2 .vstpreset file(s)") != std::string::npos);
                }
            }

            const auto outputCsvText = exportedOutputCsv.loadFileAsString().toStdString();
            expect(outputCsvText.find("Renamed Alpha.vstpreset") != std::string::npos);
            expect(outputCsvText.find("Renamed Alpha,New Author") != std::string::npos);
            expect(outputCsvText.find("New Author") != std::string::npos);
            expect(outputCsvText.find("New Manufacturer") != std::string::npos);
            expect(outputCsvText.find("Reviewed") != std::string::npos);
            expect(outputCsvText.find("Dark|Aggressive") != std::string::npos);
            expect(outputCsvText.find("PlugInName") == std::string::npos);

            inputDir.deleteRecursively();
            outputDir.deleteRecursively();
            csvFile.getParentDirectory().deleteRecursively();
            exportedOutputCsv.getParentDirectory().deleteRecursively();
        }

        beginTest("VSTPreset Metadata - strict apply rejects mismatched CSV");
        {
            auto inputDir = cleanTempDirectory("halionbridge_metadata_strict_input");
            auto outputDir = cleanTempDirectory("halionbridge_metadata_strict_output");
            auto csvFile = cleanTempDirectory("halionbridge_metadata_strict_csv").getChildFile("metadata.csv");
            inputDir.createDirectory();
            csvFile.getParentDirectory().createDirectory();
            outputDir.deleteRecursively();

            expect(writeTestVstPreset(inputDir.getChildFile("alpha.vstpreset"), ""));
            expect(csvFile.replaceWithText("filename_path,MediaAuthor\nother.vstpreset,Author\n"));

            const auto parseResult = parseTestVstPresetMetadataOptions(
                {"apply", "--input-directory", inputDir.getFullPathName().toStdString(), "--metadata-csv",
                 csvFile.getFullPathName().toStdString(), "--output-directory", outputDir.getFullPathName().toStdString()});
            expect(parseResult.options.has_value());
            if (parseResult.options)
            {
                const auto result = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
                expectEquals(result.exitCode, 1);
                expect(!result.diagnostics.empty());
            }

            inputDir.deleteRecursively();
            outputDir.deleteRecursively();
            csvFile.getParentDirectory().deleteRecursively();
        }

        beginTest("VSTPreset Metadata - apply sanitizes target preset names");
        {
            auto inputDir = cleanTempDirectory("halionbridge_metadata_sanitize_target_input");
            auto outputDir = cleanTempDirectory("halionbridge_metadata_sanitize_target_output");
            auto csvFile = cleanTempDirectory("halionbridge_metadata_sanitize_target_csv").getChildFile("metadata.csv");
            inputDir.createDirectory();
            csvFile.getParentDirectory().createDirectory();
            outputDir.deleteRecursively();

            const auto curlyApostropheName = std::string("Chickn\xE2\x80\x99") + "Dist";
            const auto csvText = std::string("filename_path,target_preset_name,MediaAuthor\n") +
                                 "why_me.vstpreset,WhY Me ?,Author\n"
                                 "spiceboy.vstpreset,SPICEBOY:-).vstpreset,Author\n"
                                 "chickn_dist.vstpreset," +
                                 curlyApostropheName + ",Author\n";

            expect(writeTestVstPreset(inputDir.getChildFile("why_me.vstpreset"), ""));
            expect(writeTestVstPreset(inputDir.getChildFile("spiceboy.vstpreset"), ""));
            expect(writeTestVstPreset(inputDir.getChildFile("chickn_dist.vstpreset"), ""));
            expect(csvFile.replaceWithText(juce::String::fromUTF8(csvText.data(), static_cast<int>(csvText.size()))));

            const auto parseResult = parseTestVstPresetMetadataOptions(
                {"apply", "--input-directory", inputDir.getFullPathName().toStdString(), "--metadata-csv",
                 csvFile.getFullPathName().toStdString(), "--output-directory", outputDir.getFullPathName().toStdString()});
            expect(parseResult.options.has_value());
            if (parseResult.options)
            {
                const auto result = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
                expectEquals(result.exitCode, 0);
                expectEquals(static_cast<int>(result.diagnostics.size()), 1);
                if (!result.diagnostics.empty())
                {
                    expect(result.diagnostics.front().level == halionbridge::detail::CliDiagnosticLevel::info);
                    expect(result.diagnostics.front().message.find("Applied metadata to 3 .vstpreset file(s)") != std::string::npos);
                }
            }

            expect(outputDir.getChildFile("WhY Me.vstpreset").existsAsFile());
            expect(outputDir.getChildFile("SPICEBOY-).vstpreset").existsAsFile());
            expect(outputDir.getChildFile(juce::String::fromUTF8((curlyApostropheName + ".vstpreset").c_str())).existsAsFile());
            expect(!outputDir.getChildFile("WhY Me ?.vstpreset").existsAsFile());
            expect(!outputDir.getChildFile("SPICEBOY:-).vstpreset").existsAsFile());

            inputDir.deleteRecursively();
            outputDir.deleteRecursively();
            csvFile.getParentDirectory().deleteRecursively();
        }

        beginTest("VSTPreset Metadata - apply rejects duplicate target preset names");
        {
            auto inputDir = cleanTempDirectory("halionbridge_metadata_duplicate_target_input");
            auto outputDir = cleanTempDirectory("halionbridge_metadata_duplicate_target_output");
            auto csvFile = cleanTempDirectory("halionbridge_metadata_duplicate_target_csv").getChildFile("metadata.csv");
            inputDir.createDirectory();
            csvFile.getParentDirectory().createDirectory();
            outputDir.deleteRecursively();

            expect(writeTestVstPreset(inputDir.getChildFile("alpha.vstpreset"), ""));
            expect(writeTestVstPreset(inputDir.getChildFile("beta.vstpreset"), ""));
            expect(csvFile.replaceWithText("filename_path,target_preset_name,MediaAuthor\n"
                                           "alpha.vstpreset,Duplicate,Author\n"
                                           "beta.vstpreset,duplicate?.vstpreset,Author\n"));

            const auto parseResult = parseTestVstPresetMetadataOptions(
                {"apply", "--input-directory", inputDir.getFullPathName().toStdString(), "--metadata-csv",
                 csvFile.getFullPathName().toStdString(), "--output-directory", outputDir.getFullPathName().toStdString()});
            expect(parseResult.options.has_value());
            if (parseResult.options)
            {
                const auto result = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
                expectEquals(result.exitCode, 1);
                expect(!result.diagnostics.empty());
            }

            inputDir.deleteRecursively();
            outputDir.deleteRecursively();
            csvFile.getParentDirectory().deleteRecursively();
        }

        beginTest("Build Worker - argument parsing and command construction");
        {
            auto tempDir = cleanTempDirectory("halionbridge_worker_build_dir");
            auto outputDir = cleanTempDirectory("halionbridge_worker_output_dir");
            tempDir.createDirectory();
            outputDir.deleteRecursively();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return { \"one\", \"two\", \"three\" }");

            auto pluginFile = tempDir.getChildFile("HALion 7.vst3");
            expect(pluginFile.replaceWithText("plugin"));
            auto resultFile = tempDir.getChildFile("worker-result.txt");

            auto workerArgs = std::vector<std::string>{halionbridge::detail::kBuildWorkerArgument,
                                                       tempDir.getFullPathName().toStdString(),
                                                       "--build-slice-start",
                                                       "2",
                                                       "--build-slice-count",
                                                       "1",
                                                       "--build-slice-total",
                                                       "3",
                                                       "--plugin",
                                                       pluginFile.getFullPathName().toStdString(),
                                                       "--output-directory",
                                                       outputDir.getFullPathName().toStdString(),
                                                       "--timeout-seconds",
                                                       "5",
                                                       "--worker-result-file",
                                                       resultFile.getFullPathName().toStdString(),
                                                       "--force-scan"};
            auto options = halionbridge::detail::parseBuildWorkerArguments(workerArgs);

            expect(options.has_value());
            if (options)
            {
                expect(halionbridge::detail::AppOptionsAccess::isBuildWorkerMode(*options));
                expectEquals(halionbridge::detail::AppOptionsAccess::buildSliceStart(*options), 2);
                expectEquals(halionbridge::detail::AppOptionsAccess::buildSliceCount(*options), 1);
                expectEquals(halionbridge::detail::AppOptionsAccess::buildSliceTotal(*options), 3);
                expectEquals(options->timeoutSeconds, 5);
                expect(options->forceScan);
                expect(options->pluginPathOverride.has_value());
                const auto& parsedResultFile = halionbridge::detail::AppOptionsAccess::buildWorkerResultFile(*options);
                expect(parsedResultFile.has_value());
                if (parsedResultFile)
                    expect(*parsedResultFile == std::filesystem::path(resultFile.getFullPathName().toStdString()));

                const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
                options->executableFile = halionbridge::detail::toStdPath(executable);
                const auto command = halionbridge::detail::makeBuildWorkerCommand(*options, 2, 1, 3);
                expect(command.size() >= 12);
                expectEquals(command[0], executable.getFullPathName());
                expectEquals(command[1], juce::String(halionbridge::detail::kBuildWorkerArgument));
                expectEquals(command[2], tempDir.getFullPathName());
                expect(command.contains("--build-slice-start"));
                expect(command.contains("--build-slice-count"));
                expect(command.contains("--build-slice-total"));
                expect(command.contains("--plugin"));
                expect(command.contains("--output-directory"));
                expect(command.contains("--timeout-seconds"));
                expect(command.contains("--force-scan"));
                expect(!command.contains("--no-timeout"));
                expect(!command.contains("--build-chunk-size"));
                expect(!command.contains("--fail-fast"));
                expect(!command.contains("--gui"));
                expect(!command.contains("--nokill"));
            }

            auto noTimeoutWorkerArgs = std::vector<std::string>{halionbridge::detail::kBuildWorkerArgument,
                                                                tempDir.getFullPathName().toStdString(),
                                                                "--build-slice-start",
                                                                "1",
                                                                "--build-slice-count",
                                                                "1",
                                                                "--build-slice-total",
                                                                "3",
                                                                "--no-timeout"};
            auto noTimeoutOptions = halionbridge::detail::parseBuildWorkerArguments(noTimeoutWorkerArgs);
            expect(noTimeoutOptions.has_value());
            if (noTimeoutOptions)
            {
                expectEquals(noTimeoutOptions->timeoutSeconds, 0);
                const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
                noTimeoutOptions->executableFile = halionbridge::detail::toStdPath(executable);
                const auto command = halionbridge::detail::makeBuildWorkerCommand(*noTimeoutOptions, 1, 1, 3);
                expect(command.contains("--no-timeout"));
                expect(!command.contains("--timeout-seconds"));
            }

            auto invalidZeroStart = std::vector<std::string>{halionbridge::detail::kBuildWorkerArgument,
                                                             tempDir.getFullPathName().toStdString(),
                                                             "--build-slice-start",
                                                             "0",
                                                             "--build-slice-count",
                                                             "1",
                                                             "--build-slice-total",
                                                             "3"};
            expect(!halionbridge::detail::parseBuildWorkerArguments(invalidZeroStart).has_value());

            auto invalidOutsideTotal = std::vector<std::string>{halionbridge::detail::kBuildWorkerArgument,
                                                                tempDir.getFullPathName().toStdString(),
                                                                "--build-slice-start",
                                                                "3",
                                                                "--build-slice-count",
                                                                "2",
                                                                "--build-slice-total",
                                                                "3"};
            expect(!halionbridge::detail::parseBuildWorkerArguments(invalidOutsideTotal).has_value());

            auto invalidGui = std::vector<std::string>{halionbridge::detail::kBuildWorkerArgument,
                                                       tempDir.getFullPathName().toStdString(),
                                                       "--build-slice-start",
                                                       "1",
                                                       "--build-slice-count",
                                                       "1",
                                                       "--build-slice-total",
                                                       "3",
                                                       "--gui"};
            expect(!halionbridge::detail::parseBuildWorkerArguments(invalidGui).has_value());

            tempDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("Build Worker - RunResult exit-code mapping");
        {
            for (const auto result :
                 {halionbridge::RunResult::success, halionbridge::RunResult::invalidOptions, halionbridge::RunResult::invalidBridge,
                  halionbridge::RunResult::runtimeSetupFailed, halionbridge::RunResult::anotherInstanceRunning,
                  halionbridge::RunResult::pluginNotFound, halionbridge::RunResult::pluginLoadFailed,
                  halionbridge::RunResult::startupStopped, halionbridge::RunResult::presetApplyFailed, halionbridge::RunResult::buildFailed,
                  halionbridge::RunResult::stopped, halionbridge::RunResult::timedOut, halionbridge::RunResult::cleanupFailed,
                  halionbridge::RunResult::inspectionFailed, halionbridge::RunResult::macroPageInjectionFailed})
            {
                const auto exitCode = halionbridge::detail::runResultToBuildWorkerExitCode(result);
                const auto mapped = halionbridge::detail::buildWorkerExitCodeToRunResult(exitCode);
                expect(mapped.has_value());
                if (mapped)
                    expect(*mapped == result);
            }

            expect(!halionbridge::detail::buildWorkerExitCodeToRunResult(9999).has_value());
        }

        beginTest("Argument Parsing - No-kill inspection hold");
        {
            auto tempDir = cleanTempDirectory("halionbridge_nokill_build_dir");
            tempDir.createDirectory();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            auto options = halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--nokill"});
            expect(options.has_value());
            if (options)
                expect(options->noKill);

            tempDir.deleteRecursively();
        }

        beginTest("Argument Parsing - Forced plugin scan");
        {
            auto tempDir = cleanTempDirectory("halionbridge_force_scan_build_dir");
            tempDir.createDirectory();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            auto options = halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString(), "--force-scan"});
            expect(options.has_value());
            if (options)
                expect(options->forceScan);

            tempDir.deleteRecursively();
        }

        beginTest("Bridge Run - Concurrent runtime staging is rejected");
        {
            auto tempDir = cleanTempDirectory("halionbridge_lock_build_dir");
            tempDir.createDirectory();
            tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return {}");

            auto lockHolderDir = cleanTempDirectory("halionbridge_lock_holder");
            expect(lockHolderDir.createDirectory());
            const auto readyFile = lockHolderDir.getChildFile("ready.txt");
            const auto releaseFile = lockHolderDir.getChildFile("release.txt");

            juce::ChildProcess lockHolder;
            const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
            const auto childStarted = lockHolder.start(juce::StringArray{executable.getFullPathName(), kHoldScriptLockArgument,
                                                                         readyFile.getFullPathName(), releaseFile.getFullPathName()});
            expect(childStarted);
            expect(childStarted && waitForFileToExist(readyFile, 5000));

            halionbridge::AppOptions options;
            options.buildDirectory = halionbridge::detail::toStdPath(tempDir);

            halionbridge::Bridge bridge;
            expect(bridge.runDetailed(options) == halionbridge::RunResult::anotherInstanceRunning);

            expect(releaseFile.replaceWithText("release"));
            if (childStarted)
            {
                expect(lockHolder.waitForProcessToFinish(5000));
                expectEquals(static_cast<int>(lockHolder.getExitCode()), 0);
                if (lockHolder.isRunning())
                    lockHolder.kill();
            }

            lockHolderDir.deleteRecursively();
            tempDir.deleteRecursively();
        }

        beginTest("Argument Parsing - Missing values and unknown arguments");
        {
            expect(!halionbridge::Bridge::parseArguments({"--plugin"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({"--unknown"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({"--build-dir"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({"--state"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({"--vstpreset"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({"--plugin-only"}).has_value());
            expect(!halionbridge::Bridge::parseArguments({"--plugin-class-id"}).has_value());
        }

        beginTest("Build File Module Name Parsing");
        {
            auto names = halionbridge::Bridge::parseBuildFileModuleNames(R"(
                local ignored = "not_a_build_entry"
                -- "commented_module"
                --[[
                    "block_commented_module"
                ]]
                --[==[
                    "leveled_block_commented_module"
                ]==]
                return {
                    "jad_kick_builder",
                    'snare_builder.lua',
                    "escaped\\path.lua",
                    "line\nbreak.lua",
                    "quote\"module.lua",
                    nested = { "nested_module" },
                    label = "metadata literal",
                    "jad_kick_builder"
                }
            )");

            expectEquals(static_cast<int>(names.size()), 5);
            expect(contains(names, "jad_kick_builder"));
            expect(contains(names, "snare_builder.lua"));
            expect(contains(names, "escaped\\path.lua"));
            expect(contains(names, "line\nbreak.lua"));
            expect(contains(names, "quote\"module.lua"));
            expect(!contains(names, "not_a_build_entry"));
            expect(!contains(names, "commented_module"));
            expect(!contains(names, "block_commented_module"));
            expect(!contains(names, "leveled_block_commented_module"));
            expect(!contains(names, "nested_module"));
            expect(!contains(names, "metadata literal"));
        }

        beginTest("Build File Generation - creates sorted top-level index");
        {
            auto tempDir = cleanTempDirectory("halionbridge_build_file_generation");
            expect(tempDir.createDirectory());
            expect(tempDir.getChildFile("002_second.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("001_first.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("halionbridge_runtime.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("halionbridge_builder.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("builder_bootstrap.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("halionbridge-sfz.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("halionbridge-dx7.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("HALIONBRIDGE_RUNTIME.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("HALIONBRIDGE_BUILDER.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("BUILDER_BOOTSTRAP.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("HALIONBRIDGE-SFZ.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("HALIONBRIDGE-DX7.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("nested").createDirectory());
            expect(tempDir.getChildFile("nested").getChildFile("000_nested.lua").replaceWithText("return {}"));

            const auto result = halionbridge::detail::generateBuildFile(tempDir, false);
            expect(result.succeeded);
            expectEquals(static_cast<int>(result.moduleNames.size()), 2);
            if (result.moduleNames.size() == 2)
            {
                expectEquals(result.moduleNames[0], juce::String("001_first.lua"));
                expectEquals(result.moduleNames[1], juce::String("002_second.lua"));
            }

            const auto generatedNames = halionbridge::Bridge::parseBuildFileModuleNames(result.buildFile.loadFileAsString().toStdString());
            expectEquals(static_cast<int>(generatedNames.size()), 2);
            expect(contains(generatedNames, "001_first.lua"));
            expect(contains(generatedNames, "002_second.lua"));
            expect(!contains(generatedNames, "halionbridge_runtime.lua"));
            expect(!contains(generatedNames, "halionbridge_builder.lua"));
            expect(!contains(generatedNames, "builder_bootstrap.lua"));
            expect(!contains(generatedNames, "halionbridge-sfz.lua"));
            expect(!contains(generatedNames, "halionbridge-dx7.lua"));
            expect(!contains(generatedNames, "HALIONBRIDGE_RUNTIME.lua"));
            expect(!contains(generatedNames, "HALIONBRIDGE_BUILDER.lua"));
            expect(!contains(generatedNames, "BUILDER_BOOTSTRAP.lua"));
            expect(!contains(generatedNames, "HALIONBRIDGE-SFZ.lua"));
            expect(!contains(generatedNames, "HALIONBRIDGE-DX7.lua"));
            expect(!contains(generatedNames, "000_nested.lua"));

            tempDir.deleteRecursively();
        }

        beginTest("Init Command - validates arguments and warns about helper modules");
        {
            auto tempDir = cleanTempDirectory("halionbridge_init_command");
            expect(tempDir.createDirectory());
            expect(tempDir.getChildFile("001_first.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("helper.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("halionbridge-sfz.lua").replaceWithText("return {}"));
            expect(tempDir.getChildFile("halionbridge-dx7.lua").replaceWithText("return {}"));

            auto result = halionbridge::detail::runInitCommand(juce::StringArray{"init"});
            expectEquals(result.exitCode, 1);
            expect(result.message.contains("requires a build directory"));

            result = halionbridge::detail::runInitCommand(juce::StringArray{"init", "--unknown"});
            expectEquals(result.exitCode, 1);
            expect(result.message.contains("Unknown init argument"));

            result = halionbridge::detail::runInitCommand(juce::StringArray{
                "init", tempDir.getFullPathName(), cleanTempDirectory("halionbridge_init_command_other").getFullPathName()});
            expectEquals(result.exitCode, 1);
            expect(result.message.contains("exactly one build directory"));

            const auto missingDir = cleanTempDirectory("halionbridge_init_command_missing");
            missingDir.deleteRecursively();
            result = halionbridge::detail::runInitCommand(juce::StringArray{"init", missingDir.getFullPathName()});
            expectEquals(result.exitCode, 1);
            expect(result.message.contains("does not exist"));

            result = halionbridge::detail::runInitCommand(juce::StringArray{"init", tempDir.getFullPathName()});
            expectEquals(result.exitCode, 0);
            expectEquals(static_cast<int>(result.moduleNames.size()), 2);
            expect(result.warning.contains("helper modules"));
            expect(tempDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(tempDir.getChildFile("halionbridge_build.lua").loadFileAsString().contains("helper.lua"));
            expect(!tempDir.getChildFile("halionbridge_build.lua").loadFileAsString().contains("halionbridge-sfz.lua"));
            expect(!tempDir.getChildFile("halionbridge_build.lua").loadFileAsString().contains("halionbridge-dx7.lua"));

            result = halionbridge::detail::runInitCommand(juce::StringArray{"init", tempDir.getFullPathName()});
            expectEquals(result.exitCode, 1);
            expect(result.message.contains("already exists"));

            expect(tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return { \"manual.lua\" }\n"));
            result = halionbridge::detail::runInitCommand(juce::StringArray{"init", tempDir.getFullPathName(), "--overwrite"});
            expectEquals(result.exitCode, 0);
            expect(tempDir.getChildFile("halionbridge_build.lua").loadFileAsString().contains("001_first.lua"));
            expect(!tempDir.getChildFile("halionbridge_build.lua").loadFileAsString().contains("manual.lua"));

            tempDir.deleteRecursively();
        }

        beginTest("Build File Generation - refuses and overwrites existing file explicitly");
        {
            auto tempDir = cleanTempDirectory("halionbridge_build_file_overwrite");
            expect(tempDir.createDirectory());
            const auto buildFile = tempDir.getChildFile("halionbridge_build.lua");
            expect(tempDir.getChildFile("001_first.lua").replaceWithText("return {}"));
            expect(buildFile.replaceWithText("return { \"manual.lua\" }\n"));

            auto result = halionbridge::detail::generateBuildFile(tempDir, false);
            expect(!result.succeeded);
            expect(buildFile.loadFileAsString().contains("manual.lua"));

            result = halionbridge::detail::generateBuildFile(tempDir, true);
            expect(result.succeeded);
            expect(buildFile.loadFileAsString().contains("001_first.lua"));
            expect(!buildFile.loadFileAsString().contains("manual.lua"));

            tempDir.deleteRecursively();
        }

        beginTest("Build File Generation - missing index with Lua files fails normal build parsing");
        {
            auto tempDir = cleanTempDirectory("halionbridge_missing_build_file_with_lua");
            expect(tempDir.createDirectory());
            expect(tempDir.getChildFile("001_first.lua").replaceWithText("return {}"));
            expect(halionbridge::detail::hasTopLevelLuaBuildScripts(tempDir));
            expect(!halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString()}).has_value());

            tempDir.deleteRecursively();
        }

        beginTest("Build File Generation - empty directory has no Lua build scripts");
        {
            auto tempDir = cleanTempDirectory("halionbridge_missing_build_file_empty");
            expect(tempDir.createDirectory());
            expect(!halionbridge::detail::hasTopLevelLuaBuildScripts(tempDir));
            expect(!halionbridge::Bridge::parseArguments({tempDir.getFullPathName().toStdString()}).has_value());

            tempDir.deleteRecursively();
        }

#if HALIONBRIDGE_ENABLE_CONVERTERS
        beginTest("Converter Options - preset output type and target are shared and defensive");
        {
            const auto defaults =
                halionbridge::converters::parseCommonConverterArguments(std::vector<std::string>{"source", "output", "--recursive"});
            expectEquals(defaults.result.exitCode, 0);
            expect(defaults.presetOutputType == halionbridge::converters::PresetOutputType::program);
            expect(defaults.presetTarget == halionbridge::converters::PresetTarget::halion);
            expectEquals(static_cast<int>(defaults.remainingArguments.size()), 3);

            const auto explicitProgram =
                halionbridge::converters::parseCommonConverterArguments(std::vector<std::string>{"source", "--preset-type", "program"});
            expectEquals(explicitProgram.result.exitCode, 0);
            expect(explicitProgram.presetOutputType == halionbridge::converters::PresetOutputType::program);
            expectEquals(static_cast<int>(explicitProgram.remainingArguments.size()), 1);

            const auto layer = halionbridge::converters::parseCommonConverterArguments(
                std::vector<std::string>{"source", "--preset-type", "layer", "--overwrite"});
            expectEquals(layer.result.exitCode, 0);
            expect(layer.presetOutputType == halionbridge::converters::PresetOutputType::layer);
            expectEquals(static_cast<int>(layer.remainingArguments.size()), 2);
            expectEquals(layer.remainingArguments[0], std::string{"source"});
            expectEquals(layer.remainingArguments[1], std::string{"--overwrite"});

            const auto sonic = halionbridge::converters::parseCommonConverterArguments(
                std::vector<std::string>{"source", "--preset-target", "halion-sonic", "--overwrite"});
            expectEquals(sonic.result.exitCode, 0);
            expect(sonic.presetOutputType == halionbridge::converters::PresetOutputType::program);
            expect(sonic.presetTarget == halionbridge::converters::PresetTarget::halionSonic);
            expectEquals(static_cast<int>(sonic.remainingArguments.size()), 2);
            expectEquals(sonic.remainingArguments[0], std::string{"source"});
            expectEquals(sonic.remainingArguments[1], std::string{"--overwrite"});

            const auto missing =
                halionbridge::converters::parseCommonConverterArguments(std::vector<std::string>{"source", "--preset-type"});
            expectEquals(missing.result.exitCode, 1);
            expect(missing.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

            const auto invalid =
                halionbridge::converters::parseCommonConverterArguments(std::vector<std::string>{"source", "--preset-type", "Program"});
            expectEquals(invalid.result.exitCode, 1);
            expect(invalid.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

            const auto duplicate = halionbridge::converters::parseCommonConverterArguments(
                std::vector<std::string>{"source", "--preset-type", "program", "--preset-type", "layer"});
            expectEquals(duplicate.result.exitCode, 1);
            expect(duplicate.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

            const auto missingTarget =
                halionbridge::converters::parseCommonConverterArguments(std::vector<std::string>{"source", "--preset-target"});
            expectEquals(missingTarget.result.exitCode, 1);
            expect(missingTarget.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

            const auto invalidTarget = halionbridge::converters::parseCommonConverterArguments(
                std::vector<std::string>{"source", "--preset-target", "HALion-Sonic"});
            expectEquals(invalidTarget.result.exitCode, 1);
            expect(invalidTarget.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

            const auto duplicateTarget = halionbridge::converters::parseCommonConverterArguments(
                std::vector<std::string>{"source", "--preset-target", "halion", "--preset-target", "halion-sonic"});
            expectEquals(duplicateTarget.result.exitCode, 1);
            expect(duplicateTarget.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

            const auto sonicLayer = halionbridge::converters::parseCommonConverterArguments(
                std::vector<std::string>{"source", "--preset-type", "layer", "--preset-target", "halion-sonic"});
            expectEquals(sonicLayer.result.exitCode, 1);
            expect(sonicLayer.result.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);
        }

        beginTest("Converter Registry - compiled converters are listed");
        {
            halionbridge::converters::ConverterRegistry registry;
            halionbridge::converters::registerCompiledConverters(registry);

            const auto converters = registry.list();
            expect(!converters.empty());
            const auto* sfzConverter = registry.find("sfz");
            expect(sfzConverter != nullptr);
#if defined(HALIONBRIDGE_ENABLE_CONVERTER_DX7) && HALIONBRIDGE_ENABLE_CONVERTER_DX7
            const auto* dx7Converter = registry.find("dx7");
            expect(dx7Converter != nullptr);
            if (dx7Converter != nullptr)
            {
                expect(dx7Converter->validateArguments != nullptr);
                expect(dx7Converter->visibility == halionbridge::converters::ConverterVisibility::listed);
                expect(dx7Converter->sourcePathKind == halionbridge::converters::ConverterSourcePathKind::fileOrDirectory);
                expect(dx7Converter->helpText != nullptr && dx7Converter->helpText().find("--continue-on-error") != std::string::npos);
                expect(dx7Converter->helpText != nullptr &&
                       dx7Converter->helpText().find("--preset-type <program|layer>") != std::string::npos);
                expect(dx7Converter->helpText != nullptr &&
                       dx7Converter->helpText().find("--preset-target <halion|halion-sonic>") != std::string::npos);
                const auto recoveryArgs = std::vector<std::string>{juce::File::getCurrentWorkingDirectory().getFullPathName().toStdString(),
                                                                   "--continue-on-error"};
                const auto recoveryValidation = dx7Converter->validateArguments(recoveryArgs);
                expectEquals(recoveryValidation.exitCode, 0);
                expect(recoveryValidation.errorKind == halionbridge::converters::ConverterArgumentErrorKind::none);

                const auto invalidPresetType = dx7Converter->validateArguments(std::vector<std::string>{"--preset-type", "invalid"});
                expectEquals(invalidPresetType.exitCode, 1);
                expect(invalidPresetType.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);

                const auto duplicatePresetType =
                    dx7Converter->validateArguments(std::vector<std::string>{"--preset-type", "program", "--preset-type", "layer"});
                expectEquals(duplicatePresetType.exitCode, 1);
                expect(duplicatePresetType.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);
            }
#endif
            expect(registry.find("missing") == nullptr);
            if (sfzConverter != nullptr)
            {
                expect(sfzConverter->validateArguments != nullptr);
                expect(sfzConverter->visibility == halionbridge::converters::ConverterVisibility::listed);
                expect(sfzConverter->sourcePathKind == halionbridge::converters::ConverterSourcePathKind::fileOrDirectory);
                expect(sfzConverter->helpText != nullptr &&
                       sfzConverter->helpText().find("--preset-type <program|layer>") != std::string::npos);
                expect(sfzConverter->helpText != nullptr &&
                       sfzConverter->helpText().find("--preset-target <halion|halion-sonic>") != std::string::npos);
                const auto emptyArgs = std::vector<std::string>{};
                const auto missingRequired = sfzConverter->validateArguments(emptyArgs);
                expectEquals(missingRequired.exitCode, 1);
                expect(missingRequired.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);
                expect(!missingRequired.diagnostics.empty());

                const auto missingSourceDirectory = cleanTempDirectory("halionbridge_sfz_missing_preflight");
                missingSourceDirectory.deleteRecursively();
                const auto missingSourceArgs = std::vector<std::string>{missingSourceDirectory.getFullPathName().toStdString()};
                const auto missingSource = sfzConverter->validateArguments(missingSourceArgs);
                expectEquals(missingSource.exitCode, 1);
                expect(missingSource.errorKind == halionbridge::converters::ConverterArgumentErrorKind::validation);
                expect(!missingSource.diagnostics.empty());

                const auto missingPresetType = sfzConverter->validateArguments(std::vector<std::string>{"--preset-type"});
                expectEquals(missingPresetType.exitCode, 1);
                expect(missingPresetType.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax);
            }

            auto duplicate = halionbridge::converters::ConverterDefinition{
                "sfz", "Duplicate", "Duplicate", converters.front().run, converters.front().runWithContext, nullptr};
            expect(!registry.registerConverter(duplicate));

            auto contextOnly = halionbridge::converters::ConverterDefinition{
                "context-only",
                "Context Only",
                "Context Only",
                nullptr,
                [](std::span<const std::string>, const halionbridge::converters::ConverterRunContext&)
                { return halionbridge::converters::ConverterResult{0, {}}; },
                nullptr};
            expect(registry.registerConverter(contextOnly));

            auto hidden = halionbridge::converters::ConverterDefinition{"hidden",
                                                                        "Hidden",
                                                                        "Hidden test converter",
                                                                        [](std::span<const std::string>) { return halionbridge::converters::ConverterResult{0, {}}; },
                                                                        nullptr,
                                                                        nullptr};
            hidden.visibility = halionbridge::converters::ConverterVisibility::incognito;
            expect(registry.registerConverter(hidden));
            expect(registry.find("hidden") != nullptr);

            const auto visibleConverters = registry.listVisible();
            expect(std::none_of(visibleConverters.begin(), visibleConverters.end(),
                                [](const halionbridge::converters::ConverterDefinition& definition) { return definition.id == "hidden"; }));
        }

        beginTest("SFZ Helper Lua - exposes conservative v1 API");
        {
            const auto helperFile = juce::File::getCurrentWorkingDirectory()
                                        .getChildFile("converters")
                                        .getChildFile("sfz")
                                        .getChildFile("lua")
                                        .getChildFile("halionbridge-sfz.lua");
            expect(helperFile.existsAsFile());

            const auto source = helperFile.loadFileAsString();
            expect(source.contains("hb.version = 1"));
            expect(source.contains("hb.capabilities = {"));
            expect(source.contains("sample_zones = true"));
            expect(source.contains("volume = true"));
            expect(source.contains("pan = true"));
            expect(source.contains("sample_offset = true"));
            expect(source.contains("sample_end = true"));
            expect(source.contains("crossfade = true"));
            expect(source.contains("function hb.ok"));
            expect(source.contains("function hb.fail"));
            expect(source.contains("function hb.warn"));
            expect(source.contains("function hb.unsupported"));
            expect(source.contains("function hb.path_join"));
            expect(source.contains("function hb.sample_path"));
            expect(source.contains("function hb.region_mapping"));
            expect(source.contains("function hb.region_label"));
            expect(source.contains("function hb.set_parameter_required"));
            expect(source.contains("function hb.set_parameter_if_available"));
            expect(source.contains("function hb.assign_field_required"));
            expect(source.contains("function hb.create_layer"));
            expect(source.contains("function hb.create_sample_zone"));
            expect(source.contains("pcall(function()\n        return Layer()"));
            expect(source.contains("pcall(function()\n        return Zone()"));
            expect(source.contains("\"InheritVelocitySettings\", false"));
            expect(source.contains("\"VelocityToLevelCurve\", 1"));
            expect(source.contains("\"SampleOsc.Level\", sample_osc_level_db"));
            expect(source.contains("\"Amp.Pan\", amp_pan"));
            expect(source.contains("function hb.apply_crossfade_required"));
            expect(source.contains("\"Amp.CrossfadePitch\", true"));
            expect(source.contains("\"Amp.CrossfadeVelocity\", true"));
            expect(!source.contains("type(Layer) ~= \"function\""));
            expect(!source.contains("type(Zone) ~= \"function\""));
            expect(source.contains("function sfz_inclusive_end_to_halion_marker"));
            expect(source.contains("return sample_index + 1"));
            expect(source.contains("function hb.set_amp_envelope_required"));
            expect(source.contains("function hb.append_sample_zone"));
            expect(source.contains("function hb.save_preset"));
            expect(source.contains("function hb.save_layer_preset"));
            expect(source.contains("local preset_plugin_code = { halion = \"H7\", [\"halion-sonic\"] = \"HS\" }"));

            juce::MemoryBlock data;
            expect(helperFile.loadFileAsData(data));
            const auto bytes = asBytes(data);
            expect(std::none_of(bytes.begin(), bytes.end(),
                                [](const std::byte value) { return value == std::byte{static_cast<unsigned char>('\r')}; }));
        }

        beginTest("Converter Emitter - deterministic build directory output");
        {
            auto tempDir = cleanTempDirectory("halionbridge_converter_emitter");
            const auto outputDirectory = halionbridge::detail::toStdPath(tempDir);

            auto request = halionbridge::converters::BuildDirectoryRequest{};
            request.outputDirectory = outputDirectory;
            request.scripts.push_back(halionbridge::converters::GeneratedLuaScript{"001_a.lua", "001_a.lua", "return {}\n"});
            request.scripts.push_back(
                halionbridge::converters::GeneratedLuaScript{"002_quote\"name.lua", "002_quote.lua", "return \"quoted\"\n"});
            request.scripts.push_back(halionbridge::converters::GeneratedLuaScript{
                "", "halionbridge-sfz.lua", "return {}\n", halionbridge::converters::GeneratedLuaFileRole::helperModule});

            auto result = halionbridge::converters::writeBuildDirectory(request);
            expect(result.succeeded);
            expectEquals(static_cast<int>(result.generatedLuaFiles.size()), 3);

            const auto buildFile = tempDir.getChildFile("halionbridge_build.lua");
            const auto buildText = buildFile.loadFileAsString();
            expect(buildText.contains("\"001_a.lua\""));
            expect(buildText.contains("\"002_quote\\\"name.lua\""));
            expect(!buildText.contains("halionbridge-sfz.lua"));
            expect(tempDir.getChildFile("halionbridge-sfz.lua").existsAsFile());

            auto refused = halionbridge::converters::writeBuildDirectory(request);
            expect(!refused.succeeded);
            expect(!refused.diagnostics.empty());

            request.overwrite = true;
            auto overwritten = halionbridge::converters::writeBuildDirectory(request);
            expect(overwritten.succeeded);
            expect(buildFile.loadFileAsString().contains("\"001_a.lua\""));
            expect(tempDir.getChildFile("001_a.lua").loadFileAsString() == "return {}\n");

            juce::Array<juce::File> transactionFiles;
            tempDir.findChildFiles(transactionFiles, juce::File::findFiles, false, ".halionbridge-*");
            expectEquals(transactionFiles.size(), 0);

            tempDir.deleteRecursively();
        }

        beginTest("Converter Emitter - rejects non-regular overwrite targets before writing");
        {
            auto tempDir = cleanTempDirectory("halionbridge_converter_emitter_nonregular");
            expect(tempDir.createDirectory());
            expect(tempDir.getChildFile("halionbridge_build.lua").replaceWithText("return { \"manual.lua\" }\n"));
            expect(tempDir.getChildFile("valid.lua").createDirectory());

            auto request = halionbridge::converters::BuildDirectoryRequest{};
            request.outputDirectory = halionbridge::detail::toStdPath(tempDir);
            request.overwrite = true;
            request.scripts.push_back(halionbridge::converters::GeneratedLuaScript{"valid.lua", "valid.lua", "return {}\n"});

            auto result = halionbridge::converters::writeBuildDirectory(request);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "not-regular-file"));
            expect(tempDir.getChildFile("halionbridge_build.lua").loadFileAsString().contains("manual.lua"));
            expect(tempDir.getChildFile("valid.lua").isDirectory());

            juce::Array<juce::File> transactionFiles;
            tempDir.findChildFiles(transactionFiles, juce::File::findFiles, false, ".halionbridge-*");
            expectEquals(transactionFiles.size(), 0);

            tempDir.deleteRecursively();
        }

        beginTest("Converter Emitter - rejects unsafe and duplicate generated names");
        {
            auto tempDir = cleanTempDirectory("halionbridge_converter_emitter_invalid");
            const auto outputDirectory = halionbridge::detail::toStdPath(tempDir);

            auto request = halionbridge::converters::BuildDirectoryRequest{};
            request.outputDirectory = outputDirectory;
            request.scripts.push_back(halionbridge::converters::GeneratedLuaScript{"valid.lua", "valid.lua", "return {}\n"});

            const auto expectRejectedFileName = [&](const std::string& fileName)
            {
                auto invalid = request;
                invalid.scripts.front().fileName = fileName;
                const auto result = halionbridge::converters::writeBuildDirectory(invalid);
                expect(!result.succeeded);
                expect(containsDiagnosticCode(result.diagnostics, "invalid-script-filename"));
            };

            expectRejectedFileName("");
            expectRejectedFileName(".");
            expectRejectedFileName("..");
            expectRejectedFileName("../escape.lua");
            expectRejectedFileName("nested/script.lua");
            expectRejectedFileName("C:/escape.lua");
            expectRejectedFileName("script.txt");

            auto duplicateFile = request;
            duplicateFile.scripts.push_back(halionbridge::converters::GeneratedLuaScript{"other.lua", "VALID.lua", "return {}\n"});
            auto result = halionbridge::converters::writeBuildDirectory(duplicateFile);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "duplicate-script-filename"));

            auto duplicateModule = request;
            duplicateModule.scripts.push_back(halionbridge::converters::GeneratedLuaScript{"VALID.lua", "other.lua", "return {}\n"});
            result = halionbridge::converters::writeBuildDirectory(duplicateModule);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "duplicate-module-name"));

            auto duplicateEffectiveModule = request;
            duplicateEffectiveModule.scripts.push_back(halionbridge::converters::GeneratedLuaScript{"valid", "other.lua", "return {}\n"});
            result = halionbridge::converters::writeBuildDirectory(duplicateEffectiveModule);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "duplicate-module-name"));

            auto helperOnly = halionbridge::converters::BuildDirectoryRequest{};
            helperOnly.outputDirectory = outputDirectory;
            helperOnly.scripts.push_back(halionbridge::converters::GeneratedLuaScript{
                "", "halionbridge-sfz.lua", "return {}\n", halionbridge::converters::GeneratedLuaFileRole::helperModule});
            result = halionbridge::converters::writeBuildDirectory(helperOnly);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "no-build-entrypoints"));

            auto roleIsAuthoritative = request;
            roleIsAuthoritative.scripts.front().moduleName = "halionbridge-sfz.lua";
            roleIsAuthoritative.scripts.front().fileName = "halionbridge-sfz.lua";
            result = halionbridge::converters::writeBuildDirectory(roleIsAuthoritative);
            expect(result.succeeded);

            tempDir.deleteRecursively();
        }

        beginTest("SFZ Converter - validates source paths");
        {
            const auto tempDir = cleanTempDirectory("halionbridge_sfz_validation");
            expect(tempDir.createDirectory());
            const auto outputDirectory = halionbridge::detail::toStdPath(cleanTempDirectory("halionbridge_sfz_validation_out"));

            auto missingOptions = halionbridge::converters::sfz::ConversionOptions{};
            missingOptions.sourceDirectory = halionbridge::detail::toStdPath(tempDir.getChildFile("missing"));
            missingOptions.outputDirectory = outputDirectory;
            auto result = halionbridge::converters::sfz::convertDirectory(missingOptions);
            expect(!result.succeeded);

            const auto fileSource = tempDir.getChildFile("instrument.txt");
            expect(fileSource.replaceWithText("not sfz\n"));
            auto fileOptions = halionbridge::converters::sfz::ConversionOptions{};
            fileOptions.sourcePath = halionbridge::detail::toStdPath(fileSource);
            fileOptions.outputDirectory = outputDirectory;
            result = halionbridge::converters::sfz::convertSource(fileOptions);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "source-not-sfz"));

            const auto emptyDirectory = cleanTempDirectory("halionbridge_sfz_empty");
            expect(emptyDirectory.createDirectory());
            auto emptyOptions = halionbridge::converters::sfz::ConversionOptions{};
            emptyOptions.sourceDirectory = halionbridge::detail::toStdPath(emptyDirectory);
            emptyOptions.outputDirectory = outputDirectory;
            result = halionbridge::converters::sfz::convertDirectory(emptyOptions);
            expect(!result.succeeded);

            tempDir.deleteRecursively();
            emptyDirectory.deleteRecursively();
        }

        beginTest("SFZ Converter CLI - output directory is optional");
        {
            halionbridge::converters::ConverterRegistry registry;
            halionbridge::converters::registerCompiledConverters(registry);
            const auto* converter = registry.find("sfz");
            expect(converter != nullptr);
            expect(converter != nullptr && converter->run != nullptr);

            const auto runSfzConverter = [converter](const std::vector<std::string>& args)
            { return converter->run(std::span<const std::string>{args.data(), args.size()}); };

            expect(runSfzConverter({}).exitCode != 0);
            expect(runSfzConverter({"a", "b", "c"}).exitCode != 0);

            auto sourceDir = cleanTempDirectory("halionbridge_sfz_cli_source_root");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("instrument.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 lovel=0 hivel=127 pitch_keycenter=60\n"));

            auto result = runSfzConverter({sourceDir.getFullPathName().toStdString()});
            expectEquals(result.exitCode, 0);
            expect(sourceDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(sourceDir.getChildFile("halionbridge-sfz.lua").existsAsFile());
            expect(sourceDir.getChildFile("000_instrument.lua").existsAsFile());

            result = runSfzConverter({sourceDir.getFullPathName().toStdString()});
            expect(result.exitCode != 0);
            expect(containsDiagnosticCode(result.diagnostics, "already-exists"));

            result = runSfzConverter({sourceDir.getFullPathName().toStdString(), "--overwrite"});
            expectEquals(result.exitCode, 0);

            if (converter->runWithContext != nullptr)
            {
                std::vector<halionbridge::converters::Diagnostic> streamedDiagnostics;
                auto context = halionbridge::converters::ConverterRunContext{
                    [](const halionbridge::converters::Diagnostic& diagnostic, void* userData)
                    {
                        auto* diagnostics = static_cast<std::vector<halionbridge::converters::Diagnostic>*>(userData);
                        diagnostics->push_back(diagnostic);
                    },
                    nullptr, &streamedDiagnostics};
                auto streamArgs = std::vector<std::string>{sourceDir.getFullPathName().toStdString(), "--overwrite"};
                result = converter->runWithContext(std::span<const std::string>{streamArgs.data(), streamArgs.size()}, context);
                expectEquals(result.exitCode, 0);
                expect(!streamedDiagnostics.empty());
                expect(containsDiagnosticCode(streamedDiagnostics, "scan-started"));
                expect(containsDiagnosticCode(streamedDiagnostics, "convert-started"));
                expect(containsDiagnosticCode(streamedDiagnostics, "generated"));
            }

            auto explicitSourceDir = cleanTempDirectory("halionbridge_sfz_cli_explicit_source");
            auto explicitOutputDir = cleanTempDirectory("halionbridge_sfz_cli_explicit_output");
            expect(explicitSourceDir.createDirectory());
            expect(explicitSourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(explicitSourceDir.getChildFile("top.sfz").replaceWithText(
                "<region> sample=sample.wav lokey=61 hikey=61 lovel=0 hivel=127 pitch_keycenter=61\n"));

            result =
                runSfzConverter({explicitSourceDir.getFullPathName().toStdString(), explicitOutputDir.getFullPathName().toStdString()});
            expectEquals(result.exitCode, 0);
            expect(!explicitSourceDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(explicitOutputDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(explicitOutputDir.getChildFile("000_top.lua").existsAsFile());

            auto fileSourceDir = cleanTempDirectory("halionbridge_sfz_cli_file_source");
            auto fileOutputDir = cleanTempDirectory("halionbridge_sfz_cli_file_output");
            expect(fileSourceDir.createDirectory());
            expect(fileSourceDir.getChildFile("sample.wav").replaceWithText(""));
            const auto sfzFile = fileSourceDir.getChildFile("single.sfz");
            expect(sfzFile.replaceWithText("<region> sample=sample.wav lokey=63 hikey=63 lovel=0 hivel=127 pitch_keycenter=63\n"));

            result = runSfzConverter({sfzFile.getFullPathName().toStdString(), fileOutputDir.getFullPathName().toStdString()});
            expectEquals(result.exitCode, 0);
            expect(fileOutputDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(fileOutputDir.getChildFile("000_single.lua").existsAsFile());

            result =
                runSfzConverter({sfzFile.getFullPathName().toStdString(), fileOutputDir.getFullPathName().toStdString(), "--recursive"});
            expect(result.exitCode != 0);
            expect(containsDiagnosticCode(result.diagnostics, "recursive-with-file"));

            auto recursiveDir = cleanTempDirectory("halionbridge_sfz_cli_recursive_flat");
            expect(recursiveDir.createDirectory());
            expect(recursiveDir.getChildFile("sample.wav").replaceWithText(""));
            expect(recursiveDir.getChildFile("nested").createDirectory());
            expect(recursiveDir.getChildFile("nested")
                       .getChildFile("nested.sfz")
                       .replaceWithText("<region> sample=../sample.wav lokey=62 hikey=62 lovel=0 hivel=127 pitch_keycenter=62\n"));

            result = runSfzConverter({recursiveDir.getFullPathName().toStdString()});
            expect(result.exitCode != 0);
            expect(!recursiveDir.getChildFile("halionbridge_build.lua").existsAsFile());

            result = runSfzConverter({recursiveDir.getFullPathName().toStdString(), "--recursive"});
            expectEquals(result.exitCode, 0);
            expect(recursiveDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(recursiveDir.getChildFile("000_nested.lua").existsAsFile());
            expect(!recursiveDir.getChildFile("nested").getChildFile("000_nested.lua").existsAsFile());

            sourceDir.deleteRecursively();
            explicitSourceDir.deleteRecursively();
            explicitOutputDir.deleteRecursively();
            fileSourceDir.deleteRecursively();
            fileOutputDir.deleteRecursively();
            recursiveDir.deleteRecursively();
        }

        beginTest("SFZ Converter - recursive discovery is explicit");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_recursive_source");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("nested").createDirectory());
            expect(sourceDir.getChildFile("nested").getChildFile("instrument.sfz").replaceWithText("not an sfz region\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(cleanTempDirectory("halionbridge_sfz_recursive_out"));
            auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(!result.succeeded);

            options.recursive = true;
            result = halionbridge::converters::sfz::convertDirectory(options);
            expect(!result.succeeded);
            expect(!result.diagnostics.empty());

            sourceDir.deleteRecursively();
        }

        beginTest("SFZ Converter - stop request aborts before writing build files");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_stopped_source");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("instrument.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 lovel=0 hivel=127 pitch_keycenter=60\n"));

            auto context = halionbridge::converters::ConverterRunContext{nullptr, [](void*) { return true; }, nullptr};
            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = options.sourceDirectory;
            options.context = &context;

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(!result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "stopped"));
            expect(!sourceDir.getChildFile("halionbridge_build.lua").existsAsFile());

            sourceDir.deleteRecursively();
        }

        beginTest("SFZ Converter - disambiguates safe preset output names");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_duplicate_presets");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_duplicate_presets_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("BOY_BC  Ahs _  a.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=58 hikey=58 lovel=0 hivel=127 pitch_keycenter=58\n"));
            expect(sourceDir.getChildFile("BOY_BC  Ahs _ ^a.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=59 hikey=59 lovel=0 hivel=127 pitch_keycenter=59\n"));
            expect(sourceDir.getChildFile("bass-one.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 lovel=0 hivel=127 pitch_keycenter=60\n"));
            expect(sourceDir.getChildFile("bass_one.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=61 hikey=61 lovel=0 hivel=127 pitch_keycenter=61\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "preset-name-disambiguated"));
            expect(outputDir.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(outputDir.getChildFile("000_boy_bc_ahs_a.lua")
                       .loadFileAsString()
                       .contains("local outputFile = \"boy_bc_ahs_a.vstpreset\""));
            expect(outputDir.getChildFile("001_boy_bc_ahs_sharp_a.lua")
                       .loadFileAsString()
                       .contains("local outputFile = \"boy_bc_ahs_sharp_a.vstpreset\""));
            expect(outputDir.getChildFile("002_bass_one.lua").loadFileAsString().contains("local outputFile = \"bass_one.vstpreset\""));
            expect(outputDir.getChildFile("003_bass_one.lua").loadFileAsString().contains("local outputFile = \"bass_one_002.vstpreset\""));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - translates musical preset name characters");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_musical_preset_names");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_musical_preset_names_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("plain.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 lovel=0 hivel=127 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);
            options.name = std::string("C# ") + "\xE2\x99\xAD" + " " + "\xE2\x99\xAE";

            auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(outputDir.getChildFile("000_plain.lua")
                       .loadFileAsString()
                       .contains("local outputFile = \"c_sharp_flat_natural.vstpreset\""));

            outputDir.deleteRecursively();
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);
            options.name = "CON";

            result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(outputDir.getChildFile("000_plain.lua").loadFileAsString().contains("local outputFile = \"sfz_con.vstpreset\""));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - preserves inclusive velocity boundaries");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_velocity_boundaries");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_velocity_boundaries_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("velocity.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 lovel=0 hivel=1 pitch_keycenter=60\n"
                                        "<region> sample=sample.wav lokey=61 hikey=61 lovel=63 hivel=64 pitch_keycenter=61\n"
                                        "<region> sample=sample.wav lokey=62 hikey=62 lovel=126 hivel=127 pitch_keycenter=62\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_velocity.lua").loadFileAsString();
            expect(lua.contains("velocity_low = 0"));
            expect(lua.contains("velocity_high = 1"));
            expect(lua.contains("velocity_low = 63"));
            expect(lua.contains("velocity_high = 64"));
            expect(lua.contains("velocity_low = 126"));
            expect(lua.contains("velocity_high = 127"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes verified key and velocity crossfades");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_crossfades");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_crossfades_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("crossfade.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=63 pitch_keycenter=57 "
                                        "xfin_lokey=57 xfin_hikey=63\n"
                                        "<region> sample=sample.wav lokey=57 hikey=63 pitch_keycenter=57 "
                                        "xfout_lokey=57 xfout_hikey=63\n"
                                        "<region> sample=sample.wav key=57 pitch_keycenter=57 lovel=1 hivel=127 "
                                        "xfin_lovel=1 xfin_hivel=127\n"
                                        "<region> sample=sample.wav key=57 pitch_keycenter=57 lovel=1 hivel=127 "
                                        "xfout_lovel=1 xfout_hivel=127\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_crossfade.lua").loadFileAsString();
            expect(lua.contains("crossfade = {"));
            expect(lua.contains("key_low_width = 7"));
            expect(lua.contains("key_high_width = 7"));
            expect(lua.contains("velocity_low_width = 126"));
            expect(lua.contains("velocity_high_width = 126"));
            expect(lua.contains("velocity_low = 1"));
            expect(lua.contains("velocity_high = 127"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("crossfade = true"));
            expect(helperLua.contains("function hb.apply_crossfade_required"));
            expect(helperLua.contains("\"Amp.CrossfadeKeyLo\", crossfade.key_low_width or 0"));
            expect(helperLua.contains("\"Amp.CrossfadeKeyHi\", crossfade.key_high_width or 0"));
            expect(helperLua.contains("\"Amp.CrossfadeVelLo\", crossfade.velocity_low_width or 0"));
            expect(helperLua.contains("\"Amp.CrossfadeVelHi\", crossfade.velocity_high_width or 0"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - reports unsupported crossfade variants");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_unsupported_crossfade");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_unsupported_crossfade_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("crossfade.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "xfin_locc1=0 xfin_hicc1=127 xf_velcurve=gain\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "unsupported-crossfade"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes static pitch tuning fields");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_static_pitch");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_static_pitch_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("pitch.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=81 pitch_keycenter=57 tune=100\n"
                                        "<region> sample=sample.wav lokey=57 hikey=81 pitch_keycenter=57 transpose=-12\n"
                                        "<region> sample=sample.wav lokey=57 hikey=81 pitch_keycenter=57 pitch_keytrack=50\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_pitch.lua").loadFileAsString();
            expect(lua.contains("pitch = {"));
            expect(lua.contains("tune_cents = 100"));
            expect(lua.contains("tune_cents = -1200"));
            expect(lua.contains("keytrack = 50"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("\"SampleOsc.Tune\", pitch.tune_cents"));
            expect(helperLua.contains("\"Pitch.CenterKey\", mapping.root_key"));
            expect(helperLua.contains("\"Pitch.KeyFollow\", pitch.keytrack"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes calibrated volume and velocity response fields");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_gain_response");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_gain_response_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("gain.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 volume=-6 amp_veltrack=100\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 volume=6 amp_veltrack=0\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_gain.lua").loadFileAsString();
            expect(lua.contains("sample_osc_level_db = 1.8"));
            expect(lua.contains("amp_velocity_to_level = 100"));
            expect(lua.contains("sample_osc_level_db = 13.8"));
            expect(lua.contains("amp_velocity_to_level = 0"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("\"InheritVelocitySettings\", false"));
            expect(helperLua.contains("\"VelocityToLevelCurve\", 1"));
            expect(helperLua.contains("\"SampleOsc.Level\", sample_osc_level_db"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - clamps amp_veltrack to SFZ range");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_amp_veltrack_clamped");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_amp_veltrack_clamped_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("velocity.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 amp_veltrack=200\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 amp_veltrack=-200\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "amp-veltrack-clamped"));

            const auto lua = outputDir.getChildFile("000_velocity.lua").loadFileAsString();
            expect(lua.contains("amp_velocity_to_level = 100"));
            expect(lua.contains("amp_velocity_to_level = -100"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes verified pan field");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_pan");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_pan_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("pan.sfz").replaceWithText(
                "<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 pan=-50\n"
                "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 pan=100\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_pan.lua").loadFileAsString();
            expect(lua.contains("amp_pan = -50"));
            expect(lua.contains("amp_pan = 100"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("pan = true"));
            expect(helperLua.contains("\"Amp.Pan\", amp_pan"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes approximate LPF2 filter mapping");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_lpf2_filter");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_lpf2_filter_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("filter.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "fil_type=lpf_2p cutoff=1000\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 "
                                        "fil_type=lpf_2p cutoff=2000 resonance=6\n"
                                        "<region> sample=sample.wav lokey=59 hikey=59 pitch_keycenter=59 "
                                        "fil_type=lpf_2p cutoff=3000 resonance=40\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_filter.lua").loadFileAsString();
            expect(lua.contains("filter = {"));
            expect(lua.contains("type = 1"));
            expect(lua.contains("mode = 0"));
            expect(lua.contains("shape_a = 2"));
            expect(lua.contains("cutoff = 1000"));
            expect(lua.contains("resonance = 32"));
            expect(lua.contains("cutoff = 2000"));
            expect(lua.contains("resonance = 48"));
            expect(lua.contains("cutoff = 3000"));
            expect(lua.contains("resonance = 86"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("filter_lpf2p = true"));
            expect(helperLua.contains("filter_resonance = true"));
            expect(helperLua.contains("\"Filter.Type\", filter_type"));
            expect(helperLua.contains("\"Filter.ShapeA\", filter_shape_a"));
            expect(helperLua.contains("\"Filter.ShapeB\", filter_shape_b"));
            expect(helperLua.contains("\"Filter.Resonance\", filter_resonance"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes rough filter family mappings");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_filter_family");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_filter_family_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("001_lpf1.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "fil_type=lpf_1p cutoff=1000 resonance=6\n"));
            expect(sourceDir.getChildFile("002_lpf6.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "fil_type=lpf_6p cutoff=1000 resonance=6\n"));
            expect(sourceDir.getChildFile("003_brf1.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "fil_type=brf_1p cutoff=1000 resonance=6\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lpf1 = outputDir.getChildFile("000_001_lpf1.lua").loadFileAsString();
            expect(lpf1.contains("shape_a = 3"));
            expect(lpf1.contains("cutoff = 700"));
            expect(lpf1.contains("resonance = 0"));

            const auto lpf6 = outputDir.getChildFile("001_002_lpf6.lua").loadFileAsString();
            expect(lpf6.contains("mode = 1"));
            expect(lpf6.contains("shape_a = 0"));
            expect(lpf6.contains("shape_b = 2"));
            expect(lpf6.contains("resonance = 59"));

            const auto brf1 = outputDir.getChildFile("002_003_brf1.lua").loadFileAsString();
            expect(brf1.contains("shape_a = 12"));
            expect(brf1.contains("resonance = 35"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - reports unsupported filter types");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_unsupported_filter");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_unsupported_filter_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("filter.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "fil_type=lpf_2p_sv cutoff=1000\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "unsupported-filter-type"));

            const auto lua = outputDir.getChildFile("000_filter.lua").loadFileAsString();
            expect(!lua.contains("filter = {"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes verified sample playback range fields");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_sample_range");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_sample_range_out");
            expect(sourceDir.createDirectory());
            expect(writeSilentPcm16MonoWav(sourceDir.getChildFile("sample.wav"), 50000));
            expect(sourceDir.getChildFile("range.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 offset=22050 end=44099\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 offset=44100\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_range.lua").loadFileAsString();
            expect(lua.contains("offset = 22050"));
            expect(lua.contains("finish = 44099"));
            expect(lua.contains("offset = 44100"));
            expect(lua.contains("natural_end = 49999"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("sample_offset = true"));
            expect(helperLua.contains("sample_end = true"));
            expect(helperLua.contains("\"SampleOsc.SampleEnd\", sfz_inclusive_end_to_halion_marker(sample_end)"));
            expect(helperLua.contains("sample_natural_end"));
            expect(helperLua.contains("elseif sample_natural_end then"));
            expect(helperLua.contains("\"SampleOsc.SampleStart\", sample_start"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - preserves verified loop mode semantics");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_loop_modes");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_loop_modes_out");
            expect(sourceDir.createDirectory());
            const auto fixtureSample = juce::File::getCurrentWorkingDirectory()
                                           .getChildFile("examples")
                                           .getChildFile("synth-single-cycle-sfz")
                                           .getChildFile("samples")
                                           .getChildFile("saw_A3_single_cycle.wav");
            expect(fixtureSample.copyFileTo(sourceDir.getChildFile("sample.wav")));
            expect(sourceDir.getChildFile("loops.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 loop_mode=loop_continuous "
                                        "loop_start=0 loop_end=199\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 loop_mode=loop_sustain "
                                        "loop_start=0 loop_end=199\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_loops.lua").loadFileAsString();
            expect(lua.contains("mode = \"continuous\""));
            expect(lua.contains("mode = \"sustain\""));
            expect(lua.contains("finish = 199"));
            expect(lua.contains("natural_end = 199"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("loop_mode == \"sustain\""));
            expect(helperLua.contains("return 4"));
            expect(!helperLua.contains("\"SampleOsc.SampleEnd\", halion_loop_end"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - clamps static pitch values to HALion ranges");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_static_pitch_clamped");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_static_pitch_clamped_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("pitch.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=81 pitch_keycenter=57 transpose=24 tune=100\n"
                                        "<region> sample=sample.wav lokey=57 hikey=81 pitch_keycenter=57 pitch_keytrack=300\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "pitch-tune-clamped"));
            expect(containsDiagnosticCode(result.diagnostics, "pitch-keytrack-clamped"));

            const auto lua = outputDir.getChildFile("000_pitch.lua").loadFileAsString();
            expect(lua.contains("tune_cents = 1200"));
            expect(lua.contains("keytrack = 200"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes static pitch envelopes");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_pitch_envelope");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_pitch_envelope_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("pitch_env.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "pitcheg_depth=1200 pitcheg_attack=1.0 pitcheg_sustain=100\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 "
                                        "pitcheg_depth=1200 pitcheg_attack=0 pitcheg_decay=1.0 pitcheg_sustain=0\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_pitch_env.lua").loadFileAsString();
            expect(lua.contains("pitch_envelope = {"));
            expect(lua.contains("amount = 12"));
            expect(lua.contains("{ level = 0, duration = 0, curve = 0 }"));
            expect(lua.contains("{ level = 1, duration = 1, curve = 0 }"));
            expect(lua.contains("sustain_index = 3"));
            expect(lua.contains("{ level = 1, duration = 0, curve = 0 }"));
            expect(lua.contains("{ level = 0, duration = 0.300000012, curve = -0.600000024 }"));
            expect(lua.contains("sustain_index = 2"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("pitch_envelope = true"));
            expect(helperLua.contains("\"Pitch.EnvAmount\""));
            expect(helperLua.contains("\"Pitch Env\""));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes static filter envelopes");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_filter_envelope");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_filter_envelope_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("filter_env.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "fil_type=lpf_2p cutoff=500 resonance=6 fileg_depth=1200 "
                                        "fileg_attack=1.0 fileg_sustain=100\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 "
                                        "fil_type=lpf_2p cutoff=500 resonance=6 fileg_depth=2400 "
                                        "fileg_attack=0 fileg_decay=1.0 fileg_sustain=0\n"
                                        "<region> sample=sample.wav lokey=59 hikey=59 pitch_keycenter=59 "
                                        "fil_type=lpf_2p cutoff=500 resonance=6 fileg_depth=4800 "
                                        "fileg_attack=0 fileg_decay=1.0 fileg_sustain=0\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_filter_env.lua").loadFileAsString();
            expect(lua.contains("filter_envelope = {"));
            expect(lua.contains("amount = 12.5"));
            expect(lua.contains("amount = 50"));
            expect(lua.contains("amount = 100"));
            expect(lua.contains("{ level = 0.720000029, duration = 1, curve = 0 }"));
            expect(lua.contains("{ level = 0.400000006, duration = 0, curve = 0 }"));
            expect(lua.contains("{ level = 0, duration = 0.300000012, curve = -0.400000006 }"));
            expect(lua.contains("{ level = 0, duration = 0.300000012, curve = -0.600000024 }"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("filter_envelope = true"));
            expect(helperLua.contains("Filter.EnvAmount"));
            expect(helperLua.contains("Filter Env"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes static pitch LFOs");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_pitch_lfo");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_pitch_lfo_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("pitch_lfo.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=57 hikey=57 pitch_keycenter=57 "
                                        "lfo01_pitch=120 lfo01_freq=2 lfo01_phase=0.25 lfo01_delay=1 lfo01_fade=1 lfo01_wave=0\n"
                                        "<region> sample=sample.wav lokey=58 hikey=58 pitch_keycenter=58 "
                                        "pitchlfo_depth=240 pitchlfo_freq=4 pitchlfo_delay=0.5 pitchlfo_fade=0.25\n"
                                        "<region> sample=sample.wav lokey=59 hikey=59 pitch_keycenter=59 "
                                        "lfo01_pitch=120 lfo01_freq=2 lfo01_wave=3\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_pitch_lfo.lua").loadFileAsString();
            expect(lua.contains("pitch_lfo = {"));
            expect(lua.contains("depth = 6"));
            expect(lua.contains("rate_hz = 2"));
            expect(lua.contains("phase_degrees = 90"));
            expect(lua.contains("delay_ms = 1000"));
            expect(lua.contains("fade_ms = 1000"));
            expect(lua.contains("waveform = 1"));
            expect(lua.contains("shape = 25"));
            expect(lua.contains("depth = 12"));
            expect(lua.contains("rate_hz = 4"));
            expect(lua.contains("delay_ms = 500"));
            expect(lua.contains("fade_ms = 250"));
            expect(lua.contains("waveform = 0"));
            expect(lua.contains("depth = 3.599"));
            expect(lua.contains("waveform = 3"));
            expect(lua.contains("shape = 50"));
            expect(lua.contains("pitch_offset_cents = 60"));

            const auto helperLua = outputDir.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("pitch_lfo = true"));
            expect(helperLua.contains("\"LFO 1.WaveForm\", lfo.waveform or 0"));
            expect(helperLua.contains("\"LFO 1.Shape\", lfo.shape or 0"));
            expect(helperLua.contains("\"Pitch.Coarse\", coarse"));
            expect(helperLua.contains("\"Pitch.Fine\", fine"));
            expect(helperLua.contains("\"LFO 1.Trigger\", 1"));
            expect(helperLua.contains("row:setSource1(ModulationSource.lfo1)"));
            expect(helperLua.contains("\"Destination.Destination\", ModulationDestination.pitch"));
            expect(helperLua.contains("\"Destination.Depth\", lfo.depth or 0"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - preserves strict decimal pitch LFO parsing");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_lfo_numbers");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_lfo_numbers_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);
            options.overwrite = true;

            const auto cases = std::vector<std::pair<juce::String, juce::String>>{
                {"2.5", "2.5"},  {"2.5e0", "2.5"}, {"25E-1", "2.5"}, {".5", "0.5"}, {"2.", "2"},  {"0", "0"},     {"-2", "0"},
                {"99", "20"},    {"+2.5", "0"},    {"2.5junk", "0"}, {"2.5e", "0"}, {"2,5", "0"}, {"0x1p1", "0"}, {"0X1p1", "0"},
                {"-0x1p1", "0"}, {"1e999", "0"},   {"1e-999", "0"},  {"nan", "0"},  {"inf", "0"}, {"-inf", "0"}};
            for (const auto& [input, expected] : cases)
            {
                expect(sourceDir.getChildFile("numbers.sfz")
                           .replaceWithText("<region> sample=sample.wav lfo01_pitch=-2.4e2 lfo01_freq=" + input + "\n"));
                const auto result = halionbridge::converters::sfz::convertDirectory(options);
                expect(result.succeeded, input);
                const auto lua = outputDir.getChildFile("000_numbers.lua").loadFileAsString();
                expect(lua.contains("pitch_lfo = {"), input);
                expect(lua.contains("depth = -12,"), input);
                expect(lua.contains("rate_hz = " + expected + ","), input);
                if (input.containsIgnoreCase("0x"))
                    expect(!containsDiagnosticCode(result.diagnostics, "pitch-lfo-frequency-clamped"), input);
            }

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes explicit static amp envelopes");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_amp_envelope");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_amp_envelope_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("envelope.sfz")
                       .replaceWithText("<global> ampeg_start=10 ampeg_delay=0.02 ampeg_attack=0.25 ampeg_hold=0.1 "
                                        "ampeg_decay=0.5 ampeg_sustain=40 ampeg_release=0\n"
                                        "<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_envelope.lua").loadFileAsString();
            expect(lua.contains("amp_envelope = {"));
            expect(lua.contains("{ level = 0, duration = 0, curve = 0 }"));
            expect(lua.contains("{ level = 0, duration = 0.0199999996, curve = 0 }"));
            expect(lua.contains("{ level = 1, duration = 0.25, curve = 0 }"));
            expect(lua.contains("{ level = 1, duration = 0.100000001, curve = 0 }"));
            expect(lua.contains("{ level = 0.400000006, duration = 0.150000006, curve = -1 }"));
            expect(lua.contains("{ level = 0, duration = 0, curve = 0 }"));
            expect(lua.contains("sustain_index = 5"));
            expect(lua.contains("hb.append_sample_zone(ctx, layer, region)"));
            expect(!lua.contains("setAmpEnvelopeRequired"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes calibrated amp decay shapes");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_decay_shapes");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_decay_shapes_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("decay.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60 "
                                        "ampeg_attack=0.01 ampeg_decay=1.0 ampeg_sustain=40 ampeg_release=0\n"
                                        "<region> sample=sample.wav lokey=61 hikey=61 pitch_keycenter=61 "
                                        "ampeg_attack=0.01 ampeg_decay=1.0 ampeg_decay_zero=0 ampeg_sustain=40 ampeg_release=0\n"
                                        "<region> sample=sample.wav lokey=62 hikey=62 pitch_keycenter=62 "
                                        "ampeg_attack=0.01 ampeg_decay=1.0 ampeg_sustain=0 ampeg_release=0.7\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_decay.lua").loadFileAsString();
            expect(lua.contains("{ level = 0.400000006, duration = 0.300000012, curve = -1 }"));
            expect(lua.contains("{ level = 0.400000006, duration = 0.603999"));
            expect(lua.contains("{ level = 0.349999994, duration = 0.0970000029, curve = -0.239999995 }"));
            expect(lua.contains("{ level = 0, duration = 0.506999969, curve = -1 }"));
            expect(!lua.contains("{ level = 0.349999994, duration = 0.067900002"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes SFZv2 default release when release is omitted");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_default_release");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_default_release_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("default_release.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_default_release.lua").loadFileAsString();
            expect(lua.contains("{ level = 0.349"));
            expect(lua.contains("curve = -0.239"));
            expect(lua.contains("{ level = 0, duration = "));
            expect(lua.contains("curve = -1"));
            expect(lua.contains("sustain_index = 3"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - writes calibrated two-segment amp release");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_two_segment_release");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_two_segment_release_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("release.sfz")
                       .replaceWithText("<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60 ampeg_release=1.0\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);

            const auto lua = outputDir.getChildFile("000_release.lua").loadFileAsString();
            expect(lua.contains("{ level = 0.349"));
            expect(lua.contains("duration = 0.097"));
            expect(lua.contains("curve = -0.239"));
            expect(lua.contains("{ level = 0, duration = 0.506"));
            expect(lua.contains("curve = -1"));
            expect(lua.contains("sustain_index = 3"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - reports unsupported advanced amp envelope features");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_unsupported_amp_envelope");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_unsupported_amp_envelope_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("unsupported.sfz")
                       .replaceWithText("<group> ampeg_release_shape=2.1 ampeg_release_oncc1=1 eg01_ampeg=100\n"
                                        "<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "unsupported-amp-envelope"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - reports unsupported advanced pitch envelope features");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_unsupported_pitch_envelope");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_unsupported_pitch_envelope_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("unsupported.sfz")
                       .replaceWithText("<group> pitcheg_depth=1200 pitcheg_decay_shape=-3.8 pitcheg_depth_oncc1=50 eg01_pitch=100\n"
                                        "<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "unsupported-pitch-envelope"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - reports unsupported advanced pitch LFO features");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_unsupported_pitch_lfo");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_unsupported_pitch_lfo_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("unsupported.sfz")
                       .replaceWithText("<group> lfo01_pitch=120 lfo01_freq=2 lfo01_pitch_oncc1=50 lfo01_wave=5 "
                                        "lfo02_pitch=240 lfo02_freq=4 pitchlfo_depth_oncc1=60\n"
                                        "<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "unsupported-pitch-lfo"));

            const auto lua = outputDir.getChildFile("000_unsupported.lua").loadFileAsString();
            expect(!lua.contains("pitch_lfo = {"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - reports unsupported advanced filter envelope features");
        {
            auto sourceDir = cleanTempDirectory("halionbridge_sfz_unsupported_filter_envelope");
            auto outputDir = cleanTempDirectory("halionbridge_sfz_unsupported_filter_envelope_out");
            expect(sourceDir.createDirectory());
            expect(sourceDir.getChildFile("sample.wav").replaceWithText(""));
            expect(sourceDir.getChildFile("unsupported.sfz")
                       .replaceWithText("<group> fil_type=lpf_2p cutoff=500 resonance=6 fileg_depth=1200 "
                                        "fileg_decay_shape=-4 fileg_depth_oncc1=50 eg01_filter=100\n"
                                        "<region> sample=sample.wav lokey=60 hikey=60 pitch_keycenter=60\n"));

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(sourceDir);
            options.outputDirectory = halionbridge::detail::toStdPath(outputDir);

            const auto result = halionbridge::converters::sfz::convertDirectory(options);
            expect(result.succeeded);
            expect(containsDiagnosticCode(result.diagnostics, "unsupported-filter-envelope"));

            sourceDir.deleteRecursively();
            outputDir.deleteRecursively();
        }

        beginTest("SFZ Converter - converts synth single cycle fixture deterministically");
        {
            const auto fixtureDirectory =
                juce::File::getCurrentWorkingDirectory().getChildFile("examples").getChildFile("synth-single-cycle-sfz");
            expect(fixtureDirectory.isDirectory());

            auto firstOutput = cleanTempDirectory("halionbridge_sfz_fixture_one");
            auto secondOutput = cleanTempDirectory("halionbridge_sfz_fixture_two");
            auto layerOutput = cleanTempDirectory("halionbridge_sfz_fixture_layer");
            auto sonicOutput = cleanTempDirectory("halionbridge_sfz_fixture_sonic");
            auto invalidSonicLayerOutput = cleanTempDirectory("halionbridge_sfz_fixture_invalid_sonic_layer");

            auto options = halionbridge::converters::sfz::ConversionOptions{};
            options.sourceDirectory = halionbridge::detail::toStdPath(fixtureDirectory);
            options.outputDirectory = halionbridge::detail::toStdPath(firstOutput);
            auto firstResult = halionbridge::converters::sfz::convertDirectory(options);

            options.outputDirectory = halionbridge::detail::toStdPath(secondOutput);
            auto secondResult = halionbridge::converters::sfz::convertDirectory(options);

            expect(firstResult.succeeded);
            expect(secondResult.succeeded);
            expectEquals(firstResult.sfzFilesConverted, 2);
            expectEquals(firstResult.regionsConverted, 12);
            expectEquals(static_cast<int>(firstResult.generatedLuaFiles.size()), 3);

            const auto firstBuildText = firstOutput.getChildFile("halionbridge_build.lua").loadFileAsString();
            const auto secondBuildText = secondOutput.getChildFile("halionbridge_build.lua").loadFileAsString();
            expectEquals(firstBuildText, secondBuildText);
            expect(!firstBuildText.contains("halionbridge-sfz.lua"));
            expect(firstOutput.getChildFile("halionbridge-sfz.lua").existsAsFile());

            const auto helperLua = firstOutput.getChildFile("halionbridge-sfz.lua").loadFileAsString();
            expect(helperLua.contains("hb.version = 1"));
            expect(helperLua.contains("function hb.append_sample_zone"));

            const auto firstLua = firstOutput.getChildFile("000_000_synth_single_cycle_six_regions.lua").loadFileAsString();
            const auto secondLua = secondOutput.getChildFile("000_000_synth_single_cycle_six_regions.lua").loadFileAsString();
            expectEquals(firstLua, secondLua);
            expect(firstLua.contains("local hb = require(\"halionbridge-sfz\")"));
            expect(firstLua.contains("sample_playback = {"));
            expect(firstLua.contains("mapping = {"));
            expect(firstLua.contains("saw_A3_single_cycle.wav"));
            expect(firstLua.contains("name = \"additive_organ_A3_si\""));
            expect(!firstLua.contains("Region 2"));
            expect(firstLua.contains("key_low = 36"));
            expect(firstLua.contains("key_high = 43"));
            expect(firstLua.contains("key_low = 44"));
            expect(firstLua.contains("key_high = 51"));
            expect(firstLua.contains("velocity_high = 127"));
            expect(firstLua.contains("root_key = 57"));
            expect(firstLua.contains("loop = {"));
            expect(firstLua.contains("mode = \"continuous\""));
            expect(firstLua.contains("start = 0"));
            expect(firstLua.contains("finish = 199"));
            expect(!helperLua.contains("\"SampleOsc.SampleEnd\", halion_loop_end"));
            expect(helperLua.contains("\"SampleOsc.PlaybackMode\", 0"));
            expect(helperLua.contains("\"SampleOsc.LoopSelect\", 0"));
            expect(helperLua.contains("\"SampleOsc.SustainLoopModeA\", halion_sustain_loop_mode(loop_mode)"));
            expect(helperLua.contains("\"SampleOsc.SustainLoopEndA\", halion_loop_end"));
            expect(!firstLua.contains("start = 14"));
            expect(!firstLua.contains("start = 86"));
            expect(firstLua.contains("sample_osc_level_db = 7.8"));
            expect(firstLua.contains("amp_velocity_to_level = 100"));
            expect(firstLua.contains("filter = {"));
            expect(firstLua.contains("cutoff = 4978"));
            expect(firstLua.contains("hb.create_layer(ctx, layerName)"));
            expect(firstLua.contains("hb.append_sample_zone(ctx, layer, region)"));
            expect(firstLua.contains("local presetType = \"program\""));
            expect(firstLua.contains("local presetTarget = \"halion\""));
            expect(firstLua.contains("hb.save_preset(ctx, layer, outputFile, presetType, presetTarget)"));
            expect(firstLua.contains("local progressInterval = 5"));
            expect(firstLua.contains("if i == 1 then"));
            expect(!firstLua.contains("((i - 1) % progressInterval)"));
            expect(!firstLua.contains("ctx.yield"));
            expect(!firstLua.contains("wait("));
            expect(!firstLua.contains("local function setNameIfAvailable"));
            expect(!firstLua.contains("local function setParameterRequired"));
            expect(!firstLua.contains("local function setParameterIfAvailable"));
            expect(!firstLua.contains("local function assignFieldRequired"));
            expect(!firstLua.contains("local function appendSampleZone"));
            expect(!firstLua.contains("SampleOsc.Filename"));
            expect(!firstLua.contains("SampleOsc.Rootkey"));

            const auto velocityLua =
                firstOutput.getChildFile("001_001_synth_single_cycle_three_regions_three_velocity_layers.lua").loadFileAsString();
            expect(velocityLua.contains("velocity_low = 64"));
            expect(velocityLua.contains("velocity_high = 63"));
            expect(velocityLua.contains("velocity_high = 127"));

            options.outputDirectory = halionbridge::detail::toStdPath(layerOutput);
            options.presetOutputType = halionbridge::converters::PresetOutputType::layer;
            const auto layerResult = halionbridge::converters::sfz::convertDirectory(options);
            expect(layerResult.succeeded);
            const auto layerLua = layerOutput.getChildFile("000_000_synth_single_cycle_six_regions.lua").loadFileAsString();
            expect(layerLua.contains("local presetType = \"layer\""));
            expect(layerLua.contains("local presetTarget = \"halion\""));
            expect(layerLua.contains("hb.save_preset(ctx, layer, outputFile, presetType, presetTarget)"));

            options.outputDirectory = halionbridge::detail::toStdPath(sonicOutput);
            options.presetOutputType = halionbridge::converters::PresetOutputType::program;
            options.presetTarget = halionbridge::converters::PresetTarget::halionSonic;
            const auto sonicResult = halionbridge::converters::sfz::convertDirectory(options);
            expect(sonicResult.succeeded);
            const auto sonicLua = sonicOutput.getChildFile("000_000_synth_single_cycle_six_regions.lua").loadFileAsString();
            expect(sonicLua.contains("local presetType = \"program\""));
            expect(sonicLua.contains("local presetTarget = \"halion-sonic\""));
            expect(sonicLua.contains("hb.save_preset(ctx, layer, outputFile, presetType, presetTarget)"));

            options.outputDirectory = halionbridge::detail::toStdPath(invalidSonicLayerOutput);
            options.presetOutputType = halionbridge::converters::PresetOutputType::layer;
            const auto invalidSonicLayerResult = halionbridge::converters::sfz::convertDirectory(options);
            expect(!invalidSonicLayerResult.succeeded);
            expect(!invalidSonicLayerOutput.getChildFile("halionbridge_build.lua").existsAsFile());
            expect(std::ranges::any_of(invalidSonicLayerResult.diagnostics,
                                       [](const auto& diagnostic) { return diagnostic.code == "preset-target-type"; }));

            firstOutput.deleteRecursively();
            secondOutput.deleteRecursively();
            layerOutput.deleteRecursively();
            sonicOutput.deleteRecursively();
            invalidSonicLayerOutput.deleteRecursively();
        }
#endif

        beginTest("Progress Marker Text Decoding");
        {
            expectEquals(juce::String(halionbridge::detail::decodeProgressMarkerText("50726f677265737320312f32202835302529")),
                         juce::String("Progress 1/2 (50%)"));
            expectEquals(juce::String(halionbridge::detail::decodeProgressMarkerText("")), juce::String("HALion Lua progress"));
            expectEquals(juce::String(halionbridge::detail::decodeProgressMarkerText("abc")), juce::String("abc"));
            expectEquals(juce::String(halionbridge::detail::decodeProgressMarkerText("zz")), juce::String("zz"));
            expectEquals(juce::String(halionbridge::detail::decodeProgressMarkerText("old_style-message")),
                         juce::String("old style message"));
            expectEquals(juce::String(halionbridge::detail::decodeProgressMarkerText("deadbeef")), juce::String("deadbeef"));
        }

        beginTest("Progress Marker Cleanup - deletes compact and legacy stale markers");
        {
            auto tempDir = cleanTempDirectory("halionbridge_progress_cleanup");
            expect(tempDir.createDirectory());

            auto compactMarker = tempDir.getChildFile("hbp_000001_i_50726F6772657373.vstpreset");
            auto legacyMarker = tempDir.getChildFile("halionbridge_progress_000001_info_50726F6772657373.vstpreset");
            auto failedStatusMarker = tempDir.getChildFile("halionbridge_status_failed.vstpreset");
            expect(compactMarker.replaceWithText("marker"));
            expect(legacyMarker.replaceWithText("marker"));
            expect(failedStatusMarker.replaceWithText("marker"));

            auto result = halionbridge::detail::deleteProgressMarkers(tempDir, "test progress marker");
            expectEquals(result.found, 2);
            expectEquals(result.failed, 0);
            expect(result.remainingNames.empty());
            expect(!compactMarker.existsAsFile());
            expect(!legacyMarker.existsAsFile());
            expect(failedStatusMarker.existsAsFile());

            tempDir.deleteRecursively();
        }

        beginTest("Progress Marker Cleanup - deletes malformed compact markers after polling");
        {
            auto tempDir = cleanTempDirectory("halionbridge_progress_malformed");
            expect(tempDir.createDirectory());

            auto marker = tempDir.getChildFile("hbp_malformed.vstpreset");
            expect(marker.replaceWithText("marker"));

            auto seenMarkers = std::set<std::string>();
            halionbridge::detail::logNewProgressMarkers(tempDir, seenMarkers);

            expect(!marker.existsAsFile());
            expect(contains(std::vector<std::string>(seenMarkers.begin(), seenMarkers.end()), marker.getFileName().toStdString()));

            tempDir.deleteRecursively();
        }

        beginTest("Progress Marker Cleanup - pre-seen stale markers are suppressed");
        {
            auto tempDir = cleanTempDirectory("halionbridge_progress_seen");
            expect(tempDir.createDirectory());

            auto marker = tempDir.getChildFile("hbp_000002_i_50726F6772657373.vstpreset");
            expect(marker.replaceWithText("marker"));

            auto seenMarkers = std::set<std::string>{marker.getFileName().toStdString()};
            halionbridge::detail::logNewProgressMarkers(tempDir, seenMarkers);
            expect(marker.existsAsFile());

            auto result = halionbridge::detail::deleteProgressMarkers(tempDir, "test progress marker");
            expectEquals(result.found, 1);
            expectEquals(result.failed, 0);
            expect(result.remainingNames.empty());
            expect(!marker.existsAsFile());

            tempDir.deleteRecursively();
        }

        beginTest("Progress Marker Cleanup - drain deletes late progress markers");
        {
            auto tempDir = cleanTempDirectory("halionbridge_progress_drain");
            expect(tempDir.createDirectory());

            auto lateMarker = tempDir.getChildFile("hbp_000003_i_4C617465.vstpreset");
            auto writer = std::thread(
                [lateMarker]()
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    lateMarker.replaceWithText("marker");
                });

            auto seenMarkers = std::set<std::string>();
            auto result = halionbridge::detail::drainProgressMarkers(tempDir, seenMarkers, 500, 100);

            writer.join();
            expect(result.found >= 1);
            expectEquals(result.failed, 0);
            expect(!lateMarker.existsAsFile());

            tempDir.deleteRecursively();
        }

        beginTest("Progress Log - UTF-8 escaping, long messages, levels, and malformed fallback");
        {
            const std::string longPath(260, 'a');
            const std::string utf8Message = "Validating macro page 760/1000: Aminet/Collection/\xC3\x9C"
                                            "ber/\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E/" +
                                            longPath + "\\patch.vstpreset\nsecond\tline\rwith\\slash";
            const auto escaped = halionbridge::detail::escapeProgressLogMessage(utf8Message);
            expect(escaped.find('\n') == std::string::npos);
            expect(escaped.find('\r') == std::string::npos);
            expect(escaped.find('\t') == std::string::npos);
            expectEquals(halionbridge::detail::unescapeProgressLogMessage(escaped), utf8Message);

            const auto parsedInfo = halionbridge::detail::parseProgressLogLine("42\ti\t" + escaped + "\r");
            expect(parsedInfo.has_value());
            if (parsedInfo)
            {
                expectEquals(static_cast<int>(parsedInfo->sequence), 42);
                expect(parsedInfo->level == halionbridge::log::Level::info);
                expectEquals(parsedInfo->message, utf8Message);
            }

            const auto parsedWarn = halionbridge::detail::parseProgressLogLine("43\tw\tHeads up");
            expect(parsedWarn.has_value());
            if (parsedWarn)
                expect(parsedWarn->level == halionbridge::log::Level::warn);

            const auto parsedError = halionbridge::detail::parseProgressLogLine("44\te\tLine 1\\nLine 2");
            expect(parsedError.has_value());
            if (parsedError)
            {
                expect(parsedError->level == halionbridge::log::Level::error);
                expectEquals(parsedError->message, std::string("Line 1\nLine 2"));
            }

            const auto parsedMalformed = halionbridge::detail::parseProgressLogLine("unstructured fallback line");
            expect(parsedMalformed.has_value());
            if (parsedMalformed)
            {
                expectEquals(static_cast<int>(parsedMalformed->sequence), 0);
                expect(parsedMalformed->level == halionbridge::log::Level::info);
                expectEquals(parsedMalformed->message, std::string("unstructured fallback line"));
            }

            expect(!halionbridge::detail::parseProgressLogLine("").has_value());
        }

        beginTest("Progress Log - incremental tailing while writer holds open file handle");
        {
            auto tempDir = cleanTempDirectory("halionbridge_progress_log_reader");
            expect(tempDir.createDirectory());

            const auto logFile = tempDir.getChildFile("halionbridge_progress_live.log");
            halionbridge::detail::ProgressLogReader reader(logFile);

            expect(reader.pollRecords(false).empty());

            {
                std::ofstream writer(halionbridge::detail::toStdPath(logFile), std::ios::binary | std::ios::app);
                expect(writer.is_open());

                // Write first complete line and a partial split UTF-8 line without closing writer.
                writer << "1\ti\tFirst message with 100% intact path\n";
                writer << "2\tw\tSplit UTF-8: ";
                writer.put(static_cast<char>(0xC3));
                writer.flush();

                const auto firstBatch = reader.pollRecords(false);
                expectEquals(static_cast<int>(firstBatch.size()), 1);
                if (!firstBatch.empty())
                {
                    expectEquals(static_cast<int>(firstBatch[0].sequence), 1);
                    expect(firstBatch[0].level == halionbridge::log::Level::info);
                    expectEquals(firstBatch[0].message, std::string("First message with 100% intact path"));
                }

                // Finish the split UTF-8 sequence, duplicate seq 1, and leave a trailing unterminated line.
                writer.put(static_cast<char>(0xB6));
                writer << " done\n";
                writer << "1\ti\tDuplicate sequence should be skipped\n";
                writer << "3\te\tTrailing line without newline";
                writer.flush();

                const auto secondBatch = reader.pollRecords(false);
                expectEquals(static_cast<int>(secondBatch.size()), 1);
                if (!secondBatch.empty())
                {
                    expectEquals(static_cast<int>(secondBatch[0].sequence), 2);
                    expect(secondBatch[0].level == halionbridge::log::Level::warn);
                    expectEquals(secondBatch[0].message, std::string("Split UTF-8: \xC3\xB6 done"));
                }

                const auto finalBatch = reader.pollRecords(true);
                expectEquals(static_cast<int>(finalBatch.size()), 1);
                if (!finalBatch.empty())
                {
                    expectEquals(static_cast<int>(finalBatch[0].sequence), 3);
                    expect(finalBatch[0].level == halionbridge::log::Level::error);
                    expectEquals(finalBatch[0].message, std::string("Trailing line without newline"));
                }

                expect(reader.pollRecords(true).empty());
            }

            expect(halionbridge::detail::deleteProgressLogFile(logFile));
            expect(!logFile.existsAsFile());
            tempDir.deleteRecursively();
        }

        beginTest("Progress Log - ScopedProgressLogTailer live streaming and stale cleanup");
        {
            auto tempDir = cleanTempDirectory("halionbridge_progress_log_tailer");
            expect(tempDir.createDirectory());

            const auto staleOne = tempDir.getChildFile("halionbridge_progress_stale_1.log");
            const auto staleTwo = tempDir.getChildFile("halionbridge_progress_stale_2.log");
            const auto keepLua = tempDir.getChildFile("halionbridge_builder.lua");
            expect(staleOne.replaceWithText("1\ti\told\n"));
            expect(staleTwo.replaceWithText("2\ti\told\n"));
            expect(keepLua.replaceWithText("return {}"));

            const auto cleanup = halionbridge::detail::deleteStaleProgressLogs(tempDir);
            expectEquals(cleanup.found, 2);
            expectEquals(cleanup.deleted, 2);
            expectEquals(cleanup.failed, 0);
            expect(!staleOne.existsAsFile());
            expect(!staleTwo.existsAsFile());
            expect(keepLua.existsAsFile());

            const auto liveFile = tempDir.getChildFile("halionbridge_progress_active.log");
            {
                halionbridge::detail::ScopedProgressLogTailer tailer(liveFile, 15);
                std::ofstream writer(halionbridge::detail::toStdPath(liveFile), std::ios::binary | std::ios::app);
                expect(writer.is_open());
                writer << "1\ti\tLive progress line one\n";
                writer.flush();
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                writer << "2\te\tLive error line one\\nLive error line two\n";
                writer.flush();
                tailer.flushNow();
                tailer.stopAndDrain();
            }

            expect(halionbridge::detail::deleteProgressLogFile(liveFile));
            expect(!liveFile.existsAsFile());
            tempDir.deleteRecursively();
        }

        beginTest("Path Normalization");
        {
            auto quoted = halionbridge::detail::normalizeCliPath("\"relative-folder///\"");
            expect(quoted.getFullPathName().endsWith("relative-folder"));

            auto rootDirectory = juce::File::getCurrentWorkingDirectory();
            while (!rootDirectory.isRoot())
                rootDirectory = rootDirectory.getParentDirectory();

            auto root = halionbridge::detail::normalizeCliPath(rootDirectory.getFullPathName());
            expect(root.isRoot());
        }

        beginTest("Build Status Marker Paths - Build Directory");
        {
            auto buildDirectory = cleanTempDirectory("halionbridge_marker_test");

            auto markerFiles = halionbridge::Bridge::getBuildStatusMarkerFilesForDirectory(halionbridge::detail::toStdPath(buildDirectory));
            expect(markerFiles.okFile.filename() == "halionbridge_status_ok.vstpreset");
            expect(markerFiles.failedFile.filename() == "halionbridge_status_failed.vstpreset");
            expect(markerFiles.okFile.parent_path() == halionbridge::detail::toStdPath(buildDirectory));
            expect(markerFiles.failedFile.parent_path() == halionbridge::detail::toStdPath(buildDirectory));
        }

        beginTest("Child Process Output - split UTF-8 and final partial line");
        {
            halionbridge::detail::ChildProcessOutputBuffer output;

            auto firstChunk = std::string("first ");
            firstChunk.push_back(static_cast<char>(0xC3));

            auto lines = output.append(firstChunk);
            expect(lines.empty());

            auto secondChunk = std::string();
            secondChunk.push_back(static_cast<char>(0xB6));
            secondChunk += "\r\nsecond";

            lines = output.append(secondChunk);
            expectEquals(static_cast<int>(lines.size()), 1);

            auto expectedFirstLine = std::string("first ");
            expectedFirstLine.push_back(static_cast<char>(0xC3));
            expectedFirstLine.push_back(static_cast<char>(0xB6));

            if (!lines.empty())
                expectEquals(juce::String(lines[0]),
                             juce::String::fromUTF8(expectedFirstLine.data(), static_cast<int>(expectedFirstLine.size())));

            auto finalLine = output.flush();
            expect(finalLine.has_value());
            if (finalLine)
                expectEquals(juce::String(*finalLine), juce::String("second"));

            expect(!output.flush().has_value());
        }

        beginTest("Runtime Module Text");
        {
            auto buildDirectory = std::filesystem::path("C:\\test\\halion build");
            auto text = halionbridge::Bridge::createRuntimeModuleText(buildDirectory);
            expect(text.find("HALIONBRIDGE_RUNTIME_ROOT") != std::string::npos);
            expect(text.find("C:/test/halion build") != std::string::npos);
            expect(text.find("halionbridge_builder") != std::string::npos);
            expect(text.find("runtimePathPrefix") != std::string::npos);
            expect(text.find("HALIONBRIDGE_OUTPUT_ROOT") != std::string::npos);
            expect(text.find("HALIONBRIDGE_PROGRESS_LOG = nil") != std::string::npos);
            expect(text.find("HALIONBRIDGE_BUILD_SLICE_START = nil") != std::string::npos);

            auto outputText = halionbridge::Bridge::createRuntimeModuleText(buildDirectory, std::filesystem::path("D:\\halion output"));
            expect(outputText.find("D:/halion output") != std::string::npos);
            expect(outputText.find("HALIONBRIDGE_OUTPUT_ROOT") != std::string::npos);

            auto slicedText = halionbridge::Bridge::createRuntimeModuleText(buildDirectory, 16, 15, 42);
            expect(slicedText.find("HALIONBRIDGE_BUILD_SLICE_START = 16") != std::string::npos);
            expect(slicedText.find("HALIONBRIDGE_BUILD_SLICE_COUNT = 15") != std::string::npos);
            expect(slicedText.find("HALIONBRIDGE_BUILD_TOTAL = 42") != std::string::npos);

            const auto builderLua =
                juce::File::getCurrentWorkingDirectory().getChildFile("halion-lua").getChildFile("builder.lua").loadFileAsString();
            expect(builderLua.contains("BUILD_SCRIPT_TIMEOUT_MS = 600000"));
            expect(builderLua.contains("ctx.output_dir"));
            expect(builderLua.contains("HALIONBRIDGE_OUTPUT_ROOT"));
            expect(builderLua.contains("HALIONBRIDGE_PROGRESS_LOG"));
            expect(builderLua.contains("writeProgressLogLine"));
            expect(builderLua.contains("closeProgressLog"));
            expect(builderLua.contains("outputPresetPath(path)"));
            expect(builderLua.contains("function context.save_preset(path, object, plugin, attributes)"));
            expect(builderLua.contains("savePreset(outputPresetPath(path), object, plugin or \"H7\", attributes)"));
            expect(builderLua.contains("setScriptExecTimeOut"));
            expect(builderLua.contains("Completed %d/%d files"));
            expect(builderLua.contains("Processing %d/%d: %s"));
            expect(builderLua.contains("emit(\"info\", tostring(message))"));
            expect(builderLua.contains("emit(\"info\", \"Progress marker\")"));
            expect(!builderLua.contains("emit(\"info\", line)"));
            expect(!builderLua.contains("function context.yield"));

            const auto remapLua =
                juce::File::getCurrentWorkingDirectory().getChildFile("halion-lua").getChildFile("preset_remap.lua").loadFileAsString();
            expect(remapLua.contains("HALIONBRIDGE_PROGRESS_LOG"));
            expect(remapLua.contains("writeProgressLogLine"));
            expect(remapLua.contains("closeProgressLog"));

            const auto inspectLua =
                juce::File::getCurrentWorkingDirectory().getChildFile("halion-lua").getChildFile("preset_inspect.lua").loadFileAsString();
            expect(inspectLua.contains("HALIONBRIDGE_PROGRESS_LOG"));
            expect(inspectLua.contains("writeProgressLogLine"));
            expect(inspectLua.contains("closeProgressLog"));
        }

        beginTest("Plugin Location - platform default path");
        {
            const auto defaultPath = halionbridge::Bridge::getDefaultHalionPluginPath();
#if JUCE_WINDOWS
            expect(defaultPath == std::filesystem::path(R"(C:\Program Files\Common Files\VST3\Steinberg\HALion 7.vst3)"));
#elif JUCE_MAC
            expect(defaultPath == std::filesystem::path("/Library/Audio/Plug-Ins/VST3/Steinberg/HALion 7.vst3"));
#else
            expect(defaultPath.empty());
#endif
        }

        beginTest("VST3 Preset Inspection - embedded HALion bootstrap preset source");
        {
            auto presetFile =
                juce::File::getCurrentWorkingDirectory().getChildFile("halion-lua").getChildFile("builder_bootstrap.vstpreset");

            expect(presetFile.existsAsFile());

            juce::MemoryBlock presetData;
            expect(presetFile.loadFileAsData(presetData));

            auto info = halionbridge::Bridge::inspectVstPresetContainer(asBytes(presetData));
            expect(info.has_value());

            if (info)
            {
                expectEquals(juce::String(info->classId), juce::String("3B63D74130B34AE397AF92A9659137D5"));
                expect(!info->hasComponentState);
                expect(!info->hasControllerState);
                expect(info->hasProgramData);
                expect(info->programOrUnitId.has_value());
                expectEquals(*info->programOrUnitId, 0);
            }
        }

        beginTest("Plugin Description - embedded class ID synthesis");
        {
            auto pluginFile = juce::File::getCurrentWorkingDirectory().getChildFile("HALion 7.vst3");
            auto description = halionbridge::detail::makeHalionDescriptionFromClassId(pluginFile, "3B63D74130B34AE397AF92A9659137D5");
            expect(description.has_value());
            if (description)
            {
                expect(description->isInstrument);
                expectEquals(description->name, juce::String("HALion 7"));
                expectEquals(description->pluginFormatName, juce::String("VST3"));
            }
        }

        beginTest("Build Info - generated metadata");
        {
            const auto buildInfo = halionbridge::getBuildInfo();
            const auto version = juce::String(buildInfo.versionString);
            const auto packageBasename = juce::String(buildInfo.packageBasename);

            expect(version.isNotEmpty());
            expect(packageBasename.startsWith("halionbridge-"));
            expectEquals(packageBasename, "halionbridge-" + version);
            expect(juce::String(buildInfo.gitShaShort).isNotEmpty());
            expect(version.endsWith("-mod") == buildInfo.isDirty);
        }

        beginTest("Log Level Parsing");
        {
            auto parsed = halionbridge::log::parseLevel("debug");
            expect(parsed.valid);
            expect(parsed.level == halionbridge::log::Level::debug);

            parsed = halionbridge::log::parseLevel(" WARNING ");
            expect(parsed.valid);
            expect(parsed.level == halionbridge::log::Level::warn);

            parsed = halionbridge::log::parseLevel("silent");
            expect(parsed.valid);
            expect(parsed.level == halionbridge::log::Level::off);

            parsed = halionbridge::log::parseLevel("nope");
            expect(!parsed.valid);
            expect(parsed.level == halionbridge::log::Level::info);
        }
    }
};

static BridgeTests bridgeTests;

int main(int argc, char* argv[])
{
    if (argc == 4 && juce::String(argv[1]) == kHoldScriptLockArgument)
        return runScriptLockHolder(argv[2], argv[3]);

    juce::ScopedJuceInitialiser_GUI juceInitialiser;

    ConsoleLogger logger;
    juce::Logger::setCurrentLogger(&logger);
    configureQuietRuntimeLogger();
    gTestTempRoot = juce::File::getSpecialLocation(juce::File::tempDirectory).getNonexistentChildFile("halionbridge_tests", "", false);
    gTestTempRoot.createDirectory();

    juce::UnitTestRunner runner;
    runner.setAssertOnFailure(false);
    runner.setPassesAreLogged(false);
    runner.runTestsInCategory("halionbridge");

    int failures = 0;
    for (int i = 0; i < runner.getNumResults(); ++i)
    {
        failures += runner.getResult(i)->failures;
    }

    juce::Logger::setCurrentLogger(nullptr);
    gTestTempRoot.deleteRecursively();

    return failures == 0 ? 0 : 1;
}
