#pragma once

namespace Agni::Cli
{
enum class CommandRoute
{
    File,
    Project,
    Formatter,
    Guide,
    Examples,
    Api,
    Search,
    Context,
    Explain,
    LanguageServer,
    BindC,
    Symbolize,
    Daemon,
    Inspect,
    Audit,
    DebugProbe,
    Android,
};

// Classify without opening files or validating options. argc includes argv[0].
auto RouteCommand(int argc, const char* const* argv) -> CommandRoute;

} // namespace Agni::Cli
