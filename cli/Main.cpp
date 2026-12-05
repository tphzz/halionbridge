#include "halionbridge/Bridge.h"
#include "halionbridge/BuildInfo.h"
#include "CliCommand.h"
#include "halionbridge/CrashDiagnostics.h"
#include "BuildWorker.h"
#include "BuildFile.h"
#include "Log.h"
#include "PathUtils.h"
#include "PluginScan.h"
#include "VstPresetMetadata.h"
#if HALIONBRIDGE_ENABLE_CONVERTERS
#include "halionbridge_converters/Converter.h"
#endif
#include <juce_events/juce_events.h>
#include <csignal>
#include <iostream>
#include <optional>
#include <span>
#include <vector>

#if JUCE_WINDOWS
#include <windows.h>
#endif

namespace
{
void signalStopHandler(int)
{
    halionbridge::requestStop();
}

#if JUCE_WINDOWS
BOOL WINAPI consoleStopHandler(DWORD controlType)
{
    switch (controlType)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        halionbridge::requestStop();
        return TRUE;
    default:
        return FALSE;
    }
}
#endif

void installStopHandlers()
{
    halionbridge::resetStopRequest();
    std::signal(SIGINT, signalStopHandler);
    std::signal(SIGTERM, signalStopHandler);

#if JUCE_WINDOWS
    SetConsoleCtrlHandler(consoleStopHandler, TRUE);
#endif
}

void writeVersionHeader(std::ostream& output)
{
    const auto buildInfo = halionbridge::getBuildInfo();
    output << "halionbridge " << buildInfo.versionString << "\n";
}

void writeTopLevelHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge build <build-directory> [--output-directory <dir>] [options]\n"
           << "  halionbridge init <build-directory> [--overwrite]\n"
           << "  halionbridge remap-vstpresets --input-directory <dir> --output-directory <dir> --old-root <path> --new-root <path>\n"
           << "  halionbridge inspect-vstpresets --input <file-or-directory> --output-json <report.json> [options]\n"
           << "  halionbridge render-vstpresets --input <file-or-directory> --midi <file-or-directory> [options]\n"
           << "  halionbridge inject-macro-page --input-directory <dir> --output-directory <dir> --donor-preset <file> [options]\n"
           << "  halionbridge vstpreset-metadata export --input-directory <dir> --metadata-csv <file> [options]\n"
           << "  halionbridge vstpreset-metadata apply --input-directory <dir> --metadata-csv <file> --output-directory <dir> [options]\n"
#if HALIONBRIDGE_ENABLE_CONVERTERS
           << "  halionbridge convert <converter-id> <source-path> [output-directory] [converter-options]\n"
#endif
           << "\n"
           << "Build command:\n"
           << "  build <build-directory> Run HALion Lua build scripts from a build directory.\n"
           << "  <build-directory>        Directory containing halionbridge_build.lua and build script Lua files.\n"
           << "\n"
           << "Setup command:\n"
           << "  init <build-directory>   Generate halionbridge_build.lua from top-level Lua files and exit.\n"
           << "  --overwrite              Replace an existing halionbridge_build.lua when used with init.\n"
           << "\n"
#if HALIONBRIDGE_ENABLE_CONVERTERS
           << "Converter command:\n"
           << "  convert --list           List converter IDs compiled into this halionbridge binary.\n"
           << "  convert <id> --help      Show converter-specific options.\n"
           << "\n"
#endif
           << "Preset remap command:\n"
           << "  remap-vstpresets       Copy .vstpreset files, ask HALion to rewrite matching sample paths, then copy results out.\n"
           << "  --input-directory <d>  Directory scanned recursively for .vstpreset files.\n"
           << "  --output-directory <d> Empty or missing destination directory for remapped presets.\n"
           << "  --old-root <path>      Existing sample path prefix to replace.\n"
           << "  --new-root <path>      New sample path prefix.\n"
           << "  --preset-plugin-code <H7|HS>\n"
           << "                          HALion savePreset plugin code for remapped presets. Defaults to H7.\n"
           << "\n"
           << "VSTPreset inspection command:\n"
           << "  inspect-vstpresets      Load presets through HALion and write a versioned JSON parameter report.\n"
           << "  --input <path>          One .vstpreset file or a directory scanned non-recursively by default.\n"
           << "  --output-json <file>    Destination .json report.\n"
           << "  --recursive             Include subdirectories when --input is a directory.\n"
           << "  --overwrite             Replace an existing report file.\n"
           << "\n"
           << "VSTPreset MIDI render command:\n"
           << "  render-vstpresets       Render every selected preset/MIDI pair to a sibling stereo WAV.\n"
           << "  --input <path>          One .vstpreset file or a directory scanned non-recursively by default.\n"
           << "  --midi <path>           Repeatable MIDI file or non-recursive MIDI directory input.\n"
           << "  --recursive             Include preset subdirectories.\n"
           << "  --resume                Resume an exact matching manifest and verify completed WAV files.\n"
           << "  --overwrite             Replace planned WAV outputs and render-report control files.\n"
           << "\n"
           << "Macro-page injection command:\n"
           << "  inject-macro-page      Add a donor macro page to HALion Sonic Program presets.\n"
           << "  --input-directory <d>  Directory scanned non-recursively by default.\n"
           << "  --output-directory <d> New directory published only after every preset succeeds.\n"
           << "  --donor-preset <file>  Program preset carrying the target macro page; its root is retained.\n"
           << "  --recursive             Include subdirectories and preserve their relative structure.\n"
           << "  --resume                Resume the exact interrupted run from its verified work directory.\n"
           << "  --chunk-size <n>        Presets per isolated HALion invocation. Defaults to 1000.\n"
           << "  --fail-fast             Stop after the first incomplete or failed chunk.\n"
           << "\n"
           << "VSTPreset metadata command:\n"
           << "  vstpreset-metadata export\n"
           << "                          Scan .vstpreset files and write their metadata to a CSV file.\n"
           << "  vstpreset-metadata apply\n"
           << "                          Apply metadata CSV rows to copied .vstpreset files in an output directory.\n"
           << "  --metadata-csv <file>   CSV file with filename_path and metadata columns.\n"
           << "  --recursive             Scan subdirectories for .vstpreset files.\n"
           << "\n"
           << "Plugin selection:\n"
           << "  --plugin <path>          Override the HALion 7 VST3 path.\n"
           << "\n"
           << "Runtime options:\n"
           << "  --output-directory <dir> Write build-script preset outputs under this directory.\n"
           << "  --timeout-seconds <n>    Build completion timeout. Defaults to 3600 seconds.\n"
           << "  --no-timeout             Wait indefinitely. Equivalent to --timeout-seconds 0.\n"
           << "  --build-chunk-size <n>   Number of Lua build scripts per HALion run. Defaults to 1000.\n"
           << "  --fail-fast              Stop after the first failed Lua build chunk.\n"
           << "  --gui                    Use JUCE's GUI-capable VST3 host format and show HALion's editor.\n"
           << "  --nokill                 Keep HALion loaded after build completion or failure for inspection.\n"
           << "\n"
           << "Diagnostics:\n"
           << "  --force-scan             Force VST3 plugin scanning instead of using the embedded class ID shortcut.\n"
           << "\n"
           << "General:\n"
           << "  --version                Show build version information and exit.\n"
           << "  --help, -h               Show this help and exit.\n"
           << "\n"
           << "Default behavior:\n"
           << "  Without --gui, halionbridge uses JUCE's headless VST3 host format and does not open an audio device.\n";
}

void printHelp()
{
    writeTopLevelHelp(std::cout);
}

void writeBuildHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge build <build-directory> [--output-directory <dir>] [options]\n"
           << "\n"
           << "Options:\n"
           << "  --output-directory <dir> Write build-script preset outputs under this directory.\n"
           << "  --plugin <path>          Override the HALion 7 VST3 path.\n"
           << "  --timeout-seconds <n>    Build completion timeout. Defaults to 3600 seconds.\n"
           << "  --no-timeout             Wait indefinitely.\n"
           << "  --build-chunk-size <n>   Number of Lua build scripts per HALion run. Defaults to 1000.\n"
           << "  --fail-fast              Stop after the first failed Lua build chunk.\n"
           << "  --gui                    Use JUCE's GUI-capable VST3 host format and show HALion's editor.\n"
           << "  --nokill                 Keep HALion loaded after completion or failure for inspection.\n"
           << "  --force-scan             Force VST3 plugin scanning instead of using the embedded class ID shortcut.\n";
}

void printBuildHelp()
{
    writeBuildHelp(std::cout);
}

void writeInitHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge init <build-directory> [--overwrite]\n"
           << "\n"
           << "Options:\n"
           << "  --overwrite Replace an existing halionbridge_build.lua.\n";
}

void printInitHelp()
{
    writeInitHelp(std::cout);
}

void writeRemapVstPresetsHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge remap-vstpresets --input-directory <dir> --output-directory <dir> --old-root <path> --new-root <path> "
              "[options]\n"
           << "\n"
           << "Required options:\n"
           << "  --input-directory <dir>     Directory scanned recursively for .vstpreset files.\n"
           << "  --output-directory <dir>    Empty or missing destination directory for remapped presets.\n"
           << "  --old-root <path>           Existing SampleOsc.Filename prefix.\n"
           << "  --new-root <path>           Replacement SampleOsc.Filename prefix.\n"
           << "\n"
           << "Remap options:\n"
           << "  --preset-plugin-code <H7|HS>\n"
           << "                              savePreset plugin code. Defaults to H7.\n"
           << "\n"
           << "Runtime options:\n"
           << "  --plugin <path>             Override the HALion 7 VST3 path.\n"
           << "  --timeout-seconds <n>       Completion timeout. Defaults to 3600 seconds.\n"
           << "  --no-timeout                Wait indefinitely.\n"
           << "  --gui                       Use JUCE's GUI-capable VST3 host format and show HALion's editor.\n"
           << "  --nokill                    Keep HALion loaded after completion or failure for inspection.\n"
           << "  --force-scan                Force VST3 plugin scanning instead of using the embedded class ID shortcut.\n";
}

void printRemapVstPresetsHelp()
{
    writeRemapVstPresetsHelp(std::cout);
}

void writeInspectVstPresetsHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge inspect-vstpresets --input <file-or-directory> --output-json <report.json> [options]\n"
           << "\n"
           << "Required options:\n"
           << "  --input <path>             One .vstpreset file or a directory.\n"
           << "  --output-json <file>       Destination for the versioned JSON inspection report.\n"
           << "\n"
           << "Inspection options:\n"
           << "  --recursive                Include subdirectories when --input is a directory.\n"
           << "  --overwrite                Replace an existing report file.\n"
           << "\n"
           << "Runtime options:\n"
           << "  --plugin <path>            Override the HALion 7 VST3 path.\n"
           << "  --timeout-seconds <n>      Completion timeout. Defaults to 3600 seconds.\n"
           << "  --no-timeout               Wait indefinitely.\n"
           << "  --gui                      Use JUCE's GUI-capable VST3 host format and show HALion's editor.\n"
           << "  --nokill                   Keep HALion loaded after completion or failure for inspection.\n"
           << "  --force-scan               Force VST3 plugin scanning instead of using the embedded class ID shortcut.\n";
}

void printInspectVstPresetsHelp()
{
    writeInspectVstPresetsHelp(std::cout);
}

void writeRenderVstPresetsHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge render-vstpresets --input <file-or-directory> --midi <file-or-directory> [options]\n"
           << "\n"
           << "Required options:\n"
           << "  --input <path>             One .vstpreset file or a directory.\n"
           << "  --midi <path>              Repeatable .mid/.midi file or a non-recursive directory.\n"
           << "\n"
           << "Selection and output:\n"
           << "  --recursive                Include preset subdirectories.\n"
           << "  --report-jsonl <file>      JSONL diagnostics report; a deterministic default is used otherwise.\n"
           << "  --resume                   Resume an exact matching manifest and structurally verify completed WAVs.\n"
           << "  --overwrite                Atomically replace planned outputs.\n"
           << "  --skip-disk-space-check    Skip the conservative free-space preflight.\n"
           << "\n"
           << "Audio:\n"
           << "  --sample-rate <n>          Output sample rate. Defaults to 48000.\n"
           << "  --bit-depth <16|24|32>     PCM 16/24-bit or IEEE float 32-bit. Defaults to 24.\n"
           << "  --tail-seconds <seconds>   Render beyond the MIDI end. Defaults to 0.\n"
           << "  --preset-settle-ms <ms>    Preset activation guard before each MIDI file. Defaults to 500.\n"
           << "\n"
           << "Runtime:\n"
           << "  --chunk-size <n>           Render pairs per isolated work unit. Defaults to 32.\n"
           << "  --jobs <n>                 Requested render workers. Defaults to 1.\n"
           << "  --fail-fast                Stop after the first failed pair.\n"
           << "  --plugin <path>            Override the HALion 7 VST3 path.\n"
           << "  --timeout-seconds <n>      Completion timeout. Defaults to 3600 seconds.\n"
           << "  --no-timeout               Wait indefinitely.\n"
           << "  --gui                      Use JUCE's GUI-capable VST3 host format; requires --jobs 1.\n"
           << "  --force-scan               Force VST3 scanning instead of the embedded class ID shortcut.\n";
}

void printRenderVstPresetsHelp()
{
    writeRenderVstPresetsHelp(std::cout);
}

void writeInjectMacroPageHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge inject-macro-page --input-directory <dir> --output-directory <dir> --donor-preset <file> [options]\n"
           << "\n"
           << "Required options:\n"
           << "  --input-directory <dir>  Directory containing source Program .vstpreset files.\n"
           << "  --output-directory <dir> Destination directory. Created if missing; colliding presets require --overwrite or --resume.\n"
           << "  --donor-preset <file>    Program .vstpreset (not a Layer preset) carrying the target macro page on its Program root.\n"
           << "\n"
           << "Injection options:\n"
           << "  --recursive              Include subdirectories and preserve their relative paths.\n"
           << "  --resume                 Resume a matching interrupted run after hash verification.\n"
           << "  --overwrite              Atomically replace colliding .vstpreset files in the output directory.\n"
           << "  --chunk-size <n>         Presets per isolated HALion invocation. Defaults to 1000.\n"
           << "  --fail-fast              Stop after the first incomplete or failed chunk.\n"
           << "\n"
           << "Runtime options:\n"
           << "  --plugin <path>          Override the HALion 7 VST3 path.\n"
           << "  --timeout-seconds <n>    Per-invocation completion timeout. Defaults to 3600 seconds.\n"
           << "  --no-timeout             Wait indefinitely.\n"
           << "  --gui                    Use JUCE's GUI-capable VST3 host format and show HALion's editor.\n"
           << "  --force-scan             Force VST3 plugin scanning instead of using the embedded class ID shortcut.\n";
}

void printInjectMacroPageHelp()
{
    writeInjectMacroPageHelp(std::cout);
}

void writeVstPresetMetadataHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge vstpreset-metadata export --input-directory <dir> --metadata-csv <file> [options]\n"
           << "  halionbridge vstpreset-metadata apply --input-directory <dir> --metadata-csv <file> --output-directory <dir> [options]\n"
           << "\n"
           << "Subcommands:\n"
           << "  export  Scan .vstpreset files and write their metadata to a CSV file.\n"
           << "  apply   Apply metadata CSV rows to copied .vstpreset files in an output directory.\n"
           << "\n"
           << "Options:\n"
           << "  --input-directory <dir>  Directory scanned for .vstpreset files.\n"
           << "  --metadata-csv <file>    CSV file with filename_path and metadata columns.\n"
           << "  --output-directory <dir> Empty or missing destination directory for apply.\n"
           << "  --recursive              Scan subdirectories.\n"
           << "  --overwrite              Replace an existing CSV during export.\n";
}

void writeVstPresetMetadataExportHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge vstpreset-metadata export --input-directory <dir> --metadata-csv <file> [options]\n"
           << "\n"
           << "Options:\n"
           << "  --input-directory <dir>  Directory scanned for .vstpreset files.\n"
           << "  --metadata-csv <file>    CSV file to write.\n"
           << "  --recursive              Scan subdirectories.\n"
           << "  --overwrite              Replace an existing CSV.\n";
}

void writeVstPresetMetadataApplyHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge vstpreset-metadata apply --input-directory <dir> --metadata-csv <file> --output-directory <dir> [options]\n"
           << "\n"
           << "Options:\n"
           << "  --input-directory <dir>  Directory scanned for .vstpreset files.\n"
           << "  --metadata-csv <file>    CSV file with filename_path and metadata columns.\n"
           << "  --output-directory <dir> Empty or missing destination directory for updated preset copies.\n"
           << "  --recursive              Scan subdirectories.\n";
}

void writeVstPresetMetadataHelpForArgs(std::ostream& output, std::span<const std::string> args, const bool includeHeader = true)
{
    if (!args.empty() && args.front() == "export")
        writeVstPresetMetadataExportHelp(output, includeHeader);
    else if (!args.empty() && args.front() == "apply")
        writeVstPresetMetadataApplyHelp(output, includeHeader);
    else
        writeVstPresetMetadataHelp(output, includeHeader);
}

void printVersion()
{
    const auto buildInfo = halionbridge::getBuildInfo();
    const auto ref = buildInfo.isTaggedRelease ? buildInfo.gitTag : buildInfo.gitBranch;

    std::cout << "halionbridge " << buildInfo.versionString << "\n"
              << "package: " << buildInfo.packageBasename << "\n"
              << "git: " << buildInfo.gitShaShort << "\n"
              << "ref: " << ref << "\n"
              << "source: " << (buildInfo.isDirty ? "modified" : "clean") << "\n";
}

bool isInternalWorkerCommand(const juce::StringArray& args)
{
    std::vector<std::string> commandArgs;
    commandArgs.reserve(static_cast<size_t>(args.size()));
    for (const auto& arg : args)
        commandArgs.push_back(arg.toStdString());

    const auto command = halionbridge::detail::classifyCliCommand(commandArgs);
    return command == halionbridge::detail::CliCommandKind::buildWorker ||
           command == halionbridge::detail::CliCommandKind::renderVstPresetsWorker ||
           command == halionbridge::detail::CliCommandKind::scanPluginWorker;
}

bool hasHelpArgument(const juce::StringArray& args, const int firstIndex)
{
    for (int i = firstIndex; i < args.size(); ++i)
    {
        if (args[i] == "--help" || args[i] == "-h")
            return true;
    }

    return false;
}

void writeCliDiagnostics(std::ostream& output, const std::vector<halionbridge::detail::CliDiagnostic>& diagnostics)
{
    auto wroteAny = false;

    for (const auto& diagnostic : diagnostics)
    {
        if (wroteAny)
            output << "\n";

        switch (diagnostic.level)
        {
        case halionbridge::detail::CliDiagnosticLevel::info:
            output << "Info:\n";
            break;
        case halionbridge::detail::CliDiagnosticLevel::warning:
            output << "Warning:\n";
            break;
        case halionbridge::detail::CliDiagnosticLevel::error:
            output << "Error:\n";
            break;
        }

        output << "  " << diagnostic.message << "\n";
        wroteAny = true;
    }

    if (wroteAny)
        output << "\n";
}

std::vector<halionbridge::detail::CliDiagnostic> makeErrorDiagnostics(const juce::String& message)
{
    auto diagnostics = std::vector<halionbridge::detail::CliDiagnostic>{};
    for (const auto& line : juce::StringArray::fromLines(message))
    {
        if (line.isNotEmpty())
            diagnostics.push_back({halionbridge::detail::CliDiagnosticLevel::error, line.toStdString()});
    }
    return diagnostics;
}

#if HALIONBRIDGE_ENABLE_CONVERTERS
std::string converterDiagnosticText(const halionbridge::converters::Diagnostic& diagnostic)
{
    return diagnostic.source.empty() ? diagnostic.message : diagnostic.source.string() + ": " + diagnostic.message;
}

void writeConverterDiagnostics(std::ostream& output, const std::vector<halionbridge::converters::Diagnostic>& diagnostics)
{
    auto wroteAny = false;

    for (const auto& diagnostic : diagnostics)
    {
        if (wroteAny)
            output << "\n";

        switch (diagnostic.level)
        {
        case halionbridge::converters::DiagnosticLevel::info:
            output << "Info:\n";
            break;
        case halionbridge::converters::DiagnosticLevel::warning:
            output << "Warning:\n";
            break;
        case halionbridge::converters::DiagnosticLevel::error:
            output << "Error:\n";
            break;
        }

        output << "  " << converterDiagnosticText(diagnostic) << "\n";
        wroteAny = true;
    }

    if (wroteAny)
        output << "\n";
}

void writeConvertHelp(std::ostream& output, const bool includeHeader = true)
{
    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << "Usage:\n"
           << "  halionbridge convert <converter-id> <source-path> [output-directory] [converter-options]\n"
           << "  halionbridge convert --list\n"
           << "  halionbridge convert <converter-id> --help\n";
}

void writeConverterHelp(std::ostream& output, const halionbridge::converters::ConverterDefinition& converter,
                        const bool includeHeader = true)
{
    if (converter.helpText == nullptr)
    {
        writeConvertHelp(output, includeHeader);
        return;
    }

    if (includeHeader)
        writeVersionHeader(output);

    output << (includeHeader ? "\n" : "") << converter.helpText();
}

bool hasArgumentDiagnostic(const halionbridge::converters::ConverterResult& result)
{
    for (const auto& diagnostic : result.diagnostics)
        if (diagnostic.code == "argument")
            return true;

    return false;
}

void logDiagnostic(const halionbridge::converters::Diagnostic& diagnostic)
{
    const auto text = converterDiagnosticText(diagnostic);

    switch (diagnostic.level)
    {
    case halionbridge::converters::DiagnosticLevel::info:
        halionbridge::log::info("{}", text);
        break;
    case halionbridge::converters::DiagnosticLevel::warning:
        halionbridge::log::warn("{}", text);
        break;
    case halionbridge::converters::DiagnosticLevel::error:
        halionbridge::log::error("{}", text);
        break;
    }
}

int runConvertCommand(std::span<const std::string> args)
{
    halionbridge::converters::ConverterRegistry registry;
    halionbridge::converters::registerCompiledConverters(registry);

    if (args.empty() || args[0] == "--help" || args[0] == "-h")
    {
        writeVersionHeader(std::cout);
        std::cout << "\n";
        writeConvertHelp(std::cout, false);
        return 0;
    }

    if (args[0] == "--list")
    {
        writeVersionHeader(std::cout);
        std::cout << "\n";
        const auto converters = registry.listVisible();
        if (converters.empty())
        {
            std::cout << "No converters are compiled into this halionbridge binary.\n";
            return 0;
        }

        std::cout << "Available converters:\n";
        for (const auto& converter : converters)
            std::cout << "  " << converter.id << "  " << converter.summary << "\n";
        return 0;
    }

    const auto* converter = registry.find(args[0]);
    if (converter == nullptr)
    {
        writeVersionHeader(std::cerr);
        std::cerr << "\n";
        writeCliDiagnostics(std::cerr,
                            {{halionbridge::detail::CliDiagnosticLevel::error,
                              "Unknown converter '" + args[0] + "'. Run halionbridge convert --list to see available converters."}});
        writeConvertHelp(std::cerr, false);
        return 1;
    }

    for (size_t i = 1; i < args.size(); ++i)
    {
        if (args[i] == "--help" || args[i] == "-h")
        {
            writeVersionHeader(std::cout);
            std::cout << "\n";
            writeConverterHelp(std::cout, *converter, false);
            return 0;
        }
    }

    const auto converterArgs = std::span<const std::string>(args.data() + 1, args.size() - 1);
    if (converter->validateArguments != nullptr)
    {
        const auto preflight = converter->validateArguments(converterArgs);
        if (preflight.exitCode != 0)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeConverterDiagnostics(std::cerr, preflight.diagnostics);
            if (preflight.errorKind == halionbridge::converters::ConverterArgumentErrorKind::syntax)
                writeConverterHelp(std::cerr, *converter, false);
            return preflight.exitCode;
        }
    }

    writeVersionHeader(std::cout);
    std::cout << "\n";
    halionbridge::log::configureFromEnvironment();

    auto usedStreamingContext = false;
    auto result = halionbridge::converters::ConverterResult{};

    if (converter->runWithContext != nullptr)
    {
        auto context = halionbridge::converters::ConverterRunContext{[](const halionbridge::converters::Diagnostic& diagnostic, void*)
                                                                     { logDiagnostic(diagnostic); },
                                                                     [](void*) { return halionbridge::isStopRequested(); }, nullptr};
        result = converter->runWithContext(converterArgs, context);
        usedStreamingContext = true;
    }
    else if (converter->run != nullptr)
    {
        result = converter->run(converterArgs);
    }
    else
    {
        halionbridge::log::error("Converter '{}' is not executable.", args[0]);
        return 1;
    }

    if (!usedStreamingContext)
        for (const auto& diagnostic : result.diagnostics)
            logDiagnostic(diagnostic);

    if (result.exitCode != 0 && hasArgumentDiagnostic(result))
    {
        halionbridge::log::flush();
        writeConverterHelp(std::cerr, *converter, false);
    }

    halionbridge::log::flush();

    return result.exitCode;
}
#endif

} // namespace

class ConsoleLogger : public juce::Logger
{
    void logMessage(const juce::String& message) override
    {
        for (auto line : juce::StringArray::fromLines(message))
        {
            line = line.trim();
            if (line.isEmpty())
                continue;

            const auto lower = line.toLowerCase();
            const auto text = line.toStdString();

            if (lower.startsWith("error:") || lower.startsWith("failed:") || lower.contains("[error]"))
                halionbridge::log::error("{}", text);
            else if (lower.startsWith("warning:") || lower.startsWith("warn:") || lower.contains("[warning]") || lower.contains("[warn]"))
                halionbridge::log::warn("{}", text);
            else if (line.startsWithChar('['))
                halionbridge::log::debug("{}", text);
            else
                halionbridge::log::info("{}", text);
        }
    }
};

int main(int argc, char* argv[])
{
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    juce::StringArray juceArgs;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
    {
        juceArgs.add(juce::String(argv[i]));
        args.emplace_back(argv[i]);
    }

    const auto command = halionbridge::detail::classifyCliCommand(args);

    if (command == halionbridge::detail::CliCommandKind::help && !isInternalWorkerCommand(juceArgs))
    {
        printHelp();
        return 0;
    }

    if (command == halionbridge::detail::CliCommandKind::version && !isInternalWorkerCommand(juceArgs))
    {
        printVersion();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "build" && hasHelpArgument(juceArgs, 1))
    {
        printBuildHelp();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "init" && hasHelpArgument(juceArgs, 1))
    {
        printInitHelp();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "remap-vstpresets" && hasHelpArgument(juceArgs, 1))
    {
        printRemapVstPresetsHelp();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "inspect-vstpresets" && hasHelpArgument(juceArgs, 1))
    {
        printInspectVstPresetsHelp();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "render-vstpresets" && hasHelpArgument(juceArgs, 1))
    {
        printRenderVstPresetsHelp();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "inject-macro-page" && hasHelpArgument(juceArgs, 1))
    {
        printInjectMacroPageHelp();
        return 0;
    }

    if (juceArgs.size() > 0 && juceArgs[0] == "vstpreset-metadata" && hasHelpArgument(juceArgs, 1))
    {
        const auto metadataArgs = std::span<const std::string>(args.data() + 1, args.size() - 1);
        writeVstPresetMetadataHelpForArgs(std::cout, metadataArgs);
        return 0;
    }

    if (command == halionbridge::detail::CliCommandKind::unknown)
    {
        writeVersionHeader(std::cerr);
        std::cerr << "\n";

        if (!args.empty() && args.front().starts_with("-"))
            writeCliDiagnostics(std::cerr, {{halionbridge::detail::CliDiagnosticLevel::error, "Unknown argument: " + args.front()}});
        else if (!args.empty())
            writeCliDiagnostics(std::cerr, {{halionbridge::detail::CliDiagnosticLevel::error, "Unknown command: " + args.front()}});
        else
            writeCliDiagnostics(std::cerr, {{halionbridge::detail::CliDiagnosticLevel::error, "Missing command."}});

        writeTopLevelHelp(std::cerr, false);
        return 1;
    }

    installStopHandlers();

    if (command == halionbridge::detail::CliCommandKind::init)
    {
        const auto initResult = halionbridge::detail::runInitCommand(juceArgs);
        if (initResult.exitCode != 0)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, makeErrorDiagnostics(initResult.message));
            if (initResult.appendHelp)
                writeInitHelp(std::cerr, false);
            return initResult.exitCode;
        }

        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();
        halionbridge::log::info("{} with {} Lua build script file(s).", initResult.message.toStdString(), initResult.moduleNames.size());
        if (initResult.warning.isNotEmpty())
            halionbridge::log::warn("{}", initResult.warning.toStdString());

        halionbridge::log::flush();
        return initResult.exitCode;
    }

    if (command == halionbridge::detail::CliCommandKind::vstPresetMetadata)
    {
        const auto metadataArgs = std::span<const std::string>(args.data() + 1, args.size() - 1);
        auto parseResult = halionbridge::detail::parseVstPresetMetadataOptionsDetailed(metadataArgs);
        if (!parseResult.options)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, parseResult.diagnostics);
            if (parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax)
                writeVstPresetMetadataHelpForArgs(std::cerr, metadataArgs, false);
            return 1;
        }

        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();

        const auto runResult = halionbridge::detail::runVstPresetMetadataCommand(*parseResult.options);
        for (const auto& diagnostic : runResult.diagnostics)
        {
            switch (diagnostic.level)
            {
            case halionbridge::detail::CliDiagnosticLevel::info:
                halionbridge::log::info("{}", diagnostic.message);
                break;
            case halionbridge::detail::CliDiagnosticLevel::warning:
                halionbridge::log::warn("{}", diagnostic.message);
                break;
            case halionbridge::detail::CliDiagnosticLevel::error:
                halionbridge::log::error("{}", diagnostic.message);
                break;
            }
        }
        halionbridge::log::flush();
        return runResult.exitCode;
    }

#if HALIONBRIDGE_ENABLE_CONVERTERS
    if (command == halionbridge::detail::CliCommandKind::convert)
    {
        const auto convertArgs = std::span<const std::string>(args.data() + 1, args.size() - 1);
        const auto exitCode = runConvertCommand(convertArgs);
        halionbridge::log::flush();
        return exitCode;
    }
#endif

#if !HALIONBRIDGE_ENABLE_CONVERTERS
    if (command == halionbridge::detail::CliCommandKind::convert)
    {
        writeVersionHeader(std::cerr);
        std::cerr << "\n";
        writeCliDiagnostics(std::cerr, {{halionbridge::detail::CliDiagnosticLevel::error, "Command is not available in this build."}});
        writeTopLevelHelp(std::cerr, false);
        return 1;
    }
#endif

    auto parsedRemapOptions = std::optional<halionbridge::VstPresetRemapOptions>{};
    auto parsedInspectionOptions = std::optional<halionbridge::VstPresetInspectionOptions>{};
    auto parsedMacroPageOptions = std::optional<halionbridge::VstPresetMacroPageInjectionOptions>{};
    auto parsedRenderOptions = std::optional<halionbridge::VstPresetRenderOptions>{};
    auto parsedBuildOptions = std::optional<halionbridge::AppOptions>{};

    if (command == halionbridge::detail::CliCommandKind::remapVstPresets)
    {
        const auto remapArgs = std::vector<std::string>(args.begin() + 1, args.end());
        auto parseResult = halionbridge::detail::parseVstPresetRemapOptionsDetailed(remapArgs);
        if (!parseResult.options)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, parseResult.diagnostics);
            if (parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax)
                writeRemapVstPresetsHelp(std::cerr, false);
            return 1;
        }

        parsedRemapOptions = std::move(*parseResult.options);
        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();
    }
    else if (command == halionbridge::detail::CliCommandKind::injectMacroPage)
    {
        const auto injectionArgs = std::vector<std::string>(args.begin() + 1, args.end());
        auto parseResult = halionbridge::detail::parseVstPresetMacroPageInjectionOptionsDetailed(injectionArgs);
        if (!parseResult.options)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, parseResult.diagnostics);
            if (parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax)
                writeInjectMacroPageHelp(std::cerr, false);
            return 1;
        }

        parsedMacroPageOptions = std::move(*parseResult.options);
        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();
    }
    else if (command == halionbridge::detail::CliCommandKind::inspectVstPresets)
    {
        const auto inspectionArgs = std::vector<std::string>(args.begin() + 1, args.end());
        auto parseResult = halionbridge::detail::parseVstPresetInspectionOptionsDetailed(inspectionArgs);
        if (!parseResult.options)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, parseResult.diagnostics);
            if (parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax)
                writeInspectVstPresetsHelp(std::cerr, false);
            return 1;
        }

        parsedInspectionOptions = std::move(*parseResult.options);
        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();
    }
    else if (command == halionbridge::detail::CliCommandKind::renderVstPresets)
    {
        const auto renderArgs = std::vector<std::string>(args.begin() + 1, args.end());
        auto parseResult = halionbridge::detail::parseVstPresetRenderOptionsDetailed(renderArgs);
        if (!parseResult.options)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, parseResult.diagnostics);
            if (parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax)
                writeRenderVstPresetsHelp(std::cerr, false);
            return 1;
        }

        parsedRenderOptions = std::move(*parseResult.options);
        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();
    }
    else if (command == halionbridge::detail::CliCommandKind::build)
    {
        auto buildArgs = args;
        buildArgs.erase(buildArgs.begin());

        auto parseResult = halionbridge::detail::parseBuildOptionsDetailed(buildArgs);
        if (!parseResult.options)
        {
            writeVersionHeader(std::cerr);
            std::cerr << "\n";
            writeCliDiagnostics(std::cerr, parseResult.diagnostics);
            if (parseResult.errorKind == halionbridge::detail::CliParseErrorKind::syntax)
                writeBuildHelp(std::cerr, false);
            return 1;
        }

        parsedBuildOptions = std::move(*parseResult.options);
        writeVersionHeader(std::cout);
        std::cout << "\n";
        halionbridge::log::configureFromEnvironment();
    }
    else
    {
        halionbridge::log::configureFromEnvironment();
    }

    halionbridge::installCrashDiagnostics();
    juce::ScopedJuceInitialiser_GUI juceInitialiser;

    ConsoleLogger logger;
    juce::Logger::setCurrentLogger(&logger);

    if (command == halionbridge::detail::CliCommandKind::scanPluginWorker)
    {
        const auto exitCode = halionbridge::detail::runPluginScanWorker(juceArgs);
        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return exitCode;
    }

    if (command == halionbridge::detail::CliCommandKind::buildWorker)
    {
        auto options = halionbridge::detail::parseBuildWorkerArguments(args);
        if (!options)
        {
            juce::Logger::setCurrentLogger(nullptr);
            halionbridge::log::flush();
            return halionbridge::detail::runResultToBuildWorkerExitCode(halionbridge::RunResult::invalidOptions);
        }

        const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        options->executableFile = halionbridge::detail::toStdPath(executableFile);

        halionbridge::Bridge app;
        const auto runResult = app.runDetailed(*options);
        const auto exitCode = halionbridge::detail::runResultToBuildWorkerExitCode(runResult);
        if (const auto& resultFile = halionbridge::detail::AppOptionsAccess::buildWorkerResultFile(*options))
        {
            const auto resultPath = halionbridge::detail::toJuceString(*resultFile);
            if (!juce::File(resultPath).replaceWithText(juce::String(exitCode)))
                halionbridge::log::warn("Failed to write HALion build worker result file: {}", resultFile->string());
        }

        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return exitCode;
    }

    if (command == halionbridge::detail::CliCommandKind::renderVstPresetsWorker)
    {
        auto options = halionbridge::detail::parseVstPresetRenderWorkerOptions(args);
        if (!options)
        {
            juce::Logger::setCurrentLogger(nullptr);
            halionbridge::log::flush();
            return 1;
        }

        const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        options->executableFile = halionbridge::detail::toStdPath(executableFile);
        halionbridge::Bridge app;
        const auto result = app.renderVstPresetsDetailed(*options);
        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return result == halionbridge::RunResult::success ? 0 : 1;
    }

    if (command == halionbridge::detail::CliCommandKind::remapVstPresets)
    {
        jassert(parsedRemapOptions.has_value());

        const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        parsedRemapOptions->executableFile = halionbridge::detail::toStdPath(executableFile);

        halionbridge::Bridge app;
        const auto runResult = app.remapVstPresetsDetailed(*parsedRemapOptions);
        if (runResult != halionbridge::RunResult::success)
        {
            if (runResult == halionbridge::RunResult::stopped)
                halionbridge::log::warn("halionbridge preset remap stopped by user request.");
            else
                halionbridge::log::error("Failed to run halionbridge preset remap.");

            juce::Logger::setCurrentLogger(nullptr);
            halionbridge::log::flush();
            return 1;
        }

        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return 0;
    }

    if (command == halionbridge::detail::CliCommandKind::inspectVstPresets)
    {
        jassert(parsedInspectionOptions.has_value());

        const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        parsedInspectionOptions->executableFile = halionbridge::detail::toStdPath(executableFile);

        halionbridge::Bridge app;
        const auto runResult = app.inspectVstPresetsDetailed(*parsedInspectionOptions);
        if (runResult != halionbridge::RunResult::success)
        {
            if (runResult == halionbridge::RunResult::stopped)
                halionbridge::log::warn("halionbridge VSTPreset inspection stopped by user request.");
            else if (runResult == halionbridge::RunResult::inspectionFailed)
                halionbridge::log::error("VSTPreset inspection completed with one or more failed presets.");
            else
                halionbridge::log::error("Failed to run halionbridge VSTPreset inspection.");

            juce::Logger::setCurrentLogger(nullptr);
            halionbridge::log::flush();
            return 1;
        }

        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return 0;
    }

    if (command == halionbridge::detail::CliCommandKind::injectMacroPage)
    {
        jassert(parsedMacroPageOptions.has_value());

        const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        parsedMacroPageOptions->executableFile = halionbridge::detail::toStdPath(executableFile);

        halionbridge::Bridge app;
        const auto runResult = app.injectMacroPageDetailed(*parsedMacroPageOptions);
        if (runResult != halionbridge::RunResult::success)
        {
            if (runResult == halionbridge::RunResult::stopped)
                halionbridge::log::warn("halionbridge macro-page injection stopped by user request.");
            else if (runResult == halionbridge::RunResult::macroPageInjectionFailed)
                halionbridge::log::error("Macro-page injection completed with one or more presets still pending.");
            else
                halionbridge::log::error("Failed to run halionbridge macro-page injection.");

            juce::Logger::setCurrentLogger(nullptr);
            halionbridge::log::flush();
            return 1;
        }

        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return 0;
    }

    if (command == halionbridge::detail::CliCommandKind::renderVstPresets)
    {
        jassert(parsedRenderOptions.has_value());

        const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        parsedRenderOptions->executableFile = halionbridge::detail::toStdPath(executableFile);

        halionbridge::Bridge app;
        const auto runResult = app.renderVstPresetsDetailed(*parsedRenderOptions);
        if (runResult != halionbridge::RunResult::success)
        {
            if (runResult == halionbridge::RunResult::stopped)
                halionbridge::log::warn("halionbridge VSTPreset MIDI rendering stopped by user request.");
            else if (runResult == halionbridge::RunResult::renderFailed)
                halionbridge::log::error("VSTPreset MIDI rendering completed with one or more failed pairs.");
            else
                halionbridge::log::error("Failed to run halionbridge VSTPreset MIDI rendering.");

            juce::Logger::setCurrentLogger(nullptr);
            halionbridge::log::flush();
            return 1;
        }

        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return 0;
    }

    if (command != halionbridge::detail::CliCommandKind::build)
    {
        halionbridge::log::error("Command is not available in this build.");
        halionbridge::log::error("Run \"halionbridge --help\" to see available commands.");
        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        writeTopLevelHelp(std::cerr);
        return 1;
    }

    jassert(parsedBuildOptions.has_value());

    const auto executableFile = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    parsedBuildOptions->executableFile = halionbridge::detail::toStdPath(executableFile);

    halionbridge::Bridge app;
    const auto runResult = app.runDetailed(*parsedBuildOptions);
    if (runResult != halionbridge::RunResult::success)
    {
        if (runResult == halionbridge::RunResult::stopped)
            halionbridge::log::warn("halionbridge stopped by user request.");
        else
            halionbridge::log::error("Failed to run halionbridge.");

        juce::Logger::setCurrentLogger(nullptr);
        halionbridge::log::flush();
        return 1;
    }

    juce::Logger::setCurrentLogger(nullptr);
    halionbridge::log::flush();
    return 0;
}
