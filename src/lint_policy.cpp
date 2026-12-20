#include "lint_policy.hpp"

#include "diagnostics/stop.h"
#include "format/formatter.h"
#include "platform/files.h"
#include "support/json_escape/JsonEscape.hpp"
#include "toml_include.hpp"

#include <algorithm>
#include <sstream>

namespace crux {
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
size_t index_of(std::string_view rule) {
    for (size_t i = 0; i < std::size(rules); ++i) {
        if (rules[i].name == rule) {
            return i;
        }
    }
    throw std::runtime_error("unknown lint rule '" + std::string(rule) + "'");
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
    return settings[index_of(rule)].level;
}
std::string LintPolicy::origin(std::string_view rule) const {
    return settings[index_of(rule)].origin;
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
toml::table read_settings(const fs::path& path, size_t limit = 65536) {
    const auto data = ReadBounded(path, limit);
    if (data.status != BoundedRead::kOk) {
        throw std::runtime_error(
            path.string() + (data.status == BoundedRead::kTooLarge
                                 ? ": configuration exceeds " + std::to_string(limit) + " bytes"
                                 : ": cannot read configuration"));
    }
    try {
        return toml::parse(data.text, path.string());
    } catch (const toml::parse_error& error) {
        throw std::runtime_error(path.string() + ":" + std::to_string(error.source().begin.line) +
                                 ": " + std::string(error.description()));
    }
}
bool exists_config(const fs::path& path) {
    const auto type = fs::symlink_status(path);
    if (!fs::exists(type)) {
        return false;
    }
    if (!fs::is_regular_file(type)) {
        throw std::runtime_error(path.string() + ": expected a regular file");
    }
    return true;
}
// Standalone files have no project graph. Select the nearest manifest first, then only
// a workspace that actually lists that package. Never traverse dependency edges.
struct Scope {
    fs::path root, member;
};
Scope discover_scope(fs::path dir) {
    fs::path standalone;
    for (;;) {
        if (fs::is_regular_file(dir / "agni.toml")) {
            break;
        }
        if (standalone.empty() && exists_config(dir / policy_file)) {
            standalone = dir;
        }
        if (dir == dir.parent_path()) {
            return {standalone, standalone};
        }
        dir = dir.parent_path();
    }
    for (auto parent = dir.parent_path(); parent != parent.parent_path();
         parent = parent.parent_path()) {
        const auto manifest = parent / "agni.toml";
        if (!fs::is_regular_file(manifest)) {
            continue;
        }
        const auto table = read_settings(manifest, size_t{1024} * 1024);
        if (!table.contains("workspace")) {
            continue;
        }
        const auto* members = table["workspace"]["members"].as_array();
        if (!members) {
            throw std::runtime_error(manifest.string() + ": invalid workspace members");
        }
        for (const auto& item : *members) {
            const auto name = item.value<std::string>();
            if (name && fs::weakly_canonical(parent / *name) == dir) {
                return {parent, dir};
            }
        }
        break;
    }
    return {dir, dir};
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
Settings parse_rules(const fs::path& path, const toml::node& node) {
    Settings result;
    if (!node.is_table()) {
        throw std::runtime_error(where(path, node) + ": expected a rules table");
    }
    for (const auto& [key, value] : *node.as_table()) {
        const auto location = where(path, value);
        if (!is_lint_rule(key.str())) {
            throw std::runtime_error(location + ": unknown lint rule '" + std::string(key.str()) +
                                     "'");
        }
        const auto text = value.value<std::string>();
        auto level = std::find(std::begin(levels), std::end(levels), text.value_or(""));
        if (level == std::end(levels)) {
            throw std::runtime_error(location + ": invalid level for '" + std::string(key.str()) +
                                     "', expected off, info, warn, error or forbid");
        }
        result.emplace_back(
            index_of(key.str()),
            LintPolicy::Setting{static_cast<LintLevel>(level - std::begin(levels)), location});
    }
    std::ranges::sort(result, {}, &Settings::value_type::first);
    return result;
}
std::vector<std::string> parse_paths(const fs::path& file, const toml::node& node, bool generated) {
    const auto* array = node.as_array();
    if (!array || array->empty() || array->size() > 128) {
        throw std::runtime_error(where(file, node) + ": expected 1 to 128 paths");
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
            throw std::runtime_error(where(file, item) + ": invalid or duplicate relative path '" +
                                     text + "'");
        }
        result.push_back(text);
    }
    return result;
}
Layer read_layer(const fs::path& directory) {
    Layer layer;
    layer.directory = directory;
    const auto path = directory / policy_file;
    const auto table = read_settings(path);
    for (const auto& [key, value] : table) {
        if (key.str() == "profile") {
            const auto text = value.value<std::string>();
            if (text == "first-party") {
                layer.profile = LintProfile::FirstParty;
            } else if (text == "strict") {
                layer.profile = LintProfile::Strict;
            } else if (text == "recommended") {
                layer.profile = LintProfile::Recommended;
            } else {
                throw std::runtime_error(where(path, value) +
                                         ": profile must be recommended, strict or first-party");
            }
        } else if (key.str() == "rules") {
            layer.settings = parse_rules(path, value);
        } else if (key.str() == "generated") {
            layer.generated = parse_paths(path, value, true);
        } else if (key.str() == "overrides") {
            const auto* overrides = value.as_array();
            if (!overrides || overrides->empty() || overrides->size() > 64) {
                throw std::runtime_error(where(path, value) + ": expected 1 to 64 overrides");
            }
            for (const auto& entry : *overrides) {
                const auto* row = entry.as_table();
                if (!row || row->size() != 2 || !row->contains("files") ||
                    !row->contains("rules")) {
                    throw std::runtime_error(where(path, entry) +
                                             ": override needs only files and rules");
                }
                layer.overrides.push_back({parse_paths(path, *row->get("files"), false),
                                           parse_rules(path, *row->get("rules"))});
            }
        } else {
            throw std::runtime_error(where(path, value) + ": unknown lint setting '" +
                                     std::string(key.str()) + "'");
        }
    }
    return layer;
}
void apply_settings(LintPolicy& policy, const Settings& changes) {
    for (const auto& [index, change] : changes) {
        auto& current = policy.settings[index];
        if (current.level == LintLevel::Forbid) {
            if (change.level != LintLevel::Forbid) {
                throw std::runtime_error(change.origin + ": cannot weaken '" +
                                         std::string(rules[index].name) + "' forbidden at " +
                                         current.origin);
            }
        } else {
            current = change;
        }
    }
}
bool matches(std::string_view relative, std::string_view pattern) {
    return pattern.ends_with("/**") ? relative.starts_with(pattern.substr(0, pattern.size() - 2))
                                    : relative == pattern;
}
// Validate the entire configuration, even for files absent from this target. Bounds on
// the total number of patterns keep overlap checks independent of the number of sources.
void validate_locks(const Scope& scope, const std::vector<Layer>& layers) {
    struct Lock {
        std::string pattern, origin;
    };
    std::array<std::vector<Lock>, std::size(rules)> locks;
    const auto inspect = [&](const Settings& settings, const std::string& pattern) {
        for (const auto& [index, setting] : settings) {
            if (setting.level == LintLevel::Forbid) {
                locks[index].push_back({pattern, setting.origin});
                continue;
            }
            for (const auto& lock : locks[index]) {
                if (lock.pattern.empty() || matches(pattern, lock.pattern) ||
                    matches(lock.pattern, pattern)) {
                    throw std::runtime_error(setting.origin + ": cannot weaken '" +
                                             std::string(rules[index].name) + "' forbidden at " +
                                             lock.origin);
                }
            }
        }
    };
    for (const auto& layer : layers) {
        inspect(layer.settings, {});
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
                throw std::runtime_error((layer.directory / policy_file).string() +
                                         ": expected at most 128 override paths");
            }
            for (const auto& path : row.paths) {
                inspect(row.changes, prefix + path);
            }
        }
    }
}
LintPolicy effective(const Scope& scope, const std::vector<Layer>& layers, const fs::path& file) {
    LintPolicy policy;
    policy.root = scope.root;
    policy.member = scope.member;
    policy.configured = !layers.empty();
    std::string profile = "recommended (default)";
    for (const auto& layer : layers) {
        if (layer.profile) {
            if (layer.directory != scope.root && layers.front().directory == scope.root) {
                throw std::runtime_error((layer.directory / policy_file).string() +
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
        apply_settings(policy, layer.settings);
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
                apply_settings(policy, row.changes);
            }
        }
    }
    return policy;
}
} // namespace

struct LintResolver::State {
    fs::path owner;
    std::string generated_tree, nested_tree;
    std::map<fs::path, Scope> scopes;
    std::map<fs::path, std::vector<Layer>> layers;
    std::map<fs::path, LintPolicy> policies;
    LintPolicy defaults = effective({}, {}, {});
    LintPolicy synthetic = [] {
        auto p = effective({}, {}, {});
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
        state->owner = fs::weakly_canonical(fs::absolute(package_root));
    }
}
const LintPolicy& LintResolver::resolve(const fs::path& file) {
    const auto name = file.generic_string();
    if (name.empty() || name.front() == '<' || file.string().find("://") != std::string::npos ||
        (!state->generated_tree.empty() && (name.starts_with(state->generated_tree) ||
                                            name.find(state->nested_tree) != std::string::npos))) {
        return state->synthetic;
    }
    const auto full = fs::weakly_canonical(fs::absolute(file));
    // A nested manifest cannot detach a checked module from its selected package.
    auto [pos, fresh] =
        state->scopes.try_emplace(state->owner.empty() ? full.parent_path() : state->owner);
    if (fresh) {
        pos->second = discover_scope(pos->first);
    }
    const auto& scope = pos->second;
    if (scope.root.empty()) {
        return state->defaults;
    }
    auto [entry, load] = state->layers.try_emplace(scope.member);
    auto& layers = entry->second;
    if (load) {
        if (exists_config(scope.root / policy_file)) {
            layers.push_back(read_layer(scope.root));
        }
        if (scope.member != scope.root && exists_config(scope.member / policy_file)) {
            layers.push_back(read_layer(scope.member));
        }
        validate_locks(scope, layers);
    }
    if (layers.empty()) {
        return state->policies.try_emplace(scope.member, effective(scope, layers, full))
            .first->second;
    }
    const bool by_file = std::any_of(layers.begin(), layers.end(), [](const auto& layer) {
        return !layer.overrides.empty() || !layer.generated.empty();
    });
    const auto key = by_file ? full : scope.member;
    if (auto cached = state->policies.find(key); cached != state->policies.end()) {
        return cached->second;
    }
    return state->policies.emplace(key, effective(scope, layers, full)).first->second;
}
void check_lint_format(const Source& source, const LintPolicy& policy,
                       std::vector<Diagnostic>& out) {
    if (!policy.configured || policy.generated) {
        return;
    }
    const auto report = [&](std::string message) {
        Diagnostic diagnostic{"F0002", std::move(message), {0, 0}, source.locate({0, 0})};
        diagnostic.lint_level = LintLevel::Error;
        out.push_back(std::move(diagnostic));
    };
    try {
        const auto config = ReadFormatConfiguration(source.path);
        if (!config) {
            report(config.error().message);
            return;
        }
        const auto root = policy.root / "agni-fmt.toml";
        if (fs::is_regular_file(root) && !fs::equivalent(root, config->path)) {
            report("formatter settings conflict with " + root.string() + ": " +
                   config->path.string());
            return;
        }
        Source copy{source.path, source.text, {}};
        const auto formatted = FormatSource(copy, config->options);
        if (!formatted) {
            if (formatted.error().code == "FMT0003") {
                report("cannot safely format this source. Run agni fmt --check to inspect the diagnostics");
            } else {
                report(formatted.error().message);
            }
            return;
        }
        if (*formatted != source.text) {
            report("formatting differs. Run agni fmt \"" + source.path +
                   "\" and review the changes");
        }
    } catch (const Stop&) {
        report("cannot safely format this source. Run agni fmt --check to inspect the diagnostics");
    }
}
std::string describe_lint_policy(const LintPolicy& policy, const fs::path& file, bool json) {
    std::ostringstream out;
    const auto config = ReadFormatConfiguration(file);
    if (!config) {
        throw std::runtime_error(config.error().message);
    }
    const auto formatter = config->path;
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
} // namespace crux
