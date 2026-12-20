#include "lint_policy.hpp"

#include "format/Formatter.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "toml_include.hpp"

#include <algorithm>
#include <cstdlib>
#include <expected>
#include <optional>
#include <sstream>
#include <system_error>

namespace Agni {
namespace fs = std::filesystem;
namespace {
struct Rule {
    std::string_view code, name, description;
    LintLevel recommended, strict;
    LintLevel first_party = strict;
};
constexpr Rule rules[] = {
    {"W0922", "import.unused", "Unused explicit imports", LintLevel::Warn, LintLevel::Error},
    {"W0938", "discard.needless", "Unnecessary discard", LintLevel::Warn, LintLevel::Error},
    {"W0939", "move.redundant-return", "Unnecessary return move", LintLevel::Warn,
     LintLevel::Error},
    {"W0940", "recursion.direct", "Resolved calls to the enclosing function", LintLevel::Off,
     LintLevel::Off},
    {"W0941", "unsafe.explicit-block", "Explicit unsafe blocks", LintLevel::Off, LintLevel::Off},
    {"W0921", "redundant_conversion", "Redundant cast in a conversion context", LintLevel::Warn,
     LintLevel::Warn},
    {"W0927", "unused_private_declaration",
     "Private declaration with no reference outside its definition", LintLevel::Warn,
     LintLevel::Warn},
    {"W0928", "unexplained_error_discard", "Discarded result error without an explanation",
     LintLevel::Warn, LintLevel::Warn},
#define AGNI_IDIOM(name, code, severity, description)                                              \
    {#code, #name, description, LintLevel::severity, LintLevel::severity},
#include "lint_idioms.def"
#undef AGNI_IDIOM
#define AGNI_IDIOM(name, code, severity, description)                                              \
    {#code, #name, description, LintLevel::Off, LintLevel::Off, LintLevel::severity},
#include "lint_quality.def"
#undef AGNI_IDIOM
};
static_assert(std::size(rules) == std::tuple_size_v<decltype(LintPolicy::settings)>);
constexpr std::string_view levels[] = {"off", "info", "warn", "error", "forbid"};
std::optional<size_t> index_of(std::string_view rule) noexcept {
    for (size_t i = 0; i < std::size(rules); ++i) {
        if (rules[i].name == rule) {
            return i;
        }
    }
    return std::nullopt;
}
} // namespace
bool is_lint_rule(std::string_view name) {
    return std::any_of(std::begin(rules), std::end(rules),
                       [&](const Rule& rule) { return rule.name == name; });
}
std::string_view lint_rule_name(std::string_view code) {
    for (const auto& rule : rules) {
        if (rule.code == code) {
            return rule.name;
        }
    }
    return {};
}
LintLevel LintPolicy::level(std::string_view rule) const {
    const auto index = index_of(rule);
    if (!index) {
        std::abort();
    }
    return settings[*index].level;
}
std::string LintPolicy::origin(std::string_view rule) const {
    const auto index = index_of(rule);
    if (!index) {
        std::abort();
    }
    return settings[*index].origin;
}

namespace {
constexpr std::string_view profile_name(LintProfile profile) {
    switch (profile) {
    case LintProfile::Strict:
        return "strict";
    case LintProfile::FirstParty:
        return "first-party";
    case LintProfile::Recommended:
        return "recommended";
    }
    return {};
}
constexpr auto policy_file = "agni-lint.toml";
std::expected<toml::table, std::string> read_settings(const fs::path& path, size_t limit = 65536) {
    const auto data = ReadBounded(path, limit);
    if (data.m_Status != BoundedRead::Status::Ok) {
        return std::unexpected(
            path.string() + (data.m_Status == BoundedRead::Status::TooLarge
                                 ? ": configuration exceeds " + std::to_string(limit) + " bytes"
                                 : ": cannot read configuration"));
    }
    auto parsed = TryParseToml(data.m_Text, path.string());
    if (!parsed) {
        return std::unexpected(path.string() + ":" + std::to_string(parsed.error().line) + ": " +
                               parsed.error().description);
    }
    return std::move(*parsed);
}
std::expected<bool, std::string> exists_config(const fs::path& path) {
    std::error_code ec;
    const auto type = fs::symlink_status(path, ec);
    if (type.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory ||
        ec == std::errc::not_a_directory) {
        return false;
    }
    if (ec) {
        return std::unexpected(path.string() + ": " + ec.message());
    }
    if (!fs::exists(type)) {
        return false;
    }
    if (!fs::is_regular_file(type)) {
        return std::unexpected(path.string() + ": expected a regular file");
    }
    return true;
}
// Standalone files have no project graph. Select the nearest manifest first, then only
// a workspace that actually lists that package. Never traverse dependency edges.
struct Scope {
    fs::path root, member;
};
std::expected<Scope, std::string> discover_scope(fs::path dir) {
    fs::path standalone;
    for (;;) {
        std::error_code ec;
        if (fs::is_regular_file(dir / "agni.toml", ec)) {
            break;
        }
        if (standalone.empty()) {
            const auto has_config = exists_config(dir / policy_file);
            if (!has_config) {
                return std::unexpected(has_config.error());
            }
            if (*has_config) {
                standalone = dir;
            }
        }
        if (dir == dir.parent_path()) {
            return Scope{standalone, standalone};
        }
        dir = dir.parent_path();
    }
    for (auto parent = dir.parent_path(); parent != parent.parent_path();
         parent = parent.parent_path()) {
        const auto manifest = parent / "agni.toml";
        std::error_code ec;
        if (!fs::is_regular_file(manifest, ec)) {
            continue;
        }
        const auto table = read_settings(manifest, size_t{1024} * 1024);
        if (!table) {
            return std::unexpected(table.error());
        }
        if (!table->contains("workspace")) {
            continue;
        }
        const auto* members = (*table)["workspace"]["members"].as_array();
        if (!members) {
            return std::unexpected(manifest.string() + ": invalid workspace members");
        }
        for (const auto& item : *members) {
            const auto name = item.value<std::string>();
            if (name) {
                std::error_code canon_ec;
                const auto member_path = fs::weakly_canonical(parent / *name, canon_ec);
                if (!canon_ec && member_path == dir) {
                    return Scope{parent, dir};
                }
            }
        }
        break;
    }
    return Scope{dir, dir};
}
// TOML already rejects duplicate keys. The bounded list is consumed in order,
// with no associative lookups or per-node allocations when moving layers.
using Settings = std::vector<std::pair<size_t, LintPolicy::Setting>>;
struct Override {
    std::vector<std::string> paths;
    Settings changes;
};
struct Layer {
    fs::path directory;
    std::optional<LintProfile> profile;
    Settings settings;
    std::vector<Override> overrides;
    std::vector<std::string> generated;
};
std::string where(const fs::path& file, const toml::node& node) {
    return file.string() + ":" + std::to_string(node.source().begin.line);
}
std::expected<Settings, std::string> parse_rules(const fs::path& path, const toml::node& node) {
    Settings result;
    if (!node.is_table()) {
        return std::unexpected(where(path, node) + ": expected a rules table");
    }
    for (const auto& [key, value] : *node.as_table()) {
        const auto location = where(path, value);
        const auto index = index_of(key.str());
        if (!index) {
            return std::unexpected(location + ": unknown lint rule '" + std::string(key.str()) +
                                   "'");
        }
        const auto text = value.value<std::string>();
        auto level = std::find(std::begin(levels), std::end(levels), text.value_or(""));
        if (level == std::end(levels)) {
            return std::unexpected(location + ": invalid level for '" + std::string(key.str()) +
                                   "', expected off, info, warn, error or forbid");
        }
        result.emplace_back(
            *index,
            LintPolicy::Setting{static_cast<LintLevel>(level - std::begin(levels)), location});
    }
    std::ranges::sort(result, {}, &Settings::value_type::first);
    return result;
}
std::expected<std::vector<std::string>, std::string> parse_paths(const fs::path& file,
                                                                 const toml::node& node,
                                                                 bool generated) {
    const auto* array = node.as_array();
    if (!array || array->empty() || array->size() > 128) {
        return std::unexpected(where(file, node) + ": expected 1 to 128 paths");
    }
    std::vector<std::string> result;
    for (const auto& item : *array) {
        const auto text = item.value<std::string>().value_or("");
        const auto star = text.find('*');
        const bool subtree = !generated && text.ends_with("/**") && star == text.size() - 2;
        const auto base = subtree ? text.substr(0, text.size() - 3) : text;
        const auto path = fs::path(base);
        if (base.empty() || base.ends_with('/') || text.size() > 512 || path.has_root_path() ||
            text.find_first_of("\\:[]?") != std::string::npos ||
            text.find('\0') != std::string::npos ||
            path.lexically_normal().generic_string() != base || *path.begin() == ".." ||
            base == "." ||
            (!subtree && (star != std::string::npos || path.extension() != ".agni")) ||
            std::find(result.begin(), result.end(), text) != result.end()) {
            return std::unexpected(where(file, item) + ": invalid or duplicate relative path '" +
                                   text + "'");
        }
        result.push_back(text);
    }
    return result;
}
std::expected<Layer, std::string> read_layer(const fs::path& directory) {
    Layer layer;
    layer.directory = directory;
    const auto path = directory / policy_file;
    const auto table = read_settings(path);
    if (!table) {
        return std::unexpected(table.error());
    }
    for (const auto& [key, value] : *table) {
        if (key.str() == "profile") {
            const auto text = value.value<std::string>();
            if (text == "first-party") {
                layer.profile = LintProfile::FirstParty;
            } else if (text == "strict") {
                layer.profile = LintProfile::Strict;
            } else if (text == "recommended") {
                layer.profile = LintProfile::Recommended;
            } else {
                return std::unexpected(where(path, value) +
                                       ": profile must be recommended, strict or first-party");
            }
        } else if (key.str() == "rules") {
            auto parsed = parse_rules(path, value);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            layer.settings = std::move(*parsed);
        } else if (key.str() == "generated") {
            auto parsed = parse_paths(path, value, true);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            layer.generated = std::move(*parsed);
        } else if (key.str() == "overrides") {
            const auto* overrides = value.as_array();
            if (!overrides || overrides->empty() || overrides->size() > 64) {
                return std::unexpected(where(path, value) + ": expected 1 to 64 overrides");
            }
            for (const auto& entry : *overrides) {
                const auto* row = entry.as_table();
                if (!row || row->size() != 2 || !row->contains("files") ||
                    !row->contains("rules")) {
                    return std::unexpected(where(path, entry) +
                                           ": override needs only files and rules");
                }
                auto paths = parse_paths(path, *row->get("files"), false);
                if (!paths) {
                    return std::unexpected(paths.error());
                }
                auto rules_parsed = parse_rules(path, *row->get("rules"));
                if (!rules_parsed) {
                    return std::unexpected(rules_parsed.error());
                }
                layer.overrides.push_back({std::move(*paths), std::move(*rules_parsed)});
            }
        } else {
            return std::unexpected(where(path, value) + ": unknown lint setting '" +
                                   std::string(key.str()) + "'");
        }
    }
    return layer;
}
std::expected<void, std::string> apply_settings(LintPolicy& policy, const Settings& changes) {
    for (const auto& [index, change] : changes) {
        auto& current = policy.settings[index];
        if (current.level == LintLevel::Forbid) {
            if (change.level != LintLevel::Forbid) {
                return std::unexpected(change.origin + ": cannot weaken '" +
                                       std::string(rules[index].name) + "' forbidden at " +
                                       current.origin);
            }
        } else {
            current = change;
        }
    }
    return {};
}
bool matches(std::string_view relative, std::string_view pattern) {
    return pattern.ends_with("/**") ? relative.starts_with(pattern.substr(0, pattern.size() - 2))
                                    : relative == pattern;
}
// Validate the entire configuration, even for files absent from this target. Bounds on
// the total number of patterns keep overlap checks independent of the number of sources.
std::expected<void, std::string> validate_locks(const Scope& scope,
                                                const std::vector<Layer>& layers) {
    struct Lock {
        std::string pattern, origin;
    };
    std::array<std::vector<Lock>, std::size(rules)> locks;
    const auto inspect = [&](const Settings& settings,
                             const std::string& pattern) -> std::expected<void, std::string> {
        for (const auto& [index, setting] : settings) {
            if (setting.level == LintLevel::Forbid) {
                locks[index].push_back({pattern, setting.origin});
                continue;
            }
            for (const auto& lock : locks[index]) {
                if (lock.pattern.empty() || matches(pattern, lock.pattern) ||
                    matches(lock.pattern, pattern)) {
                    return std::unexpected(setting.origin + ": cannot weaken '" +
                                           std::string(rules[index].name) + "' forbidden at " +
                                           lock.origin);
                }
            }
        }
        return {};
    };
    for (const auto& layer : layers) {
        if (const auto ok = inspect(layer.settings, {}); !ok) {
            return ok;
        }
    }
    for (const auto& layer : layers) {
        size_t count = 0;
        const std::string prefix =
            layer.directory == scope.root
                ? ""
                : layer.directory.lexically_relative(scope.root).generic_string() + "/";
        for (const auto& row : layer.overrides) {
            count += row.paths.size();
            if (count > 128) {
                return std::unexpected((layer.directory / policy_file).string() +
                                       ": expected at most 128 override paths");
            }
            for (const auto& path : row.paths) {
                if (const auto ok = inspect(row.changes, prefix + path); !ok) {
                    return ok;
                }
            }
        }
    }
    return {};
}
LintPolicy make_default_policy() {
    LintPolicy policy;
    const std::string profile = "recommended (default)";
    for (size_t i = 0; i < std::size(rules); ++i) {
        policy.settings[i] = {rules[i].recommended, profile};
    }
    return policy;
}
std::expected<LintPolicy, std::string> effective(const Scope& scope,
                                                 const std::vector<Layer>& layers,
                                                 const fs::path& file) {
    LintPolicy policy;
    policy.root = scope.root;
    policy.member = scope.member;
    policy.configured = !layers.empty();
    std::string profile = "recommended (default)";
    for (const auto& layer : layers) {
        if (layer.profile) {
            if (layer.directory != scope.root && layers.front().directory == scope.root) {
                return std::unexpected((layer.directory / policy_file).string() +
                                       ": profile already selected at " +
                                       (scope.root / policy_file).string());
            }
            policy.profile = *layer.profile;
            profile = (layer.directory / policy_file).string() + " (" +
                      std::string(profile_name(policy.profile)) + ")";
        }
    }
    for (size_t i = 0; i < std::size(rules); ++i) {
        const auto& rule = rules[i];
        const auto level = policy.profile == LintProfile::FirstParty ? rule.first_party
                           : policy.profile == LintProfile::Strict   ? rule.strict
                                                                     : rule.recommended;
        policy.settings[i] = {level, profile};
    }
    for (const auto& layer : layers) {
        if (const auto applied = apply_settings(policy, layer.settings); !applied) {
            return std::unexpected(applied.error());
        }
    }
    for (const auto& layer : layers) {
        const auto relative = file.lexically_relative(layer.directory).generic_string();
        for (const auto& name : layer.generated) {
            if (name == relative) {
                policy.generated = true;
            }
        }
        for (const auto& row : layer.overrides) {
            const bool hit = std::any_of(row.paths.begin(), row.paths.end(),
                                         [&](const auto& path) { return matches(relative, path); });
            if (hit) {
                if (const auto applied = apply_settings(policy, row.changes); !applied) {
                    return std::unexpected(applied.error());
                }
            }
        }
    }
    return policy;
}
} // namespace

struct LintResolver::State {
    fs::path owner;
    std::string owner_error;
    std::string generated_tree, nested_tree;
    std::map<fs::path, Scope> scopes;
    std::map<fs::path, std::vector<Layer>> layers;
    std::map<fs::path, LintPolicy> policies;
    LintPolicy defaults = make_default_policy();
    LintPolicy synthetic = [] {
        auto p = make_default_policy();
        p.generated = true;
        return p;
    }();
};
LintResolver::LintResolver(const fs::path& package_root, std::string_view generated_tree)
    : state(std::make_shared<State>()) {
    if (!generated_tree.empty()) {
        state->generated_tree = generated_tree;
        state->nested_tree = "/" + state->generated_tree;
    }
    if (!package_root.empty()) {
        std::error_code ec;
        const auto abs = fs::absolute(package_root, ec);
        if (ec) {
            state->owner_error = package_root.string() + ": " + ec.message();
            return;
        }
        const auto canon = fs::weakly_canonical(abs, ec);
        if (ec) {
            state->owner_error = package_root.string() + ": " + ec.message();
            return;
        }
        state->owner = canon;
    }
}
std::expected<const LintPolicy*, std::string> LintResolver::try_resolve(const fs::path& file) {
    if (!state->owner_error.empty()) {
        return std::unexpected(state->owner_error);
    }
    const auto name = file.generic_string();
    if (name.empty() || name.front() == '<' || file.string().find("://") != std::string::npos ||
        (!state->generated_tree.empty() && (name.starts_with(state->generated_tree) ||
                                            name.find(state->nested_tree) != std::string::npos))) {
        return &state->synthetic;
    }
    std::error_code ec;
    const auto abs = fs::absolute(file, ec);
    if (ec) {
        return std::unexpected(file.string() + ": " + ec.message());
    }
    const auto full = fs::weakly_canonical(abs, ec);
    if (ec) {
        return std::unexpected(file.string() + ": " + ec.message());
    }
    // A nested manifest cannot detach a checked module from its selected package.
    auto [pos, fresh] =
        state->scopes.try_emplace(state->owner.empty() ? full.parent_path() : state->owner);
    if (fresh) {
        auto discovered = discover_scope(pos->first);
        if (!discovered) {
            state->scopes.erase(pos);
            return std::unexpected(discovered.error());
        }
        pos->second = std::move(*discovered);
    }
    const auto& scope = pos->second;
    if (scope.root.empty()) {
        return &state->defaults;
    }
    auto [entry, load] = state->layers.try_emplace(scope.member);
    auto& layers = entry->second;
    if (load) {
        const auto root_exists = exists_config(scope.root / policy_file);
        if (!root_exists) {
            state->layers.erase(entry);
            return std::unexpected(root_exists.error());
        }
        if (*root_exists) {
            auto root_layer = read_layer(scope.root);
            if (!root_layer) {
                state->layers.erase(entry);
                return std::unexpected(root_layer.error());
            }
            layers.push_back(std::move(*root_layer));
        }
        if (scope.member != scope.root) {
            const auto member_exists = exists_config(scope.member / policy_file);
            if (!member_exists) {
                state->layers.erase(entry);
                return std::unexpected(member_exists.error());
            }
            if (*member_exists) {
                auto member_layer = read_layer(scope.member);
                if (!member_layer) {
                    state->layers.erase(entry);
                    return std::unexpected(member_layer.error());
                }
                layers.push_back(std::move(*member_layer));
            }
        }
        if (const auto locked = validate_locks(scope, layers); !locked) {
            state->layers.erase(entry);
            return std::unexpected(locked.error());
        }
    }
    if (layers.empty()) {
        auto computed = effective(scope, layers, full);
        if (!computed) {
            return std::unexpected(computed.error());
        }
        return &state->policies.try_emplace(scope.member, std::move(*computed)).first->second;
    }
    const bool by_file = std::any_of(layers.begin(), layers.end(), [](const auto& layer) {
        return !layer.overrides.empty() || !layer.generated.empty();
    });
    const auto key = by_file ? full : scope.member;
    if (auto cached = state->policies.find(key); cached != state->policies.end()) {
        return &cached->second;
    }
    auto computed = effective(scope, layers, full);
    if (!computed) {
        return std::unexpected(computed.error());
    }
    return &state->policies.emplace(key, std::move(*computed)).first->second;
}
void check_lint_format(const Source& source, const LintPolicy& policy,
                       std::vector<Diagnostic>& out) {
    if (!policy.configured || policy.generated) {
        return;
    }
    const auto report = [&](std::string message) {
        Diagnostic diagnostic{"F0002", std::move(message), {0, 0}, source.Locate({0, 0})};
        diagnostic.m_LintLevel = LintLevel::Error;
        out.push_back(std::move(diagnostic));
    };
    const auto config = ReadFormatConfiguration(source.m_Path);
    if (!config) {
        report(config.error().m_Message);
        return;
    }
    const auto root = policy.root / "agni-fmt.toml";
    std::error_code ec;
    if (fs::is_regular_file(root, ec)) {
        std::error_code eq_ec;
        const bool same =
            !config->m_Path.empty() && fs::equivalent(root, config->m_Path, eq_ec) && !eq_ec;
        if (!same) {
            report("formatter settings conflict with " + root.string() + ": " +
                   config->m_Path.string());
            return;
        }
    }
    Source copy{source.m_Path, source.m_Text, {}};
    const auto formatted = FormatSource(copy, config->m_Options);
    if (!formatted) {
        if (formatted.error().m_Code == "FMT0003") {
            report("cannot safely format this source. Run agni fmt --check to inspect the diagnostics");
        } else {
            report(formatted.error().m_Message);
        }
        return;
    }
    if (*formatted != source.m_Text) {
        report("formatting differs. Run agni fmt \"" + source.m_Path +
               "\" and review the changes");
    }
}
std::expected<std::string, std::string> describe_lint_policy(const LintPolicy& policy,
                                                             const fs::path& file, bool json) {
    std::ostringstream out;
    const auto config = ReadFormatConfiguration(file);
    if (!config) {
        return std::unexpected(config.error().m_Message);
    }
    const auto formatter = config->m_Path;
    const std::string profile(profile_name(policy.profile));
    if (json) {
        out << "{\"profile\":" << Agni::Support::JsonString(profile)
            << ",\"build_checks\":" << (policy.build_checks() ? "true" : "false")
            << ",\"generated\":" << (policy.generated ? "true" : "false")
            << ",\"file\":" << Agni::Support::JsonString(file.generic_string())
            << ",\"root\":" << Agni::Support::JsonString(policy.root.generic_string())
            << ",\"member\":" << Agni::Support::JsonString(policy.member.generic_string()) << ",\"formatter\":"
            << (formatter.empty() ? "null" : Agni::Support::JsonString(formatter.generic_string()))
            << ",\"rules\":{";
    } else {
        out << "Profile " << profile << "\nBuild checks " << (policy.build_checks() ? "on" : "off")
            << "\nSource " << file.generic_string() << (policy.generated ? " (generated)" : "")
            << "\nFormatter " << (formatter.empty() ? "defaults" : formatter.generic_string())
            << '\n';
    }
    for (size_t i = 0; i < std::size(rules); ++i) {
        const auto& setting = policy.settings[i];
        const auto level = levels[static_cast<size_t>(setting.level)];
        if (json) {
            out << (i ? "," : "") << Agni::Support::JsonString(std::string(rules[i].name)) << ":{\"code\":\""
                << rules[i].code << "\",\"level\":\"" << level
                << "\",\"locked\":" << (setting.level == LintLevel::Forbid ? "true" : "false")
                << ",\"origin\":" << Agni::Support::JsonString(setting.origin) << '}';
        } else {
            out << rules[i].name << " (" << rules[i].code << ") " << level << "  " << setting.origin
                << "  " << rules[i].description << '\n';
        }
    }
    if (json) {
        out << "}}\n";
    }
    return out.str();
}
} // namespace Agni
