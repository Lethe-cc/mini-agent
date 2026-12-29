#include "mini_agent/config.hpp"

#include "mini_agent/loop.hpp" // kUnlimitedToolRounds (config.json -1 sentinel)

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

#include <nlohmann/json.hpp>

namespace mini_agent {
namespace {

const char* env_nonempty(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? v : nullptr;
}

bool ends_with_slash(const std::string& s) {
    return !s.empty() && s.back() == '/';
}

} // namespace

namespace {

bool host_is_loopback(std::string_view host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1" ||
           host.rfind("127.", 0) == 0;
}

// Extract scheme + host from an http(s) URL (config-validation level only;
// not a general parser).
bool split_url(std::string_view url, std::string* scheme, std::string* host) {
    const auto sep = url.find("://");
    if (sep == std::string_view::npos)
        return false;
    *scheme = std::string(url.substr(0, sep));
    auto rest = url.substr(sep + 3);
    const auto slash = rest.find('/');
    if (slash != std::string_view::npos)
        rest = rest.substr(0, slash);
    const auto at = rest.rfind('@');
    if (at != std::string_view::npos)
        rest = rest.substr(at + 1); // strip userinfo for host compare
    const auto colon = rest.find(':');
    *host =
        colon == std::string_view::npos ? std::string(rest) : std::string(rest.substr(0, colon));
    return !host->empty();
}

} // namespace

bool parse_mcp_cli_spec(std::string_view flag_value, McpServerConfig* out, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error)
            *error = m;
        return false;
    };
    const auto eq = flag_value.find('=');
    if (eq == std::string_view::npos || eq == 0)
        return fail("--mcp expects NAME=SPEC (name=... uses '=' first)");
    McpServerConfig server;
    server.name = std::string(flag_value.substr(0, eq));
    const std::string spec(flag_value.substr(eq + 1));
    if (server.name.size() > 32)
        return fail("--mcp name too long (max 32)");
    for (char c : server.name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
            return fail("--mcp name must match [A-Za-z0-9_-]+");
    }
    if (spec.empty())
        return fail("--mcp spec is empty");

    if (spec.front() == '{') {
        // JSON entry form: identical schema to config.json's mcp_servers.
        auto parsed = nlohmann::json::parse(spec, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object())
            return fail("--mcp json spec must be a JSON object");
        AppConfig probe;
        nlohmann::json wrapped;
        wrapped[server.name] = std::move(parsed);
        // Reuse the file loader path for parsing + validation in one go:
        // config_from_json owns the field rules (single source of truth).
        const std::string text = wrapped.dump();
        // Build a minimal file object and let the same code parse it.
        nlohmann::json file;
        file["mcp_servers"] = nlohmann::json::parse(text);
        std::string json_error;
        auto loaded = config_from_json(file.dump(), &json_error);
        if (!loaded || loaded->mcp_servers.empty()) {
            return fail(json_error.empty() ? "--mcp json spec rejected" : "--mcp: " + json_error);
        }
        *out = loaded->mcp_servers.front();
        out->name = server.name; // JSON form may not override the CLI name
        return true;
    }

    if (spec.rfind("http://", 0) == 0 || spec.rfind("https://", 0) == 0) {
        server.transport = "http";
        server.url = spec;
    } else {
        // stdio shorthand: command + whitespace-split args
        server.transport = "stdio";
        std::istringstream stream(spec);
        stream >> server.command;
        std::string arg;
        while (stream >> arg)
            server.args.push_back(arg);
        if (server.command.empty())
            return fail("--mcp stdio form needs a command");
    }
    std::string valid_error;
    if (!server.valid(&valid_error))
        return fail("--mcp " + valid_error);
    *out = std::move(server);
    return true;
}

void upsert_mcp_server(AppConfig* config, const McpServerConfig& server) {
    for (auto& existing : config->mcp_servers) {
        if (existing.name == server.name) {
            existing = server; // CLI overrides file config (env-like priority)
            return;
        }
    }
    config->mcp_servers.push_back(server);
}

bool McpServerConfig::valid(std::string* error) const {
    auto fail = [&](const std::string& m) {
        if (error)
            *error = name.empty() ? m : ("mcp server '" + name + "': " + m);
        return false;
    };
    if (name.empty())
        return fail("server entry missing name");
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
            return fail("server name must match [A-Za-z0-9_-]+ (used in tool names)");
    }
    if (transport == "stdio") {
        if (command.empty())
            return fail("stdio transport requires 'command'");
        return true;
    }
    if (transport == "http") {
        if (url.empty())
            return fail("http transport requires 'url'");
        std::string scheme, host;
        if (!split_url(url, &scheme, &host))
            return fail("url must be absolute with http/https scheme");
        if (scheme == "https")
            return true;
        if (scheme != "http")
            return fail("unsupported url scheme");
        if (!host_is_loopback(host) && !allow_insecure_http)
            return fail("plain http allowed only for loopback unless allow_insecure_http");
        return true;
    }
    return fail("unknown transport '" + transport + "' (stdio|http)");
}

bool ProviderProfile::valid(std::string* error) const {
    auto fail = [&](const std::string& m) {
        if (error)
            *error = name.empty() ? m : ("provider '" + name + "': " + m);
        return false;
    };
    if (name.empty())
        return fail("provider entry missing name");
    if (name.size() > 32)
        return fail("provider name too long (max 32)");
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
            return fail("provider name must match [A-Za-z0-9_-]+ (shown in menus/logs)");
    }
    // A profile may be added before its URL/key are known (/provider add
    // <name> then /login <name>); only non-empty values are checked. No
    // loopback-only rule here: profile URLs follow the top-level base_url
    // policy, unlike MCP http servers.
    if (!base_url.empty()) {
        std::string scheme, host;
        if (!split_url(base_url, &scheme, &host))
            return fail("base_url must be absolute with http/https scheme");
        if (scheme != "http" && scheme != "https")
            return fail("unsupported base_url scheme");
    }
    return true;
}

ProviderProfile* AppConfig::find_provider(std::string_view name) {
    if (name.empty())
        return nullptr;
    for (auto& profile : providers) {
        if (profile.name == name)
            return &profile;
    }
    return nullptr;
}

const ProviderProfile* AppConfig::find_provider(std::string_view name) const {
    if (name.empty())
        return nullptr;
    for (const auto& profile : providers) {
        if (profile.name == name)
            return &profile;
    }
    return nullptr;
}

bool AppConfig::activate_provider(std::string_view name) {
    ProviderProfile* profile = find_provider(name);
    if (!profile)
        return false; // empty name rejected: no unnamed state (design 013)
    active_provider = profile->name;
    refresh_current();
    return true;
}

void AppConfig::refresh_current() {
    // A qualified MINI_AGENT_MODEL pins the effective profile for the whole
    // process (env wins on every derivation, design 013 §5.3); the persisted
    // active_provider selection is untouched by env.
    std::string selected = active_provider;
    const char* env_model = env_nonempty("MINI_AGENT_MODEL");
    std::string env_provider;
    std::string env_model_id;
    const bool env_qualified =
        env_model && split_qualified_model(env_model, &env_provider, &env_model_id) &&
        find_provider(env_provider) != nullptr;
    if (env_qualified)
        selected = env_provider;
    ProviderProfile effective;
    if (const ProviderProfile* profile = find_provider(selected))
        effective = *profile;
    if (const char* v = env_nonempty("MINI_AGENT_BASE_URL"))
        effective.base_url = v;
    if (const char* v = env_nonempty("MINI_AGENT_API_KEY"))
        effective.api_key = v;
    if (env_model)
        effective.model = env_qualified ? env_model_id : std::string(env_model);
    if (const char* v = env_nonempty("MINI_AGENT_CONTEXT_WINDOW")) {
        const long long parsed = std::strtoll(v, nullptr, 10);
        if (parsed > 0)
            effective.context_window = parsed; // invalid keeps profile value
    }
    if (const char* v = env_nonempty("MINI_AGENT_REASONING_EFFORT"))
        effective.reasoning_effort = v;
    if (!session_model.empty())
        effective.model = session_model; // CLI --model wins over env (session)
    while (ends_with_slash(effective.base_url))
        effective.base_url.pop_back();
    current = std::move(effective);
}

bool split_qualified_model(std::string_view ref, std::string* provider, std::string* model) {
    const auto slash = ref.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= ref.size())
        return false;
    *provider = std::string(ref.substr(0, slash));
    *model = std::string(ref.substr(slash + 1));
    return true;
}

std::vector<std::string> AppConfig::missing() const {
    std::vector<std::string> out;
    if (current.base_url.empty())
        out.push_back("base_url");
    if (current.api_key.empty())
        out.push_back("api_key");
    if (current.model.empty())
        out.push_back("model");
    return out;
}

ProviderConfig AppConfig::to_provider() const {
    ProviderConfig p;
    p.base_url = current.base_url;
    p.api_key = current.api_key;
    p.model = current.model;
    p.reasoning_effort = current.reasoning_effort; // v4: empty == field omitted
    if (capture_chat()) {
        // v4.4/v4.8: raw chat traffic goes next to the diagnostics log
        // path. config.log_file already carries the env override (merged
        // in load_config_merged); the "off" sentinel disables the
        // metadata log but capture stays on, so fall back to the default
        // base. v4.8: "trace" additionally enables the aux gate.
        std::string base = log_file;
        if (base.empty() || base == "off")
            base = "/tmp/mini-agent-" + std::to_string(static_cast<long>(::getuid())) + ".log";
        p.debug_log_path = base + ".debug";
        p.debug_aux = capture_aux();
    }
    if (const char* timeout = env_nonempty("MINI_AGENT_TIMEOUT_SECONDS")) {
        const long parsed = std::strtol(timeout, nullptr, 10);
        if (parsed > 0)
            p.total_timeout_seconds = static_cast<std::size_t>(parsed);
    }
    // 014 (design 014 §4): pre-stream retry budget, env-only like the
    // timeout knob (no config.json field). 0 disables; 0..5 accepted,
    // anything else keeps the default (2). The provider clamps as well.
    if (const char* retries = env_nonempty("MINI_AGENT_RETRIES")) {
        char* end = nullptr;
        const long parsed = std::strtol(retries, &end, 10);
        if (end != retries && *end == '\0' && parsed >= 0 && parsed <= 5)
            p.max_retries = static_cast<int>(parsed);
    }
    return p;
}

std::filesystem::path default_config_path() {
    if (const char* direct = env_nonempty("MINI_AGENT_CONFIG")) {
        return direct;
    }
    if (const char* xdg = env_nonempty("XDG_CONFIG_HOME")) {
        return std::filesystem::path(xdg) / "mini-agent" / "config.json";
    }
    if (const char* home = env_nonempty("HOME")) {
        return std::filesystem::path(home) / ".config" / "mini-agent" / "config.json";
    }
    return {};
}

std::string config_to_json(const AppConfig& config) {
    nlohmann::json root;
    root["schema_version"] = config.schema_version;
    // v7 (design 013): no top-level LLM fields; providers + active_provider
    // below are the only persisted LLM state.
    if (!config.log_file.empty()) {
        root["log_file"] = config.log_file;
    }
    // v3 fields (design 009 section 5.4): optional, written only when set.
    if (!config.workspace.empty())
        root["workspace"] = config.workspace;
    if (config.system_prompt.has_value()) {
        // "" (explicit disable) is written; absent = built-in default.
        root["system_prompt"] = *config.system_prompt;
    }
    // v2 fields (design 008 section 5.3): written only when they differ
    // from defaults, keeping v1-era files compact and diff-clean.
    if (config.tool_approval != "ask")
        root["tool_approval"] = config.tool_approval;
    if (!config.tool_allowlist.empty())
        root["tool_allowlist"] = config.tool_allowlist;
    if (config.max_tool_rounds != 128) {
        // 128 is the default (omitted); the unlimited sentinel persists as
        // -1 -- the file format keeps the signed spelling the maintainer
        // reads, the loader maps it back to kUnlimitedToolRounds.
        if (config.max_tool_rounds == kUnlimitedToolRounds)
            root["max_tool_rounds"] = -1;
        else
            root["max_tool_rounds"] = config.max_tool_rounds;
    }
    if (config.tool_timeout_seconds != 30)
        root["tool_timeout_seconds"] = config.tool_timeout_seconds;
    // 026: written only when it differs from the default (3); 0 is legal and
    // persists as 0 (drop-on-commit), which the loader reads explicitly.
    if (config.image_keep_turns != 3)
        root["image_keep_turns"] = config.image_keep_turns;
    if (!config.image_auto_attach) // default true: only the off switch persists
        root["image_auto_attach"] = false;
    if (!config.mcp_servers.empty()) {
        root["mcp_servers"] = nlohmann::json::object();
        for (const auto& server : config.mcp_servers) {
            nlohmann::json entry;
            entry["transport"] = server.transport;
            if (server.transport == "stdio") {
                entry["command"] = server.command;
                if (!server.args.empty())
                    entry["args"] = server.args;
                if (!server.env.empty()) {
                    entry["env"] = nlohmann::json::object();
                    for (const auto& kv : server.env)
                        entry["env"][kv.first] = kv.second;
                }
            } else {
                entry["url"] = server.url;
                if (!server.bearer_token.empty())
                    entry["bearer_token"] = server.bearer_token;
                if (server.allow_insecure_http)
                    entry["allow_insecure_http"] = true;
            }
            root["mcp_servers"][server.name] = std::move(entry);
        }
    }
    // v7 (design 013 section 5.1): written only when profiles exist, keeping
    // fresh/env-only files compact. current is runtime-only, never written.
    if (!config.providers.empty()) {
        root["providers"] = nlohmann::json::object();
        for (const auto& profile : config.providers) {
            nlohmann::json entry = nlohmann::json::object();
            if (!profile.base_url.empty())
                entry["base_url"] = profile.base_url;
            if (!profile.api_key.empty())
                entry["api_key"] = profile.api_key;
            if (!profile.model.empty())
                entry["model"] = profile.model;
            if (profile.context_window > 0)
                entry["context_window"] = profile.context_window;
            if (!profile.reasoning_effort.empty())
                entry["reasoning_effort"] = profile.reasoning_effort;
            root["providers"][profile.name] = std::move(entry);
        }
    }
    if (!config.active_provider.empty())
        root["active_provider"] = config.active_provider;
    return root.dump(2);
}

std::optional<AppConfig> config_from_json(std::string_view text, std::string* error) {
    auto parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        if (error)
            *error = "config file is not a JSON object";
        return std::nullopt;
    }
    auto version_it = parsed.find("schema_version");
    if (version_it != parsed.end() && version_it->is_number_integer() &&
        version_it->get<int>() > 2) {
        if (error)
            *error = "config schema_version newer than supported (max 2)";
        return std::nullopt;
    }
    // v7 (design 013 section 5.2): absent/1 files are migrated in memory to
    // the v2 shape; the file itself is only rewritten on the next save.
    const int file_version =
        (version_it != parsed.end() && version_it->is_number_integer()) ? version_it->get<int>() : 1;
    AppConfig config;
    auto get_str = [&parsed](const char* key) {
        if (auto it = parsed.find(key); it != parsed.end() && it->is_string()) {
            return it->get<std::string>();
        }
        return std::string();
    };
    config.log_file = get_str("log_file");
    // v4.8.1 (010 §19): the capture level is SESSION-SCOPED and never
    // persisted. log_level (and the retired v4.4/v4.6 debug_log/
    // debug_log_aux bools) are ignored when present in the file -- a
    // leftover debug_log:true from an older build loads as info and is
    // dropped from the file on the next save. Sources: env
    // MINI_AGENT_LOG_LEVEL / MINI_AGENT_DEBUG, CLI --log-level / --debug,
    // TUI /log info|debug|trace (and the /debug aliases).

    // v3 optional fields.
    config.workspace = get_str("workspace");
    if (auto it = parsed.find("system_prompt"); it != parsed.end()) {
        if (it->is_string()) {
            config.system_prompt = it->get<std::string>();
        } else if (!it->is_null()) {
            if (error)
                *error = "config system_prompt must be a string or null";
            return std::nullopt;
        }
    }

    // v1 legacy top-level LLM fields: read only for the one-shot migration
    // (design 013 §5.2); in v2 files they are unknown fields and ignored.
    // context_window keeps its fail-closed validation (config is
    // authoritative -- a silently-dropped window would make the status bar
    // lie, design 010).
    std::string legacy_url;
    std::string legacy_key;
    std::string legacy_model;
    long long legacy_window = 0;
    std::string legacy_effort;
    if (file_version <= 1) {
        legacy_url = get_str("base_url");
        legacy_key = get_str("api_key");
        legacy_model = get_str("model");
        legacy_effort = get_str("reasoning_effort");
        if (auto it = parsed.find("context_window"); it != parsed.end()) {
            if (it->is_number_integer() && it->get<int64_t>() > 0) {
                legacy_window = it->get<int64_t>();
            } else {
                if (error)
                    *error = "config context_window must be a positive integer";
                return std::nullopt;
            }
        }
    }

    // v2 optional fields; unknown/absent -> defaults (forward-read rule).
    if (auto approval = get_str("tool_approval"); !approval.empty()) {
        if (approval != "ask" && approval != "allowlist" && approval != "off") {
            if (error)
                *error = "config tool_approval must be ask|allowlist|off";
            return std::nullopt;
        }
        config.tool_approval = approval;
    }
    if (auto it = parsed.find("tool_allowlist"); it != parsed.end()) {
        if (!it->is_array()) {
            if (error)
                *error = "config tool_allowlist must be an array";
            return std::nullopt;
        }
        for (const auto& entry : *it) {
            if (!entry.is_string()) {
                if (error)
                    *error = "config tool_allowlist entries must be strings";
                return std::nullopt;
            }
            config.tool_allowlist.push_back(entry.get<std::string>());
        }
    }
    auto get_size = [&](const char* key, std::size_t fallback) -> std::size_t {
        if (auto it = parsed.find(key);
            it != parsed.end() && it->is_number_integer() && it->get<int64_t>() > 0)
            return static_cast<std::size_t>(it->get<int64_t>());
        return fallback;
    };
    // max_tool_rounds beyond get_size: positive = budget, -1 = unlimited
    // (kUnlimitedToolRounds), anything else (0, garbage, huge) falls back
    // to the default 128 like every other get_size field.
    if (auto it = parsed.find("max_tool_rounds"); it != parsed.end() && it->is_number_integer()) {
        const auto v = it->get<int64_t>();
        if (v == -1)
            config.max_tool_rounds = kUnlimitedToolRounds;
        else if (v > 0 && static_cast<uint64_t>(v) <= UINT32_MAX)
            config.max_tool_rounds = static_cast<std::size_t>(v);
    }
    config.tool_timeout_seconds = get_size("tool_timeout_seconds", config.tool_timeout_seconds);
    // 026: unlike the getters above, 0 is a legal value here (drop image
    // payloads as soon as the turn commits: nothing persists into the
    // session file), so it is read explicitly. Negative/garbage falls back.
    if (auto it = parsed.find("image_keep_turns");
        it != parsed.end() && it->is_number_integer() && it->get<int64_t>() >= 0)
        config.image_keep_turns = static_cast<std::size_t>(it->get<int64_t>());
    // 026 auto-attach switch: strict boolean. A non-bool value fails the
    // load (same fail-closed discipline as tool_allowlist), never a silent
    // guess at what "auto" meant.
    if (auto it = parsed.find("image_auto_attach"); it != parsed.end()) {
        if (it->is_boolean())
            config.image_auto_attach = it->get<bool>();
        else {
            if (error)
                *error = "config image_auto_attach must be a boolean";
            return std::nullopt;
        }
    }

    if (auto servers = parsed.find("mcp_servers");
        servers != parsed.end() && servers->is_object()) {
        for (auto& [name, node] : servers->items()) {
            if (!node.is_object()) {
                if (error)
                    *error = "mcp server '" + name + "' is not an object";
                return std::nullopt;
            }
            McpServerConfig server;
            server.name = name;
            if (auto it = node.find("transport"); it != node.end() && it->is_string()) {
                server.transport = it->get<std::string>();
            } else if (node.find("url") != node.end()) {
                server.transport = "http"; // inference (008 5.3)
            }
            // `name` is a structured binding: capture its reference target
            // explicitly instead of the binding itself (C++20 extension
            // under -Wpedantic).
            const std::string server_name = name;
            const nlohmann::json& entry = node; // named ref: capturing the
            // binding itself in a lambda is a C++20 extension
            auto sget = [&entry](const char* key) -> std::string {
                if (auto it = entry.find(key); it != entry.end() && it->is_string())
                    return it->get<std::string>();
                return {};
            };
            server.name = server_name;
            server.command = sget("command");
            server.url = sget("url");
            server.bearer_token = sget("bearer_token");
            if (auto it = node.find("allow_insecure_http"); it != node.end() && it->is_boolean())
                server.allow_insecure_http = it->get<bool>();
            if (auto it = node.find("args"); it != node.end() && it->is_array()) {
                for (const auto& arg : *it) {
                    if (!arg.is_string()) {
                        if (error)
                            *error = "mcp server '" + name + "' args must be strings";
                        return std::nullopt;
                    }
                    server.args.push_back(arg.get<std::string>());
                }
            }
            if (auto it = node.find("env"); it != node.end() && it->is_object()) {
                for (auto& [key, value] : it->items()) {
                    if (!value.is_string()) {
                        if (error)
                            *error = "mcp server '" + name + "' env values must be strings";
                        return std::nullopt;
                    }
                    server.env.emplace_back(key, value.get<std::string>());
                }
            }
            std::string valid_error;
            if (!server.valid(&valid_error)) {
                if (error)
                    *error = valid_error;
                return std::nullopt;
            }
            config.mcp_servers.push_back(std::move(server));
        }
    }

    // v6 provider profiles (design 012 section 5.1). Fail closed on
    // malformed entries, mirroring the MCP rules; absence keeps the
    // legacy unnamed behavior untouched.
    if (auto providers = parsed.find("providers"); providers != parsed.end()) {
        if (!providers->is_object()) {
            if (error)
                *error = "config providers must be an object";
            return std::nullopt;
        }
        for (auto& [name, node] : providers->items()) {
            // Structured bindings cannot be lambda-captured under
            // -Wpedantic (C++20 extension): copy to named locals first.
            const std::string profile_name = name;
            const nlohmann::json& entry = node;
            if (!entry.is_object()) {
                if (error)
                    *error = "provider '" + profile_name + "' is not an object";
                return std::nullopt;
            }
            auto pget = [&entry](const char* key) -> std::string {
                if (auto it = entry.find(key); it != entry.end() && it->is_string())
                    return it->get<std::string>();
                return {};
            };
            ProviderProfile profile;
            profile.name = profile_name;
            profile.base_url = pget("base_url");
            while (ends_with_slash(profile.base_url))
                profile.base_url.pop_back(); // same rule as top-level
            profile.api_key = pget("api_key");
            profile.model = pget("model");
            profile.reasoning_effort = pget("reasoning_effort");
            if (auto it = entry.find("context_window"); it != entry.end()) {
                if (it->is_number_integer() && it->get<int64_t>() > 0) {
                    profile.context_window = it->get<int64_t>();
                } else {
                    if (error)
                        *error = "provider '" + profile_name +
                                 "' context_window must be a positive integer";
                    return std::nullopt;
                }
            }
            std::string valid_error;
            if (!profile.valid(&valid_error)) {
                if (error)
                    *error = valid_error;
                return std::nullopt;
            }
            config.providers.push_back(std::move(profile));
        }
    }
    config.active_provider = get_str("active_provider");

    if (file_version <= 1) {
        // One-shot v1 -> v2 migration (design 013 §5.2). A named selection
        // already expands the top-level values: drop them. An unnamed file
        // with top-level values folds them into a `default` profile
        // (deterministic suffix on name collision).
        const bool has_legacy = !legacy_url.empty() || !legacy_key.empty() ||
                                !legacy_model.empty() || legacy_window > 0 ||
                                !legacy_effort.empty();
        if (config.active_provider.empty() && has_legacy) {
            std::string name = "default";
            for (int suffix = 2; config.find_provider(name); ++suffix)
                name = "default-" + std::to_string(suffix);
            ProviderProfile migrated;
            migrated.name = name;
            migrated.base_url = legacy_url;
            while (ends_with_slash(migrated.base_url))
                migrated.base_url.pop_back();
            migrated.api_key = legacy_key;
            migrated.model = legacy_model;
            migrated.context_window = legacy_window;
            migrated.reasoning_effort = legacy_effort;
            config.providers.push_back(std::move(migrated));
            config.active_provider = name;
        }
        config.migrated_from_v1 = has_legacy || !config.providers.empty();
    } else if (!config.providers.empty() && config.active_provider.empty()) {
        // v2 invariant: a profile table without a named selection would
        // leave the effective endpoint ambiguous (design 013 §5.1).
        if (error)
            *error = "config active_provider is required when providers exist";
        return std::nullopt;
    }
    if (!config.active_provider.empty() && !config.find_provider(config.active_provider)) {
        // Fail closed: a dangling selection would silently pick the wrong
        // endpoint for the stored key.
        if (error)
            *error = "config active_provider '" + config.active_provider +
                     "' has no matching profile";
        return std::nullopt;
    }
    config.refresh_current();
    return config;
}

AppConfig load_config_merged(std::string* file_error) {
    AppConfig config;
    const auto path = default_config_path();
    if (!path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && !ec) {
            std::ifstream stream(path, std::ios::binary);
            std::ostringstream buffer;
            if (stream) {
                buffer << stream.rdbuf();
                const auto text = buffer.str();
                if (text.size() > static_cast<std::size_t>(64) * 1024u) {
                    if (file_error)
                        *file_error = "config file too large; ignoring";
                } else if (auto loaded = config_from_json(text, file_error)) {
                    config = std::move(*loaded);
                }
            }
        }
    }
    // v7 (design 013 §5.3): the LLM env overlay (BASE_URL/API_KEY/MODEL/
    // CONTEXT_WINDOW/REASONING_EFFORT, incl. qualified provider/model) is
    // applied inside refresh_current() on every derivation, so env wins
    // even across profile switches. Only the override flag is set here.
    config.env_override_active = env_nonempty("MINI_AGENT_BASE_URL") != nullptr ||
                                 env_nonempty("MINI_AGENT_API_KEY") != nullptr ||
                                 env_nonempty("MINI_AGENT_MODEL") != nullptr;
    if (const char* v = env_nonempty("MINI_AGENT_LOG"))
        config.log_file = v;
    if (const char* v = env_nonempty("MINI_AGENT_DEBUG")) {
        // v4.4/v4.6 legacy env spellings, kept working (010 §19): any
        // non-empty value raises capture to debug, "2" raises it to
        // trace. MINI_AGENT_LOG_LEVEL (v4.8) wins when both are set.
        config.log_level = std::strcmp(v, "2") == 0 ? "trace" : "debug";
    }
    if (const char* v = env_nonempty("MINI_AGENT_LOG_LEVEL")) {
        const std::string level = v;
        if (level == "info" || level == "debug" || level == "trace")
            config.log_level = level; // invalid values keep prior config
    }
    if (const char* v = env_nonempty("MINI_AGENT_WORKSPACE"))
        config.workspace = v; // v3: scripts pin the boundary per invocation
    if (const char* v = env_nonempty("MINI_AGENT_TOOL_APPROVAL"); v && *v) {
        const std::string approval = v;
        if (approval == "ask" || approval == "allowlist" || approval == "off")
            config.tool_approval = approval; // invalid values keep file config
    }
    // 026 (design 026 §4): image payload lifetime, in committed User turns.
    // "0" is meaningful (never persist a payload past the turn that sent it),
    // so 0 must survive the non-empty env convention. Non-numeric or absurdly
    // large values keep the prior config (invalid values never guess).
    if (const char* v = env_nonempty("MINI_AGENT_IMAGE_KEEP_TURNS")) {
        const std::string text = v;
        const bool digits = std::all_of(text.begin(), text.end(), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c)) != 0;
        });
        // A huge value just means "never drop by turn age" -- the byte budget
        // still bounds the history, so clamp rather than reject. Six digits
        // max keeps stoul trivially in range; longer reads as invalid.
        if (digits && text.size() <= 6)
            config.image_keep_turns =
                std::min<std::size_t>(static_cast<std::size_t>(std::stoul(text)), 1024);
    }
    if (env_nonempty("MINI_AGENT_NO_MCP"))
        config.mcp_servers.clear(); // tri-state debug switch (008 5.3)
    config.refresh_current();
    return config;
}

bool save_config_file(const AppConfig& config, std::string* error) {
    const auto path = default_config_path();
    if (path.empty()) {
        if (error)
            *error = "no config path: set MINI_AGENT_CONFIG or HOME";
        return false;
    }
    std::error_code ec;
    const auto dir = path.parent_path();
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        if (error)
            *error = "cannot create config dir: " + ec.message();
        return false;
    }
    if (::chmod(dir.c_str(), 0700) != 0) {
        if (error)
            *error = "cannot chmod 0700 config dir";
        return false;
    }
    const std::string tmp = path.string() + ".tmp";
    {
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) {
            if (error)
                *error = "cannot open config temp file";
            return false;
        }
        const std::string payload = config_to_json(config);
        const ssize_t written = ::write(fd, payload.data(), payload.size());
        const bool ok = written == static_cast<ssize_t>(payload.size());
        if (ok)
            ::fsync(fd);
        ::close(fd);
        if (!ok) {
            ::unlink(tmp.c_str());
            if (error)
                *error = "short write on config temp file";
            return false;
        }
        if (::chmod(tmp.c_str(), 0600) != 0) {
            ::unlink(tmp.c_str());
            if (error)
                *error = "cannot chmod 0600 config temp file";
            return false;
        }
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        if (error)
            *error = "config rename failed";
        return false;
    }
    return true;
}

} // namespace mini_agent
